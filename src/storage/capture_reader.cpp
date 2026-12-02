#include "storage/capture_reader.hpp"

#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "storage/sha256.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace atk::storage {
namespace {

constexpr std::uint64_t k_ns_per_second = 1'000'000'000ULL;
constexpr std::uint32_t k_all_device_fields_mask = (1U << 6U) - 1U;
constexpr std::uint32_t k_all_top_fields_mask = (1U << 15U) - 1U;
// 可选字段 trigger_source（SPEC §6）：出现时置 bit 15，不参与必选字段校验；
// mark_seen 同时提供重复键检测。
constexpr unsigned k_optional_trigger_source_bit = 15U;

[[nodiscard]] bool is_json_ws(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

[[nodiscard]] bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] bool is_lower_hex(char ch) noexcept {
    return is_ascii_digit(ch) || (ch >= 'a' && ch <= 'f');
}

[[nodiscard]] std::optional<unsigned> hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return static_cast<unsigned>(ch - '0');
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10U + static_cast<unsigned>(ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10U + static_cast<unsigned>(ch - 'A');
    }
    return std::nullopt;
}

void append_utf8_bmp(std::string& dst, unsigned code_point) noexcept {
    constexpr unsigned k_utf8_cont_prefix = 1U << 7U;
    if (code_point <= 0x7FU) {
        dst.push_back(static_cast<char>(code_point));
        return;
    }
    if (code_point <= 0x7FFU) {
        dst.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
        dst.push_back(static_cast<char>(k_utf8_cont_prefix | (code_point & 0x3FU)));
        return;
    }
    dst.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
    dst.push_back(static_cast<char>(k_utf8_cont_prefix | ((code_point >> 6U) & 0x3FU)));
    dst.push_back(static_cast<char>(k_utf8_cont_prefix | (code_point & 0x3FU)));
}

struct JsonCursor {
    std::string_view text;
    std::size_t pos{0U};

    void skip_ws() noexcept {
        while (pos < text.size() && is_json_ws(text.at(pos))) {
            ++pos;
        }
    }

    [[nodiscard]] bool eof() const noexcept {
        return pos >= text.size();
    }

    [[nodiscard]] std::optional<char> peek() const noexcept {
        if (pos >= text.size()) {
            return std::nullopt;
        }
        return text.at(pos);
    }

    [[nodiscard]] bool consume(char expected) noexcept {
        skip_ws();
        if (pos >= text.size() || text.at(pos) != expected) {
            return false;
        }
        ++pos;
        return true;
    }
};

[[nodiscard]] std::expected<void, ReadError> parse_unicode_escape(JsonCursor& cur,
                                                                  std::string& dst) noexcept {
    if (cur.pos + 4U > cur.text.size()) {
        return std::unexpected(ReadError::meta_malformed);
    }
    unsigned code_point = 0U;
    for (std::size_t digit_idx = 0U; digit_idx < 4U; ++digit_idx) {
        const auto nib = hex_nibble(cur.text.at(cur.pos + digit_idx));
        if (!nib.has_value()) {
            return std::unexpected(ReadError::meta_malformed);
        }
        code_point = (code_point << 4U) | *nib;
    }
    cur.pos += 4U;
    append_utf8_bmp(dst, code_point);
    return {};
}

[[nodiscard]] std::expected<void, ReadError> parse_escape_seq(JsonCursor& cur,
                                                              std::string& dst) noexcept {
    if (cur.eof()) {
        return std::unexpected(ReadError::meta_malformed);
    }
    const char esc = cur.text.at(cur.pos);
    ++cur.pos;
    switch (esc) {
    case '"':
    case '\\':
    case '/':
        dst.push_back(esc);
        return {};
    case 'b':
        dst.push_back('\b');
        return {};
    case 'f':
        dst.push_back('\f');
        return {};
    case 'n':
        dst.push_back('\n');
        return {};
    case 'r':
        dst.push_back('\r');
        return {};
    case 't':
        dst.push_back('\t');
        return {};
    case 'u':
        return parse_unicode_escape(cur, dst);
    default:
        return std::unexpected(ReadError::meta_malformed);
    }
}

