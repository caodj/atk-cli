// ============================================================================
// storage/capture_reader 单测（准则 10 读入与损坏校验：REQ-STOR-02/03/04）
//
// 覆盖：
// - capture_writer 写出的 .bin + .meta.json 完整往返解析与跨块流式读取；
// - 全部损坏输入场景（缺少 .meta.json、畸形 .meta.json、文件长度 != captured_samples*2、
//   trigger_sample_index 越界、SHA-256 不匹配、缺少 .bin）；
// - SHA-256 不匹配在 verify_sha256=false（--no-verify）时放行；
// - 经由 CLI stats 与 inspect 验证上述每种损坏输入均返回退出码 6 / CORRUPT_INPUT。
// ============================================================================

#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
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

void write_bytes_file(const std::filesystem::path& path, std::span<const std::uint8_t> data) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path.c_str(), "wb")};
    atk::test::check(file != nullptr, "open file for write");
    if (!data.empty()) {
        atk::test::check(std::fwrite(data.data(), 1U, data.size(), file.get()) == data.size(),
                         "fwrite bytes");
    }
}

void write_text_file(const std::filesystem::path& path, std::string_view text) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(text.data());
    write_bytes_file(path, std::span<const std::uint8_t>{ptr, text.size()});
}

[[nodiscard]] std::string read_tmp_file(std::FILE* file) {
    atk::test::check(std::fflush(file) == 0, "fflush tmpfile");
    atk::test::check(std::fseek(file, 0L, SEEK_END) == 0, "fseek end");
    const long size_long = std::ftell(file);
    atk::test::check(size_long >= 0L, "ftell");
    atk::test::check(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set");
    std::string out(static_cast<std::size_t>(size_long), '\0');
    if (!out.empty()) {
        atk::test::check(std::fread(out.data(), 1U, out.size(), file) == out.size(), "fread");
    }
    return out;
}

struct CliRunResult {
    atk::cli::ExitCode code{atk::cli::ExitCode::ok};
    std::string out;
    std::string err;
};

[[nodiscard]] CliRunResult run_cli_args(const std::vector<std::string_view>& args) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile out_f{std::tmpfile()};
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile err_f{std::tmpfile()};
    atk::test::check(out_f != nullptr && err_f != nullptr, "tmpfiles");

    const atk::cli::CliContext ctx{
        .factory = nullptr,
        .out = out_f.get(),
        .err = err_f.get(),
        .version = "0.1.0-test",
        .install_signal_handlers = false,
    };
    const auto rc = atk::cli::run_cli(std::span<const std::string_view>{args}, ctx);
    return CliRunResult{
        .code = rc,
        .out = read_tmp_file(out_f.get()),
        .err = read_tmp_file(err_f.get()),
    };
}

void write_valid_sample_capture(const std::filesystem::path& bin_path,
                                std::uint64_t sample_count, std::uint64_t trigger_idx,
                                std::vector<std::uint16_t>& expected_samples) {
    const auto byte_len = static_cast<std::size_t>((sample_count + 7ULL) / 8ULL);
    std::vector<std::uint8_t> ch0_bits(byte_len, 0U);
    std::vector<std::uint8_t> ch7_bits(byte_len, 0U);
    expected_samples.resize(static_cast<std::size_t>(sample_count));

    for (std::size_t idx = 0U; idx < expected_samples.size(); ++idx) {
        const unsigned bit0 = ((idx / 5U) & 1U);
        const unsigned bit7 = ((idx / 9U) & 1U);
        if (bit0 != 0U) {
            ch0_bits.at(idx >> 3U) =
                static_cast<std::uint8_t>(ch0_bits.at(idx >> 3U) | (1U << (idx & 7U)));
        }
        if (bit7 != 0U) {
            ch7_bits.at(idx >> 3U) =
                static_cast<std::uint8_t>(ch7_bits.at(idx >> 3U) | (1U << (idx & 7U)));
        }
        expected_samples.at(idx) = static_cast<std::uint16_t>(bit0 | (bit7 << 7U));
    }

    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    streams.at(0) = {.bytes = ch0_bits, .bit_offset = 0U, .enabled = true};
    streams.at(7) = {.bytes = ch7_bits, .bit_offset = 0U, .enabled = true};

    const std::array<std::uint8_t, 2U> channels = {0U, 7U};
    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = 20'000'000ULL,
        .captured_samples = sample_count,
        .trigger_sample_index = trigger_idx,
        .triggered = true,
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

    std::vector<std::uint16_t> chunk(1024U);
    const auto wr = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk);
    atk::test::check(wr.has_value(), "write valid sample capture");
}

