// ============================================================================
// storage/capture_writer 单测（准则 10 写出侧：REQ-STOR-01/02/03）
//
// 验证：跨分块流式转置、.bin 逐采样内容、.meta.json 全量 15 个必选字段与可选的
// trigger_source 字段、原子写入顺序（.tmp -> rename，meta 在 bin 之后）、
// 失败/中断无残留 .tmp 或孤立 .bin。
// ============================================================================

#include "check.hpp"
#include "core/sys_posix.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/capture_reader.hpp"
#include "storage/capture_writer.hpp"
#include "storage/sha256.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] std::vector<std::uint8_t> read_all_bytes(const std::filesystem::path& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path.c_str(), "rb")};
    atk::test::check(file != nullptr, "expected output file must open");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_END) == 0, "fseek end");
    const long size_long = std::ftell(file.get());
    atk::test::check(size_long >= 0L, "ftell >= 0");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_SET) == 0, "fseek set");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size_long));
    if (!bytes.empty()) {
        atk::test::check(std::fread(bytes.data(), 1U, bytes.size(), file.get()) == bytes.size(),
                         "fread full file");
    }
    return bytes;
}

[[nodiscard]] std::string read_all_text(const std::filesystem::path& path) {
    const auto bytes = read_all_bytes(path);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

struct OrderCheckContext {
    std::filesystem::path bin_path;
    std::filesystem::path bin_tmp;
    std::filesystem::path meta_path;
    std::filesystem::path meta_tmp;
    std::uint64_t expected_bin_bytes{0ULL};
    bool saw_before_bin_rename{false};
    bool saw_after_bin_rename{false};
    bool saw_before_meta_rename{false};
    bool fail_before_bin_rename{false};
    bool fail_before_meta_rename{false};
};

bool hook_before_bin_rename(void* raw) noexcept {
    auto* ctx = static_cast<OrderCheckContext*>(raw);
    ctx->saw_before_bin_rename = true;
    atk::test::check(std::filesystem::exists(ctx->bin_tmp), ".bin.tmp must exist before rename");
    atk::test::check(std::filesystem::file_size(ctx->bin_tmp) == ctx->expected_bin_bytes,
                     ".bin.tmp size must equal captured_samples * 2");
    atk::test::check(!std::filesystem::exists(ctx->bin_path), ".bin must not exist before rename");
    atk::test::check(!std::filesystem::exists(ctx->meta_path),
                     ".meta.json must not exist before .bin rename");
    return !ctx->fail_before_bin_rename;
}

bool hook_after_bin_rename(void* raw) noexcept {
    auto* ctx = static_cast<OrderCheckContext*>(raw);
    ctx->saw_after_bin_rename = true;
    atk::test::check(std::filesystem::exists(ctx->bin_path), ".bin must exist after rename");
    atk::test::check(!std::filesystem::exists(ctx->bin_tmp), ".bin.tmp must be gone after rename");
    atk::test::check(!std::filesystem::exists(ctx->meta_path),
                     ".meta.json must be written after .bin rename");
    return true;
}

bool hook_before_meta_rename(void* raw) noexcept {
    auto* ctx = static_cast<OrderCheckContext*>(raw);
    ctx->saw_before_meta_rename = true;
    atk::test::check(std::filesystem::exists(ctx->meta_tmp),
                     ".meta.json.tmp must exist before meta rename");
    atk::test::check(!std::filesystem::exists(ctx->meta_path),
                     ".meta.json must not exist before meta rename");
    return !ctx->fail_before_meta_rename;
}

void build_test_streams(std::vector<std::uint8_t>& ch0_buf, std::vector<std::uint8_t>& ch5_buf,
                        std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count>& streams) {
    // 1024 samples -> 129 bytes per channel (with non-zero bit_offset = 3 on ch0, 5 on ch5)
    ch0_buf.resize(130U);
    ch5_buf.resize(130U);
    for (std::size_t idx = 0U; idx < 130U; ++idx) {
        ch0_buf.at(idx) = static_cast<std::uint8_t>(((idx * 29U) + 3U) & 0xFFU);
        ch5_buf.at(idx) = static_cast<std::uint8_t>(((idx * 53U) + 11U) & 0xFFU);
    }
    streams = {};
    streams.at(0) = {.bytes = ch0_buf, .bit_offset = 3U, .enabled = true};
    streams.at(5) = {.bytes = ch5_buf, .bit_offset = 5U, .enabled = true};
}

void verify_bin_and_meta(const std::filesystem::path& bin_path,
                         const std::filesystem::path& meta_path,
                         const std::vector<std::uint8_t>& ch0_buf,
                         const std::vector<std::uint8_t>& ch5_buf,
                         std::string_view expected_sha256) {
    const auto bin_bytes = read_all_bytes(bin_path);
    atk::test::check(bin_bytes.size() == std::size_t{2048U}, ".bin size == 2048");
    const auto actual_sha = atk::storage::sha256_hex_lower(bin_bytes);
    atk::test::check(std::string_view{actual_sha.data(), actual_sha.size()} == expected_sha256,
                     "returned sha256 matches actual .bin bytes");

    for (std::size_t sample_idx = 0U; sample_idx < 1024U; ++sample_idx) {
        const std::uint16_t got =
            static_cast<std::uint16_t>(bin_bytes.at(sample_idx * 2U)) |
            static_cast<std::uint16_t>(static_cast<unsigned>(bin_bytes.at((sample_idx * 2U) + 1U))
                                       << 8U);
        const std::size_t bit0 = sample_idx + 3U;
        const std::size_t bit5 = sample_idx + 5U;
        const unsigned ch0_val =
            (static_cast<unsigned>(ch0_buf.at(bit0 >> 3U)) >> (bit0 & 7U)) & 1U;
        const unsigned ch5_val =
            (static_cast<unsigned>(ch5_buf.at(bit5 >> 3U)) >> (bit5 & 7U)) & 1U;
        const auto expected = static_cast<std::uint16_t>(ch0_val | (ch5_val << 5U));
        atk::test::check(got == expected, "sample value mismatch in .bin");
    }

    const std::string meta_json = read_all_text(meta_path);
    const std::array<std::string_view, 16U> required_fields = {
        R"("format":"u16_le_bitmask")",
        R"("sample_rate_hz":20000000)",
        R"("captured_samples":1024)",
        R"("trigger_sample_index":100)",
        R"("triggered":true)",
        // 硬件触发采集必须带 trigger_source（SPEC §6，本轮新增字段）
        R"("trigger_source":"hardware")",
        R"("enabled_channels":[0,5])",
        R"("threshold_v":1.65)",
        R"("actual_threshold_v":1.7)",
        R"("mode":"buffer")",
        R"("rle_enabled":false)",
        R"("overflow":false)",
        R"("device":{"model":"ATK-DL16","level":0,"mcu_fw":"2.3","fpga_fw":"1.20","usb":"2.0","usb_path":"replay"})",
        R"("timestamp_utc":"2026-12-02T12:00:00Z")",
        R"("bin_sha256":")",
        R"("atk_cli_version":"0.1.0")",
    };
    for (const std::string_view needle : required_fields) {
        atk::test::check(meta_json.contains(needle), "missing required REQ-STOR-02 field");
    }
    atk::test::check(meta_json.contains(expected_sha256), "meta.json must contain exact bin_sha256");
    atk::test::check(!meta_json.empty() && meta_json.back() == '\n',
                     "meta.json ends with newline");
}

