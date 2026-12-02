#include "storage/capture_writer.hpp"

#include "cli/json_writer.hpp"
#include "core/sys_posix.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/sha256.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace atk::storage {
namespace {

void write_two_digits(std::array<char, 20U>& out, std::size_t pos, unsigned value) noexcept {
    out.at(pos) = static_cast<char>('0' + ((value / 10U) % 10U));
    out.at(pos + 1U) = static_cast<char>('0' + (value % 10U));
}

void write_four_digits(std::array<char, 20U>& out, std::size_t pos, unsigned value) noexcept {
    out.at(pos) = static_cast<char>('0' + ((value / 1000U) % 10U));
    out.at(pos + 1U) = static_cast<char>('0' + ((value / 100U) % 10U));
    out.at(pos + 2U) = static_cast<char>('0' + ((value / 10U) % 10U));
    out.at(pos + 3U) = static_cast<char>('0' + (value % 10U));
}

void remove_file_quiet(const std::string& path) noexcept {
    static_cast<void>(std::remove(path.c_str()));
}

[[nodiscard]] bool close_and_sync_file(std::FILE*& file) noexcept {
    if (file == nullptr) {
        return false;
    }
    const bool synced = core::sync_file(file);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const int close_rc = std::fclose(file);
    file = nullptr;
    return synced && (close_rc == 0);
}

void close_without_sync(std::FILE*& file) noexcept {
    if (file != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static_cast<void>(std::fclose(file));
        file = nullptr;
    }
}

void ensure_little_endian_inplace(std::span<std::uint16_t> samples) noexcept {
    if constexpr (std::endian::native == std::endian::big) {
        for (std::uint16_t& sample : samples) {
            sample = std::byteswap(sample);
        }
    }
}

[[nodiscard]] std::expected<WriteResult, StorageError>
stream_bin_tmp(const std::string& bin_tmp_path,
               const std::array<proto::ChannelBitStream, proto::k_channel_count>& streams,
               std::uint64_t captured_samples, std::span<std::uint16_t> chunk_buffer) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* bin_file = std::fopen(bin_tmp_path.c_str(), "wb");
    if (bin_file == nullptr) {
        return std::unexpected(StorageError::open_failed);
    }

    Sha256 hasher;
    std::uint64_t bytes_written = 0ULL;
    const auto chunk_cap = static_cast<std::uint64_t>(chunk_buffer.size());

    for (std::uint64_t offset = 0ULL; offset < captured_samples; offset += chunk_cap) {
        if (core::interrupt_requested()) {
            close_without_sync(bin_file);
            remove_file_quiet(bin_tmp_path);
            return std::unexpected(StorageError::interrupted);
        }
        const auto count = static_cast<std::size_t>(std::min(chunk_cap, captured_samples - offset));
        const std::span<std::uint16_t> slice = chunk_buffer.first(count);
        if (!proto::transpose_chunk(streams, offset, slice).has_value()) {
            close_without_sync(bin_file);
            remove_file_quiet(bin_tmp_path);
            return std::unexpected(StorageError::transpose_failed);
        }
        ensure_little_endian_inplace(slice);

        const std::size_t byte_len = count * sizeof(std::uint16_t);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* raw_bytes = reinterpret_cast<const std::uint8_t*>(slice.data());
        hasher.update(std::span<const std::uint8_t>{raw_bytes, byte_len});

        if (std::fwrite(raw_bytes, 1U, byte_len, bin_file) != byte_len) {
            close_without_sync(bin_file);
            remove_file_quiet(bin_tmp_path);
            return std::unexpected(StorageError::write_failed);
        }
        bytes_written += static_cast<std::uint64_t>(byte_len);
    }

    if (bytes_written != captured_samples * sizeof(std::uint16_t)) {
        close_without_sync(bin_file);
        remove_file_quiet(bin_tmp_path);
        return std::unexpected(StorageError::size_mismatch);
    }
    if (!close_and_sync_file(bin_file)) {
        remove_file_quiet(bin_tmp_path);
        return std::unexpected(StorageError::sync_failed);
    }

    const auto digest = hasher.finalize();
    return WriteResult{
        .bin_sha256_hex = digest_to_hex_lower(digest),
        .bin_bytes_written = bytes_written,
    };
}

void write_device_json(cli::JsonWriter& writer, const DeviceMetadataView& device) noexcept {
    writer.key("device");
    writer.begin_object();
    writer.field_string("model", device.model);
    writer.field_uint("level", device.level);
    writer.field_string("mcu_fw", device.mcu_fw);
    writer.field_string("fpga_fw", device.fpga_fw);
    writer.field_string("usb", device.usb);
    writer.field_string("usb_path", device.usb_path);
    writer.end_object();
}