void assert_both_cli_corrupt(const std::filesystem::path& bin_path, const char* label) {
    const std::string path_str = bin_path.string();
    const auto stats_res = run_cli_args({"atk-cli", "stats", "--in", path_str, "--json"});
    atk::test::check(stats_res.code == atk::cli::ExitCode::internal_error, label);
    atk::test::check(stats_res.out.contains("\"CORRUPT_INPUT\""), label);

    const auto inspect_res = run_cli_args({
        "atk-cli",
        "inspect",
        "--in",
        path_str,
        "--from",
        "-1us",
        "--to",
        "1us",
        "--json",
    });
    atk::test::check(inspect_res.code == atk::cli::ExitCode::internal_error, label);
    atk::test::check(inspect_res.out.contains("\"CORRUPT_INPUT\""), label);
}

void test_valid_roundtrip_and_streaming(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "roundtrip.bin";
    std::vector<std::uint16_t> expected;
    // 超过单个 32768-sample 读块，覆盖跨块流式读取
    write_valid_sample_capture(bin_path, 40000ULL, 1234ULL, expected);

    auto input = atk::storage::open_capture_input(bin_path.string(), true);
    atk::test::check(input.has_value(), "open_capture_input must succeed on valid capture");
    const auto& meta = input->metadata();
    atk::test::check(meta.format == "u16_le_bitmask", "format");
    atk::test::check(meta.sample_rate_hz == 20'000'000ULL && meta.period_ns == 50ULL,
                     "sample_rate_hz and period_ns");
    atk::test::check(meta.captured_samples == 40000ULL, "captured_samples");
    atk::test::check(meta.trigger_sample_index == 1234ULL && meta.triggered, "trigger");
    atk::test::check(meta.enabled_channel_count == 2U && meta.enabled_channels.at(0) == 0U &&
                         meta.enabled_channels.at(1) == 7U,
                     "enabled_channels");
    atk::test::check(meta.mode == atk::proto::CaptureMode::buffer && !meta.rle_enabled &&
                         !meta.overflow,
                     "mode/flags");
    atk::test::check(meta.device.model == "ATK-DL16" && meta.device.mcu_fw == "2.3" &&
                         meta.device.fpga_fw == "1.20",
                     "device");

    std::vector<std::uint16_t> buf(777U);
    std::size_t read_total = 0U;
    for (std::size_t iter = 0U; iter < 100U && read_total < expected.size(); ++iter) {
        const auto got = input->read_samples(buf);
        atk::test::check(got.has_value() && *got > 0U, "streaming read_samples");
        for (std::size_t idx = 0U; idx < *got; ++idx) {
            atk::test::check(buf.at(idx) == expected.at(read_total + idx),
                             "streamed sample matches written sample");
        }
        read_total += *got;
    }
    atk::test::check(read_total == expected.size(), "read exact total samples");

    const auto at_trig = input->read_sample_at(1234ULL);
    atk::test::check(at_trig.has_value() && *at_trig == expected.at(1234U), "read_sample_at");
}

void test_corrupt_meta_and_length(const std::filesystem::path& dir) {
    // 1. 仅有 .bin 没有 .meta.json
    const std::filesystem::path orphan_bin = dir / "orphan.bin";
    const std::array<std::uint8_t, 200U> zeros{};
    write_bytes_file(orphan_bin, zeros);
    const auto orphan_res = atk::storage::open_capture_input(orphan_bin.string(), true);
    atk::test::check(!orphan_res.has_value() &&
                         orphan_res.error() == atk::storage::ReadError::meta_missing,
                     "missing meta returns meta_missing");
    assert_both_cli_corrupt(orphan_bin, "CLI stats/inspect missing meta -> 6 CORRUPT_INPUT");

    // 2. 畸形 .meta.json
    const std::filesystem::path bad_meta_bin = dir / "bad_meta.bin";
    std::vector<std::uint16_t> unused;
    write_valid_sample_capture(bad_meta_bin, 200ULL, 10ULL, unused);
    write_text_file(dir / "bad_meta.bin.meta.json",
                    R"({"format":"u16_le_bitmask","captured_samples":200)");
    const auto bad_meta_res = atk::storage::open_capture_input(bad_meta_bin.string(), true);
    atk::test::check(!bad_meta_res.has_value() &&
                         bad_meta_res.error() == atk::storage::ReadError::meta_malformed,
                     "malformed meta returns meta_malformed");
    assert_both_cli_corrupt(bad_meta_bin, "CLI stats/inspect malformed meta -> 6 CORRUPT_INPUT");

    // 3. 文件长度 != captured_samples * 2
    const std::filesystem::path bad_len_bin = dir / "bad_len.bin";
    write_valid_sample_capture(bad_len_bin, 200ULL, 10ULL, unused);
    std::filesystem::resize_file(bad_len_bin, 398U);
    const auto bad_len_res = atk::storage::open_capture_input(bad_len_bin.string(), false);
    atk::test::check(!bad_len_res.has_value() &&
                         bad_len_res.error() == atk::storage::ReadError::size_mismatch,
                     "wrong length returns size_mismatch even with --no-verify");
    assert_both_cli_corrupt(bad_len_bin, "CLI stats/inspect wrong length -> 6 CORRUPT_INPUT");
}