void test_atomic_write_and_order(const std::filesystem::path& dir) {
    std::vector<std::uint8_t> ch0_buf;
    std::vector<std::uint8_t> ch5_buf;
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    build_test_streams(ch0_buf, ch5_buf, streams);

    const std::array<std::uint8_t, 2U> channels = {0U, 5U};
    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = 20'000'000ULL,
        .captured_samples = 1024ULL,
        .trigger_sample_index = 100ULL,
        .triggered = true,
        .hardware_trigger = true,
        .enabled_channels = channels,
        .threshold_v = 1.65,
        .actual_threshold_v = 1.7,
        .mode = atk::proto::CaptureMode::buffer,
        .rle_enabled = false,
        .overflow = false,
        .device =
            {
                .model = "ATK-DL16",
                .level = 0U,
                .mcu_fw = "2.3",
                .fpga_fw = "1.20",
                .usb = "2.0",
                .usb_path = "replay",
            },
        .timestamp_utc = "2026-12-02T12:00:00Z",
        .atk_cli_version = "0.1.0",
    };

    const std::filesystem::path bin_path = dir / "ok.bin";
    OrderCheckContext ctx{
        .bin_path = bin_path,
        .bin_tmp = std::filesystem::path{bin_path.string() + ".tmp"},
        .meta_path = std::filesystem::path{bin_path.string() + ".meta.json"},
        .meta_tmp = std::filesystem::path{bin_path.string() + ".meta.json.tmp"},
        .expected_bin_bytes = 2048ULL,
    };
    const atk::storage::WriteHooks hooks{
        .before_bin_rename = &hook_before_bin_rename,
        .after_bin_rename = &hook_after_bin_rename,
        .before_meta_rename = &hook_before_meta_rename,
        .context = &ctx,
    };

    // 使用 128 采样小分块，强迫跨越 8 个分块验证流式分块转置
    std::vector<std::uint16_t> chunk_buf(128U);
    const auto res = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk_buf,
                                                       &hooks);
    atk::test::check(res.has_value(), "write_capture_files must succeed");
    atk::test::check(ctx.saw_before_bin_rename && ctx.saw_after_bin_rename &&
                         ctx.saw_before_meta_rename,
                     "all write order checkpoints observed");
    atk::test::check(!std::filesystem::exists(ctx.bin_tmp) &&
                         !std::filesystem::exists(ctx.meta_tmp),
                     "no leftover .tmp files");

    verify_bin_and_meta(bin_path, ctx.meta_path, ch0_buf, ch5_buf, res->sha256_view());
}