[[nodiscard]] std::expected<void, StorageError>
write_meta_tmp(const std::string& meta_tmp_path, const CaptureMetaParams& meta,
               std::string_view sha256_hex, std::string_view timestamp_utc) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* meta_file = std::fopen(meta_tmp_path.c_str(), "wb");
    if (meta_file == nullptr) {
        return std::unexpected(StorageError::open_failed);
    }

    cli::JsonWriter writer{meta_file};
    writer.begin_object();
    writer.field_string("format", "u16_le_bitmask");
    writer.field_uint("sample_rate_hz", meta.sample_rate_hz);
    writer.field_uint("captured_samples", meta.captured_samples);
    writer.field_uint("trigger_sample_index", meta.trigger_sample_index);
    writer.field_bool("triggered", meta.triggered);
    // 可选溯源字段：仅在硬件触发采集时写出（读取端兼容存在/缺失）。
    if (meta.hardware_trigger) {
        writer.field_string("trigger_source", "hardware");
    }

    writer.key("enabled_channels");
    writer.begin_array();
    for (const std::uint8_t channel : meta.enabled_channels) {
        writer.uint_value(channel);
    }
    writer.end_array();

    writer.field_double("threshold_v", meta.threshold_v);
    writer.field_double("actual_threshold_v", meta.actual_threshold_v);
    writer.field_string("mode", (meta.mode == proto::CaptureMode::buffer) ? "buffer" : "stream");
    writer.field_bool("rle_enabled", meta.rle_enabled);
    writer.field_bool("overflow", meta.overflow);
    write_device_json(writer, meta.device);
    writer.field_string("timestamp_utc", timestamp_utc);
    writer.field_string("bin_sha256", sha256_hex);
    writer.field_string("atk_cli_version", meta.atk_cli_version);
    writer.end_object();
    writer.newline();

    if (!writer.ok()) {
        close_without_sync(meta_file);
        remove_file_quiet(meta_tmp_path);
        return std::unexpected(StorageError::json_failed);
    }
    if (core::interrupt_requested()) {
        close_without_sync(meta_file);
        remove_file_quiet(meta_tmp_path);
        return std::unexpected(StorageError::interrupted);
    }
    if (!close_and_sync_file(meta_file)) {
        remove_file_quiet(meta_tmp_path);
        return std::unexpected(StorageError::sync_failed);
    }
    return {};
}

[[nodiscard]] bool run_hook(bool (*hook)(void*) noexcept, void* context) noexcept {
    if (hook == nullptr) {
        return true;
    }
    return hook(context);
}

} // namespace

std::array<char, 20U> format_current_utc_iso8601() noexcept {
    const auto now = std::chrono::system_clock::now();
    const auto secs = std::chrono::floor<std::chrono::seconds>(now);
    const auto days = std::chrono::floor<std::chrono::days>(secs);
    const std::chrono::year_month_day ymd{days};
    const std::chrono::hh_mm_ss hms{secs - days};

    const int year_int = static_cast<int>(ymd.year());
    const unsigned year_u = (year_int >= 0 && year_int <= 9999) ? static_cast<unsigned>(year_int) : 0U;
    const unsigned month_u = static_cast<unsigned>(ymd.month());
    const unsigned day_u = static_cast<unsigned>(ymd.day());
    const auto hour_u = static_cast<unsigned>(hms.hours().count());
    const auto minute_u = static_cast<unsigned>(hms.minutes().count());
    const auto second_u = static_cast<unsigned>(hms.seconds().count());

    std::array<char, 20U> out{};
    write_four_digits(out, 0U, year_u);
    out.at(4) = '-';
    write_two_digits(out, 5U, month_u);
    out.at(7) = '-';
    write_two_digits(out, 8U, day_u);
    out.at(10) = 'T';
    write_two_digits(out, 11U, hour_u);
    out.at(13) = ':';
    write_two_digits(out, 14U, minute_u);
    out.at(16) = ':';
    write_two_digits(out, 17U, second_u);
    out.at(19) = 'Z';
    return out;
}

std::expected<WriteResult, StorageError>
write_capture_files(std::string_view bin_path,
                    const std::array<proto::ChannelBitStream, proto::k_channel_count>& streams,
                    const CaptureMetaParams& meta, std::span<std::uint16_t> chunk_buffer,
                    const WriteHooks* hooks) noexcept {
    if (bin_path.empty() || chunk_buffer.empty()) {
        return std::unexpected(StorageError::invalid_argument);
    }

    const std::string bin_final{bin_path};
    const std::string bin_tmp = bin_final + ".tmp";
    const std::string meta_final = bin_final + ".meta.json";
    const std::string meta_tmp = meta_final + ".tmp";

    const auto bin_res = stream_bin_tmp(bin_tmp, streams, meta.captured_samples, chunk_buffer);
    if (!bin_res.has_value()) {
        return std::unexpected(bin_res.error());
    }

    if (hooks != nullptr && !run_hook(hooks->before_bin_rename, hooks->context)) {
        remove_file_quiet(bin_tmp);
        return std::unexpected(StorageError::write_failed);
    }
    if (std::rename(bin_tmp.c_str(), bin_final.c_str()) != 0) {
        remove_file_quiet(bin_tmp);
        return std::unexpected(StorageError::rename_failed);
    }
    if (hooks != nullptr && !run_hook(hooks->after_bin_rename, hooks->context)) {
        remove_file_quiet(bin_final);
        return std::unexpected(StorageError::write_failed);
    }

    const std::array<char, 20U> auto_ts = format_current_utc_iso8601();
    const std::string_view timestamp =
        meta.timestamp_utc.empty() ? std::string_view{auto_ts.data(), auto_ts.size()}
                                   : meta.timestamp_utc;

    const auto meta_res = write_meta_tmp(meta_tmp, meta, bin_res->sha256_view(), timestamp);
    if (!meta_res.has_value()) {
        remove_file_quiet(bin_final);
        return std::unexpected(meta_res.error());
    }

    if (hooks != nullptr && !run_hook(hooks->before_meta_rename, hooks->context)) {
        remove_file_quiet(meta_tmp);
        remove_file_quiet(bin_final);
        return std::unexpected(StorageError::write_failed);
    }
    if (std::rename(meta_tmp.c_str(), meta_final.c_str()) != 0) {
        remove_file_quiet(meta_tmp);
        remove_file_quiet(bin_final);
        return std::unexpected(StorageError::rename_failed);
    }

    return *bin_res;
}

} // namespace atk::storage