[[nodiscard]] std::expected<std::string, ReadError> parse_json_string(JsonCursor& cur) noexcept {
    if (!cur.consume('"')) {
        return std::unexpected(ReadError::meta_malformed);
    }
    std::string result;
    const std::size_t max_steps = cur.text.size() - cur.pos;
    for (std::size_t step = 0U; step < max_steps && !cur.eof(); ++step) {
        const char ch = cur.text.at(cur.pos);
        ++cur.pos;
        if (ch == '"') {
            return result;
        }
        if (ch == '\\') {
            if (const auto esc_res = parse_escape_seq(cur, result); !esc_res.has_value()) {
                return std::unexpected(esc_res.error());
            }
            continue;
        }
        if (static_cast<unsigned char>(ch) < 0x20U) {
            return std::unexpected(ReadError::meta_malformed);
        }
        result.push_back(ch);
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<bool, ReadError> parse_json_bool(JsonCursor& cur) noexcept {
    cur.skip_ws();
    if (cur.text.substr(cur.pos).starts_with("true")) {
        cur.pos += 4U;
        return true;
    }
    if (cur.text.substr(cur.pos).starts_with("false")) {
        cur.pos += 5U;
        return false;
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<std::uint64_t, ReadError> parse_json_uint64(JsonCursor& cur) noexcept {
    cur.skip_ws();
    const std::size_t start = cur.pos;
    if (cur.eof() || !is_ascii_digit(cur.text.at(cur.pos))) {
        return std::unexpected(ReadError::meta_malformed);
    }
    if (cur.text.at(cur.pos) == '0') {
        ++cur.pos;
        if (!cur.eof() && is_ascii_digit(cur.text.at(cur.pos))) {
            return std::unexpected(ReadError::meta_malformed);
        }
        return 0ULL;
    }
    std::uint64_t acc = 0ULL;
    constexpr std::uint64_t k_max = std::numeric_limits<std::uint64_t>::max();
    while (!cur.eof() && is_ascii_digit(cur.text.at(cur.pos))) {
        const auto digit = static_cast<std::uint64_t>(cur.text.at(cur.pos) - '0');
        if (acc > (k_max - digit) / 10ULL) {
            return std::unexpected(ReadError::meta_malformed);
        }
        acc = (acc * 10ULL) + digit;
        ++cur.pos;
    }
    if (cur.pos == start) {
        return std::unexpected(ReadError::meta_malformed);
    }
    return acc;
}

[[nodiscard]] bool scan_json_number_digits(JsonCursor& cur) noexcept {
    if (cur.eof() || !is_ascii_digit(cur.text.at(cur.pos))) {
        return false;
    }
    while (!cur.eof() && is_ascii_digit(cur.text.at(cur.pos))) {
        ++cur.pos;
    }
    return true;
}

[[nodiscard]] bool scan_json_number_int(JsonCursor& cur) noexcept {
    if (!cur.eof() && cur.text.at(cur.pos) == '-') {
        ++cur.pos;
    }
    if (cur.eof() || !is_ascii_digit(cur.text.at(cur.pos))) {
        return false;
    }
    if (cur.text.at(cur.pos) == '0') {
        ++cur.pos;
        return cur.eof() || !is_ascii_digit(cur.text.at(cur.pos));
    }
    return scan_json_number_digits(cur);
}

[[nodiscard]] bool scan_json_number_frac(JsonCursor& cur) noexcept {
    if (cur.eof() || cur.text.at(cur.pos) != '.') {
        return true;
    }
    ++cur.pos;
    return scan_json_number_digits(cur);
}

[[nodiscard]] bool scan_json_number_exp(JsonCursor& cur) noexcept {
    if (cur.eof() || (cur.text.at(cur.pos) != 'e' && cur.text.at(cur.pos) != 'E')) {
        return true;
    }
    ++cur.pos;
    if (!cur.eof() && (cur.text.at(cur.pos) == '+' || cur.text.at(cur.pos) == '-')) {
        ++cur.pos;
    }
    return scan_json_number_digits(cur);
}

[[nodiscard]] bool scan_json_number_syntax(JsonCursor& cur) noexcept {
    return scan_json_number_int(cur) && scan_json_number_frac(cur) && scan_json_number_exp(cur);
}

[[nodiscard]] std::expected<double, ReadError> parse_json_double(JsonCursor& cur) noexcept {
    cur.skip_ws();
    const std::size_t start = cur.pos;
    if (!scan_json_number_syntax(cur)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    const std::string_view token = cur.text.substr(start, cur.pos - start);
    double value = 0.0;
    const char* const token_begin = token.data();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const char* const token_end = token_begin + token.size();
    const auto res = std::from_chars(token_begin, token_end, value);
    if (res.ec != std::errc{} || res.ptr != token_end || !std::isfinite(value)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    return value;
}

[[nodiscard]] bool mark_seen(std::uint32_t& mask, unsigned bit_idx) noexcept {
    const std::uint32_t bit = 1U << bit_idx;
    if ((mask & bit) != 0U) {
        return false;
    }
    mask |= bit;
    return true;
}

[[nodiscard]] std::expected<void, ReadError>
parse_enabled_channels(JsonCursor& cur, CaptureMetadata& out) noexcept {
    if (!cur.consume('[')) {
        return std::unexpected(ReadError::meta_malformed);
    }
    out.enabled_channel_count = 0U;
    out.enabled_channel_mask = 0U;
    cur.skip_ws();
    if (cur.peek() == ']') {
        return std::unexpected(ReadError::meta_malformed);
    }

    for (std::size_t elem = 0U; elem < proto::k_channel_count; ++elem) {
        const auto ch_val = parse_json_uint64(cur);
        if (!ch_val.has_value() || *ch_val >= proto::k_channel_count) {
            return std::unexpected(ReadError::meta_malformed);
        }
        const auto ch_id = static_cast<std::uint8_t>(*ch_val);
        if (out.enabled_channel_count > 0U &&
            ch_id <= out.enabled_channels.at(out.enabled_channel_count - 1U)) {
            return std::unexpected(ReadError::meta_malformed);
        }
        out.enabled_channels.at(out.enabled_channel_count) = ch_id;
        ++out.enabled_channel_count;
        out.enabled_channel_mask =
            static_cast<std::uint16_t>(out.enabled_channel_mask | static_cast<std::uint16_t>(1U << ch_id));

        cur.skip_ws();
        if (cur.peek() == ']') {
            ++cur.pos;
            return {};
        }
        if (!cur.consume(',')) {
            return std::unexpected(ReadError::meta_malformed);
        }
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<void, ReadError>
assign_device_field(std::string_view key, JsonCursor& cur, DeviceMetadata& dev,
                    std::uint32_t& seen_mask) noexcept {
    if (key == "level") {
        if (!mark_seen(seen_mask, 1U)) {
            return std::unexpected(ReadError::meta_malformed);
        }
        const auto val = parse_json_uint64(cur);
        if (!val.has_value() || *val > std::numeric_limits<std::uint8_t>::max()) {
            return std::unexpected(ReadError::meta_malformed);
        }
        dev.level = static_cast<std::uint8_t>(*val);
        return {};
    }

    std::string* target = nullptr;
    unsigned bit_idx = 0U;
    if (key == "model") {
        target = &dev.model;
        bit_idx = 0U;
    } else if (key == "mcu_fw") {
        target = &dev.mcu_fw;
        bit_idx = 2U;
    } else if (key == "fpga_fw") {
        target = &dev.fpga_fw;
        bit_idx = 3U;
    } else if (key == "usb") {
        target = &dev.usb;
        bit_idx = 4U;
    } else if (key == "usb_path") {
        target = &dev.usb_path;
        bit_idx = 5U;
    } else {
        return std::unexpected(ReadError::meta_malformed);
    }

    if (!mark_seen(seen_mask, bit_idx)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    auto str_val = parse_json_string(cur);
    if (!str_val.has_value()) {
        return std::unexpected(str_val.error());
    }
    *target = std::move(*str_val);
    return {};
}

[[nodiscard]] std::expected<void, ReadError> parse_device_object(JsonCursor& cur,
                                                                 DeviceMetadata& dev) noexcept {
    if (!cur.consume('{')) {
        return std::unexpected(ReadError::meta_malformed);
    }
    std::uint32_t seen_mask = 0U;
    for (std::size_t field = 0U; field < 6U; ++field) {
        auto key = parse_json_string(cur);
        if (!key.has_value() || !cur.consume(':')) {
            return std::unexpected(ReadError::meta_malformed);
        }
        if (const auto res = assign_device_field(*key, cur, dev, seen_mask); !res.has_value()) {
            return std::unexpected(res.error());
        }
        cur.skip_ws();
        if (cur.peek() == '}') {
            ++cur.pos;
            return (seen_mask == k_all_device_fields_mask)
                       ? std::expected<void, ReadError>{}
                       : std::unexpected(ReadError::meta_malformed);
        }
        if (!cur.consume(',')) {
            return std::unexpected(ReadError::meta_malformed);
        }
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<bool, ReadError>
assign_top_uint_field(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                      std::uint32_t& seen_mask) noexcept {
    std::uint64_t* target = nullptr;
    unsigned bit = 0U;
    if (key == "sample_rate_hz") {
        target = &out.sample_rate_hz;
        bit = 1U;
    } else if (key == "captured_samples") {
        target = &out.captured_samples;
        bit = 2U;
    } else if (key == "trigger_sample_index") {
        target = &out.trigger_sample_index;
        bit = 3U;
    } else {
        return false;
    }
    if (!mark_seen(seen_mask, bit)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    const auto val = parse_json_uint64(cur);
    if (!val.has_value()) {
        return std::unexpected(val.error());
    }
    *target = *val;
    return true;
}

[[nodiscard]] std::expected<bool, ReadError>
assign_top_bool_field(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                      std::uint32_t& seen_mask) noexcept {
    bool* target = nullptr;
    unsigned bit = 0U;
    if (key == "triggered") {
        target = &out.triggered;
        bit = 4U;
    } else if (key == "rle_enabled") {
        target = &out.rle_enabled;
        bit = 9U;
    } else if (key == "overflow") {
        target = &out.overflow;
        bit = 10U;
    } else {
        return false;
    }
    if (!mark_seen(seen_mask, bit)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    const auto val = parse_json_bool(cur);
    if (!val.has_value()) {
        return std::unexpected(val.error());
    }
    *target = *val;
    return true;
}

[[nodiscard]] std::expected<bool, ReadError>
assign_top_double_field(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                        std::uint32_t& seen_mask) noexcept {
    double* target = nullptr;
    unsigned bit = 0U;
    if (key == "threshold_v") {
        target = &out.threshold_v;
        bit = 6U;
    } else if (key == "actual_threshold_v") {
        target = &out.actual_threshold_v;
        bit = 7U;
    } else {
        return false;
    }
    if (!mark_seen(seen_mask, bit)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    const auto val = parse_json_double(cur);
    if (!val.has_value()) {
        return std::unexpected(val.error());
    }
    *target = *val;
    return true;
}

[[nodiscard]] std::expected<bool, ReadError>
assign_top_string_fields(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                         std::uint32_t& seen_mask) noexcept {
    std::string* target = nullptr;
    unsigned bit = 0U;
    if (key == "format") {
        target = &out.format;
        bit = 0U;
    } else if (key == "timestamp_utc") {
        target = &out.timestamp_utc;
        bit = 12U;
    } else if (key == "bin_sha256") {
        target = &out.bin_sha256;
        bit = 13U;
    } else if (key == "atk_cli_version") {
        target = &out.atk_cli_version;
        bit = 14U;
    } else if (key == "trigger_source") {
        // 可选字段（capture_writer 仅在硬件触发时写出 "hardware"）：兼容存在/缺失。
        if (!mark_seen(seen_mask, k_optional_trigger_source_bit)) {
            return std::unexpected(ReadError::meta_malformed);
        }
        auto source_val = parse_json_string(cur);
        if (!source_val.has_value()) {
            return std::unexpected(source_val.error());
        }
        if (*source_val != "hardware") {
            return std::unexpected(ReadError::meta_malformed);
        }
        out.hardware_trigger = true;
        return true;
    } else {
        return false;
    }

    if (!mark_seen(seen_mask, bit)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    auto val = parse_json_string(cur);
    if (!val.has_value()) {
        return std::unexpected(val.error());
    }
    *target = std::move(*val);
    return true;
}

[[nodiscard]] std::expected<void, ReadError>
assign_top_mode_field(JsonCursor& cur, CaptureMetadata& out, std::uint32_t& seen_mask) noexcept {
    if (!mark_seen(seen_mask, 8U)) {
        return std::unexpected(ReadError::meta_malformed);
    }
    auto mode_str = parse_json_string(cur);
    if (!mode_str.has_value()) {
        return std::unexpected(mode_str.error());
    }
    if (*mode_str == "buffer") {
        out.mode = proto::CaptureMode::buffer;
        return {};
    }
    if (*mode_str == "stream") {
        out.mode = proto::CaptureMode::stream;
        return {};
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<void, ReadError>
assign_top_complex_field(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                         std::uint32_t& seen_mask) noexcept {
    if (key == "enabled_channels") {
        if (!mark_seen(seen_mask, 5U)) {
            return std::unexpected(ReadError::meta_malformed);
        }
        return parse_enabled_channels(cur, out);
    }
    if (key == "mode") {
        return assign_top_mode_field(cur, out, seen_mask);
    }
    if (key == "device") {
        if (!mark_seen(seen_mask, 11U)) {
            return std::unexpected(ReadError::meta_malformed);
        }
        return parse_device_object(cur, out.device);
    }
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<void, ReadError>
assign_top_field(std::string_view key, JsonCursor& cur, CaptureMetadata& out,
                 std::uint32_t& seen_mask) noexcept {
    using HandlerFn = std::expected<bool, ReadError> (*)(std::string_view, JsonCursor&,
                                                         CaptureMetadata&,
                                                         std::uint32_t&) noexcept;
    constexpr std::array<HandlerFn, 4U> k_handlers = {
        &assign_top_uint_field,
        &assign_top_bool_field,
        &assign_top_double_field,
        &assign_top_string_fields,
    };
    for (const HandlerFn handler : k_handlers) {
        const auto handled = handler(key, cur, out, seen_mask);
        if (!handled.has_value()) {
            return std::unexpected(handled.error());
        }
        if (*handled) {
            return {};
        }
    }
    return assign_top_complex_field(key, cur, out, seen_mask);
}

[[nodiscard]] std::expected<void, ReadError>
validate_parsed_meta_semantics(CaptureMetadata& out) noexcept {
    if (out.format != "u16_le_bitmask") {
        return std::unexpected(ReadError::meta_malformed);
    }
    if (out.sample_rate_hz == 0ULL || (k_ns_per_second % out.sample_rate_hz) != 0ULL) {
        return std::unexpected(ReadError::meta_malformed);
    }
    out.period_ns = k_ns_per_second / out.sample_rate_hz;

    constexpr std::uint64_t k_max_samples =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / sizeof(std::uint16_t);
    if (out.captured_samples > k_max_samples) {
        return std::unexpected(ReadError::meta_malformed);
    }
    if (out.bin_sha256.size() != Sha256::k_hex_len) {
        return std::unexpected(ReadError::meta_malformed);
    }
    for (const char ch : out.bin_sha256) {
        if (!is_lower_hex(ch)) {
            return std::unexpected(ReadError::meta_malformed);
        }
    }
    return {};
}

[[nodiscard]] std::expected<std::string, ReadError>
read_bounded_meta_file(const std::string& meta_path) noexcept {
    std::error_code exists_ec;
    if (!std::filesystem::exists(meta_path, exists_ec) || exists_ec) {
        return std::unexpected(ReadError::meta_missing);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* meta_file = std::fopen(meta_path.c_str(), "rb");
    if (meta_file == nullptr) {
        return std::unexpected(ReadError::meta_read_failed);
    }

    std::string content;
    std::array<char, 4096U> chunk{};
    for (std::size_t iter = 0U; iter < 32U; ++iter) {
        const std::size_t got = std::fread(chunk.data(), 1U, chunk.size(), meta_file);
        if (got > 0U) {
            if (content.size() + got > k_max_meta_file_bytes) {
                // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                static_cast<void>(std::fclose(meta_file));
                return std::unexpected(ReadError::meta_malformed);
            }
            content.append(chunk.data(), got);
        }
        if (std::ferror(meta_file) != 0) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(meta_file));
            return std::unexpected(ReadError::meta_read_failed);
        }
        if (std::feof(meta_file) != 0 || got < chunk.size()) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(meta_file));
            return content;
        }
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static_cast<void>(std::fclose(meta_file));
    return std::unexpected(ReadError::meta_malformed);
}

[[nodiscard]] std::expected<void, ReadError>
verify_bin_sha256_streaming(std::FILE* bin_file, std::uint64_t expected_bytes,
                            std::string_view expected_hex) noexcept {
    if (std::fseek(bin_file, 0L, SEEK_SET) != 0) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    std::vector<std::uint8_t> chunk(k_stream_read_chunk_samples * sizeof(std::uint16_t));
    Sha256 hasher;
    std::uint64_t total_read = 0ULL;

    const std::uint64_t max_chunks = (expected_bytes / chunk.size()) + 2ULL;
    for (std::uint64_t iter = 0ULL; iter < max_chunks; ++iter) {
        const std::size_t got = std::fread(chunk.data(), 1U, chunk.size(), bin_file);
        if (got > 0U) {
            hasher.update(std::span<const std::uint8_t>{chunk.data(), got});
            total_read += static_cast<std::uint64_t>(got);
        }
        if (std::ferror(bin_file) != 0) {
            return std::unexpected(ReadError::bin_read_failed);
        }
        if (std::feof(bin_file) != 0 || got < chunk.size()) {
            break;
        }
    }

    if (total_read != expected_bytes) {
        return std::unexpected(ReadError::size_mismatch);
    }
    const auto digest = hasher.finalize();
    const auto actual_hex = digest_to_hex_lower(digest);
    if (std::string_view{actual_hex.data(), actual_hex.size()} != expected_hex) {
        return std::unexpected(ReadError::sha256_mismatch);
    }
    if (std::fseek(bin_file, 0L, SEEK_SET) != 0) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    return {};
}

} // namespace

std::expected<CaptureMetadata, ReadError> parse_meta_json(std::string_view json_text) noexcept {
    JsonCursor cur{.text = json_text, .pos = 0U};
    if (!cur.consume('{')) {
        return std::unexpected(ReadError::meta_malformed);
    }

    CaptureMetadata out{};
    std::uint32_t seen_mask = 0U;
    for (std::size_t field = 0U; field < 16U; ++field) {
        auto key = parse_json_string(cur);
        if (!key.has_value() || !cur.consume(':')) {
            return std::unexpected(ReadError::meta_malformed);
        }
        if (const auto res = assign_top_field(*key, cur, out, seen_mask); !res.has_value()) {
            return std::unexpected(res.error());
        }
        cur.skip_ws();
        if (cur.peek() == '}') {
            ++cur.pos;
            break;
        }
        if (!cur.consume(',')) {
            return std::unexpected(ReadError::meta_malformed);
        }
    }

    cur.skip_ws();
    if (!cur.eof() ||
        (seen_mask & k_all_top_fields_mask) != k_all_top_fields_mask) {
        return std::unexpected(ReadError::meta_malformed);
    }
    if (const auto sem = validate_parsed_meta_semantics(out); !sem.has_value()) {
        return std::unexpected(sem.error());
    }
    return out;
}

CaptureInput::~CaptureInput() noexcept {
    if (file_ != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static_cast<void>(std::fclose(file_));
        file_ = nullptr;
    }
}

CaptureInput::CaptureInput(CaptureInput&& other) noexcept
    : meta_(std::move(other.meta_)), file_(other.file_), cursor_sample_(other.cursor_sample_) {
    other.file_ = nullptr;
    other.cursor_sample_ = 0ULL;
}

CaptureInput& CaptureInput::operator=(CaptureInput&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (file_ != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static_cast<void>(std::fclose(file_));
    }
    meta_ = std::move(other.meta_);
    file_ = other.file_;
    cursor_sample_ = other.cursor_sample_;
    other.file_ = nullptr;
    other.cursor_sample_ = 0ULL;
    return *this;
}

std::expected<void, ReadError> CaptureInput::seek_sample(std::uint64_t sample_index) noexcept {
    if (file_ == nullptr || sample_index > meta_.captured_samples) {
        return std::unexpected(ReadError::invalid_argument);
    }
    const std::uint64_t byte_offset = sample_index * sizeof(std::uint16_t);
    if (byte_offset > static_cast<std::uint64_t>(std::numeric_limits<long>::max())) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    if (std::fseek(file_, static_cast<long>(byte_offset), SEEK_SET) != 0) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    cursor_sample_ = sample_index;
    return {};
}

std::expected<std::size_t, ReadError>
CaptureInput::read_samples(std::span<std::uint16_t> dst) noexcept {
    if (file_ == nullptr) {
        return std::unexpected(ReadError::invalid_argument);
    }
    if (dst.empty() || cursor_sample_ >= meta_.captured_samples) {
        return 0U;
    }
    const std::uint64_t remaining = meta_.captured_samples - cursor_sample_;
    const auto to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(dst.size(), remaining));
    const std::size_t got = std::fread(dst.data(), sizeof(std::uint16_t), to_read, file_);
    if (got != to_read) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    if constexpr (std::endian::native == std::endian::big) {
        for (std::uint16_t& sample : dst.first(got)) {
            sample = std::byteswap(sample);
        }
    }
    cursor_sample_ += static_cast<std::uint64_t>(got);
    return got;
}

std::expected<std::uint16_t, ReadError>
CaptureInput::read_sample_at(std::uint64_t sample_index) noexcept {
    if (sample_index >= meta_.captured_samples) {
        return std::unexpected(ReadError::invalid_argument);
    }
    if (const auto seek_res = seek_sample(sample_index); !seek_res.has_value()) {
        return std::unexpected(seek_res.error());
    }
    std::array<std::uint16_t, 1U> sample{};
    const auto read_res = read_samples(sample);
    if (!read_res.has_value() || *read_res != 1U) {
        return std::unexpected(ReadError::bin_read_failed);
    }
    return sample.at(0);
}

std::expected<CaptureInput, ReadError> open_capture_input(std::string_view bin_path,
                                                          bool verify_sha256) noexcept {
    if (bin_path.empty()) {
        return std::unexpected(ReadError::invalid_argument);
    }

    const std::string bin_path_str{bin_path};
    const std::string meta_path_str = bin_path_str + ".meta.json";

    const auto meta_text = read_bounded_meta_file(meta_path_str);
    if (!meta_text.has_value()) {
        return std::unexpected(meta_text.error());
    }
    auto meta = parse_meta_json(*meta_text);
    if (!meta.has_value()) {
        return std::unexpected(meta.error());
    }

    const bool invalid_trigger =
        (meta->captured_samples > 0ULL && meta->trigger_sample_index >= meta->captured_samples) ||
        (meta->captured_samples == 0ULL && meta->trigger_sample_index != 0ULL);
    if (invalid_trigger) {
        return std::unexpected(ReadError::trigger_index_out_of_range);
    }

    std::error_code fs_ec;
    if (!std::filesystem::is_regular_file(bin_path_str, fs_ec) || fs_ec) {
        return std::unexpected(ReadError::bin_open_failed);
    }
    const std::uint64_t actual_size = std::filesystem::file_size(bin_path_str, fs_ec);
    if (fs_ec) {
        return std::unexpected(ReadError::bin_open_failed);
    }
    const std::uint64_t expected_size = meta->captured_samples * sizeof(std::uint16_t);
    if (actual_size != expected_size) {
        return std::unexpected(ReadError::size_mismatch);
    }

    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* bin_file = std::fopen(bin_path_str.c_str(), "rb");
    if (bin_file == nullptr) {
        return std::unexpected(ReadError::bin_open_failed);
    }

    if (verify_sha256) {
        const auto sha_res =
            verify_bin_sha256_streaming(bin_file, expected_size, meta->bin_sha256);
        if (!sha_res.has_value()) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(bin_file));
            return std::unexpected(sha_res.error());
        }
    }

    CaptureInput input{};
    input.meta_ = std::move(*meta);
    input.file_ = bin_file;
    input.cursor_sample_ = 0ULL;
    return input;
}

} // namespace atk::storage