void run_injected_failure(const std::filesystem::path& bin_path, bool fail_at_meta) {
    std::vector<std::uint8_t> ch0_buf;
    std::vector<std::uint8_t> ch5_buf;
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    build_test_streams(ch0_buf, ch5_buf, streams);

    const std::array<std::uint8_t, 2U> channels = {0U, 5U};
    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = 20'000'000ULL,
        .captured_samples = 1024ULL,
        .trigger_sample_index = 0ULL,
        .triggered = false,
        .enabled_channels = channels,
        .threshold_v = 1.6,
        .actual_threshold_v = 1.6,
        .mode = atk::proto::CaptureMode::buffer,
        .rle_enabled = false,
        .overflow = false,
        .device = {.model = "ATK-DL16", .level = 0U, .mcu_fw = "2.3", .fpga_fw = "1.20", .usb = "2.0", .usb_path = "replay"},
        .timestamp_utc = "2026-12-02T12:00:00Z",
        .atk_cli_version = "0.1.0",
    };

    OrderCheckContext ctx{
        .bin_path = bin_path,
        .bin_tmp = std::filesystem::path{bin_path.string() + ".tmp"},
        .meta_path = std::filesystem::path{bin_path.string() + ".meta.json"},
        .meta_tmp = std::filesystem::path{bin_path.string() + ".meta.json.tmp"},
        .expected_bin_bytes = 2048ULL,
        .fail_before_bin_rename = !fail_at_meta,
        .fail_before_meta_rename = fail_at_meta,
    };
    const atk::storage::WriteHooks hooks{
        .before_bin_rename = &hook_before_bin_rename,
        .after_bin_rename = fail_at_meta ? &hook_after_bin_rename : nullptr,
        .before_meta_rename = fail_at_meta ? &hook_before_meta_rename : nullptr,
        .context = &ctx,
    };
    std::vector<std::uint16_t> chunk_buf(256U);
    const auto res =
        atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk_buf, &hooks);
    atk::test::check(!res.has_value(), "injected failure must return error");
    atk::test::check(!std::filesystem::exists(ctx.bin_tmp) &&
                         !std::filesystem::exists(ctx.meta_tmp) &&
                         !std::filesystem::exists(ctx.bin_path) &&
                         !std::filesystem::exists(ctx.meta_path),
                     "no leftover .tmp or orphan .bin after failure");
}

void test_failure_cleanup(const std::filesystem::path& dir) {
    run_injected_failure(dir / "fail_bin.bin", false);
    run_injected_failure(dir / "fail_meta.bin", true);
}

// trigger_source 仅在硬件触发采集时写出（SPEC §5.3/§6）；读取端兼容存在/缺失。
void test_trigger_source_presence(const std::filesystem::path& dir) {
    std::vector<std::uint8_t> ch0_buf;
    std::vector<std::uint8_t> ch5_buf;
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    build_test_streams(ch0_buf, ch5_buf, streams);
    const std::array<std::uint8_t, 2U> channels = {0U, 5U};

    const auto write_case = [&](const std::filesystem::path& bin_path, bool hardware) {
        const atk::storage::CaptureMetaParams meta{
            .sample_rate_hz = 20'000'000ULL,
            .captured_samples = 1024ULL,
            .trigger_sample_index = hardware ? 100ULL : 0ULL,
            .triggered = hardware,
            .hardware_trigger = hardware,
            .enabled_channels = channels,
            .threshold_v = 1.6,
            .actual_threshold_v = 1.6,
            .mode = atk::proto::CaptureMode::buffer,
            .rle_enabled = false,
            .overflow = false,
            .device = {.model = "ATK-DL16", .level = 0U, .mcu_fw = "2.3", .fpga_fw = "1.20",
                       .usb = "2.0", .usb_path = "replay",},
            .timestamp_utc = "2026-12-02T12:00:00Z",
            .atk_cli_version = "0.1.0",
        };
        std::vector<std::uint16_t> chunk_buf(128U);
        const auto res = atk::storage::write_capture_files(bin_path.string(), streams, meta,
                                                           chunk_buf, nullptr);
        atk::test::check(res.has_value(), "trigger_source case must write");
        return read_all_text(std::filesystem::path{bin_path.string() + ".meta.json"});
    };

    const std::string hw_json = write_case(dir / "ts_hw.bin", true);
    atk::test::check(hw_json.contains(R"("trigger_source":"hardware")"),
                     "hardware capture meta must contain trigger_source");
    const auto hw_meta = atk::storage::parse_meta_json(hw_json);
    atk::test::check(hw_meta.has_value() && hw_meta->hardware_trigger,
                     "reader must expose trigger_source=hardware");

    const std::string none_json = write_case(dir / "ts_none.bin", false);
    atk::test::check(!none_json.contains("trigger_source"),
                     "--trigger none meta must not contain trigger_source");
    const auto none_meta = atk::storage::parse_meta_json(none_json);
    atk::test::check(none_meta.has_value() && !none_meta->hardware_trigger,
                     "reader must tolerate missing trigger_source");
}

} // namespace

int main() {
    atk::core::clear_interrupt_request();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_storage_writer";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    test_atomic_write_and_order(dir);
    test_failure_cleanup(dir);
    test_trigger_source_presence(dir);

    std::filesystem::remove_all(dir);
    static_cast<void>(std::puts("test_storage_writer: ok"));
    return 0;
}