void test_corrupt_trigger_and_sha256(const std::filesystem::path& dir) {
    // 4. trigger_sample_index 越界（== captured_samples）
    std::vector<std::uint16_t> unused;
    const std::filesystem::path bad_trig_bin = dir / "bad_trig.bin";
    write_valid_sample_capture(bad_trig_bin, 200ULL, 200ULL, unused);
    const auto bad_trig_res = atk::storage::open_capture_input(bad_trig_bin.string(), false);
    atk::test::check(!bad_trig_res.has_value() &&
                         bad_trig_res.error() == atk::storage::ReadError::trigger_index_out_of_range,
                     "trigger_sample_index >= captured_samples returns trigger_index_out_of_range");
    assert_both_cli_corrupt(bad_trig_bin, "CLI stats/inspect bad trigger index -> 6 CORRUPT_INPUT");

    // 5. SHA-256 不匹配：默认返回 6 CORRUPT_INPUT，加 --no-verify 放行退出 0
    const std::filesystem::path bad_sha_bin = dir / "bad_sha.bin";
    write_valid_sample_capture(bad_sha_bin, 200ULL, 20ULL, unused);
    {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        const UniqueFile file{std::fopen(bad_sha_bin.c_str(), "r+b")};
        atk::test::check(file != nullptr, "open bad_sha.bin for mutation");
        std::uint8_t first_byte = 0U;
        atk::test::check(std::fread(&first_byte, 1U, 1U, file.get()) == 1U, "read byte 0");
        first_byte ^= 0x01U;
        atk::test::check(std::fseek(file.get(), 0L, SEEK_SET) == 0, "fseek 0");
        atk::test::check(std::fwrite(&first_byte, 1U, 1U, file.get()) == 1U, "write flipped byte");
    }
    const auto sha_fail = atk::storage::open_capture_input(bad_sha_bin.string(), true);
    atk::test::check(!sha_fail.has_value() &&
                         sha_fail.error() == atk::storage::ReadError::sha256_mismatch,
                     "mutated .bin returns sha256_mismatch");
    assert_both_cli_corrupt(bad_sha_bin, "CLI stats/inspect sha256 mismatch -> 6 CORRUPT_INPUT");

    const auto sha_skip = atk::storage::open_capture_input(bad_sha_bin.string(), false);
    atk::test::check(sha_skip.has_value(), "sha256 mismatch passes when verify_sha256=false");

    const std::string bad_sha_str = bad_sha_bin.string();
    const auto stats_noverify =
        run_cli_args({"atk-cli", "stats", "--in", bad_sha_str, "--no-verify", "--json"});
    atk::test::check(stats_noverify.code == atk::cli::ExitCode::ok &&
                         stats_noverify.out.contains("\"ok\":true"),
                     "stats --no-verify passes on sha256 mismatch");
    const auto inspect_noverify = run_cli_args({
        "atk-cli",
        "inspect",
        "--in",
        bad_sha_str,
        "--from",
        "-1us",
        "--to",
        "1us",
        "--no-verify",
        "--json",
    });
    atk::test::check(inspect_noverify.code == atk::cli::ExitCode::ok &&
                         inspect_noverify.out.contains("\"ok\":true"),
                     "inspect --no-verify passes on sha256 mismatch");
}

void test_meta_parser_edge_cases() {
    const std::string_view bad_format =
        R"({"format":"raw","sample_rate_hz":20000000,"captured_samples":10,"trigger_sample_index":0,)"
        R"("triggered":false,"enabled_channels":[0],"threshold_v":1.6,"actual_threshold_v":1.6,)"
        R"("mode":"buffer","rle_enabled":false,"overflow":false,)"
        R"("device":{"model":"ATK-DL16","level":0,"mcu_fw":"2.3","fpga_fw":"1.20","usb":"2.0","usb_path":"1-2"},)"
        R"("timestamp_utc":"2026-12-02T12:00:00Z",)"
        R"("bin_sha256":"0000000000000000000000000000000000000000000000000000000000000000",)"
        R"("atk_cli_version":"0.1.0"})";
    atk::test::check(!atk::storage::parse_meta_json(bad_format).has_value(),
                     "reject unexpected format");

    const std::string_view bad_channels =
        R"({"format":"u16_le_bitmask","sample_rate_hz":20000000,"captured_samples":10,"trigger_sample_index":0,)"
        R"("triggered":false,"enabled_channels":[2,1],"threshold_v":1.6,"actual_threshold_v":1.6,)"
        R"("mode":"buffer","rle_enabled":false,"overflow":false,)"
        R"("device":{"model":"ATK-DL16","level":0,"mcu_fw":"2.3","fpga_fw":"1.20","usb":"2.0","usb_path":"1-2"},)"
        R"("timestamp_utc":"2026-12-02T12:00:00Z",)"
        R"("bin_sha256":"0000000000000000000000000000000000000000000000000000000000000000",)"
        R"("atk_cli_version":"0.1.0"})";
    atk::test::check(!atk::storage::parse_meta_json(bad_channels).has_value(),
                     "reject unsorted enabled_channels");

    const std::string_view bad_sha_upper =
        R"({"format":"u16_le_bitmask","sample_rate_hz":20000000,"captured_samples":10,"trigger_sample_index":0,)"
        R"("triggered":false,"enabled_channels":[0],"threshold_v":1.6,"actual_threshold_v":1.6,)"
        R"("mode":"buffer","rle_enabled":false,"overflow":false,)"
        R"("device":{"model":"ATK-DL16","level":0,"mcu_fw":"2.3","fpga_fw":"1.20","usb":"2.0","usb_path":"1-2"},)"
        R"("timestamp_utc":"2026-12-02T12:00:00Z",)"
        R"("bin_sha256":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",)"
        R"("atk_cli_version":"0.1.0"})";
    atk::test::check(!atk::storage::parse_meta_json(bad_sha_upper).has_value(),
                     "reject uppercase bin_sha256");
}

// 可选字段 trigger_source：存在（值恒为 "hardware"）与缺失都要兼容（SPEC §6）。
void test_meta_trigger_source_optional() {
    const std::string_view sha =
        "0000000000000000000000000000000000000000000000000000000000000000";
    const std::string prefix =
        R"({"format":"u16_le_bitmask","sample_rate_hz":20000000,"captured_samples":10,)"
        R"("trigger_sample_index":0,"triggered":false,)"
        R"("enabled_channels":[0],"threshold_v":1.6,"actual_threshold_v":1.6,)"
        R"("mode":"buffer","rle_enabled":false,"overflow":false,)"
        R"("device":{"model":"ATK-DL16","level":0,"mcu_fw":"2.3","fpga_fw":"1.20","usb":"2.0","usb_path":"1-2"},)"
        R"("timestamp_utc":"2026-12-02T12:00:00Z","bin_sha256":")" + std::string{sha} +
        R"(","atk_cli_version":"0.1.0")";

    // 缺失 trigger_source：兼容（--trigger none 或旧版文件）
    const std::string without = prefix + "}";
    const auto meta_without = atk::storage::parse_meta_json(without);
    atk::test::check(meta_without.has_value() && !meta_without->hardware_trigger,
                     "meta without trigger_source parses, hardware_trigger=false");

    // 存在 trigger_source:"hardware"：兼容并置位
    const std::string with = prefix + R"(,"trigger_source":"hardware"})";
    const auto meta_with = atk::storage::parse_meta_json(with);
    atk::test::check(meta_with.has_value() && meta_with->hardware_trigger,
                     "meta with trigger_source=hardware parses, hardware_trigger=true");

    // 未知值拒绝（写入端只会产出 "hardware"）
    const std::string bad_value = prefix + R"(,"trigger_source":"software"})";
    atk::test::check(!atk::storage::parse_meta_json(bad_value).has_value(),
                     "trigger_source with unknown value must be rejected");

    // 重复字段拒绝
    const std::string dup =
        prefix + R"(,"trigger_source":"hardware","trigger_source":"hardware"})";
    atk::test::check(!atk::storage::parse_meta_json(dup).has_value(),
                     "duplicate trigger_source must be rejected");
}

} // namespace

int main() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_storage_reader";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    test_valid_roundtrip_and_streaming(tmp_dir);
    test_corrupt_meta_and_length(tmp_dir);
    test_corrupt_trigger_and_sha256(tmp_dir);
    test_meta_parser_edge_cases();
    test_meta_trigger_source_optional();

    std::filesystem::remove_all(tmp_dir);
    static_cast<void>(std::puts("test_storage_reader: ok"));
    return 0;
}
