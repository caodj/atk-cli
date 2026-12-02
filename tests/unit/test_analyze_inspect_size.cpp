// ============================================================================
// inspect --json 输出体积上界单测（SPEC §5.2 第 6 项、Gate 3 C6）
//
// 断言：inspect --json 的输出字节数 <= 显式上界
//         k_fixed_json_bytes + --limit * k_max_bytes_per_edge + 通道数 * k_bytes_per_channel
// 使用窗口内边沿数远大于 --limit（>= 100x）的输入：1,050,000 个采样、16 通道全部
// 逐采样翻转（每通道 1,049,999 条边沿），对 --limit ∈ {1, 200, 10000} 与
// 通道数 ∈ {1, 16} 的全部组合断言上界与截断语义。
// ============================================================================

#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/capture_writer.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

// 显式上界（均按最坏 JSON 编码估算，远宽于实现）：
// - 固定头部：schema_version/ok/command/input_bin/window/total_edges/truncated 等字段，
//   加上 in 路径文本，2048 字节充分覆盖；
// - 每条边沿最坏约 {"t_ns":-9223372036854775808,"ch":15,"dir":"falling"}, ≈ 54 字节，取 96；
// - levels_at_from/levels_at_t0 中每通道 "15":1, ≈ 7 字节、两个对象，128 字节充分覆盖。
constexpr std::uint64_t k_fixed_json_bytes = 2048ULL;
constexpr std::uint64_t k_max_bytes_per_edge = 96ULL;
constexpr std::uint64_t k_bytes_per_channel = 128ULL;

constexpr std::uint64_t k_sample_count = 1050000ULL; // 每通道边沿数 = 1049999
constexpr std::uint64_t k_test_rate_hz = 1000000ULL; // period_ns = 1000

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] std::string read_stream_text(std::FILE* file) {
    atk::test::check(std::fflush(file) == 0, "fflush stream");
    atk::test::check(std::fseek(file, 0L, SEEK_END) == 0, "fseek end");
    const auto size_long = std::ftell(file);
    atk::test::check(size_long >= 0L, "ftell");
    atk::test::check(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set");
    std::string text(static_cast<std::size_t>(size_long), '\0');
    if (!text.empty()) {
        atk::test::check(std::fread(text.data(), 1U, text.size(), file) == text.size(), "fread");
    }
    return text;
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
        .out = read_stream_text(out_f.get()),
        .err = read_stream_text(err_f.get()),
    };
}

[[nodiscard]] std::uint64_t extract_json_uint(const std::string& json, std::string_view key) {
    std::string needle = "\"";
    needle.append(key);
    needle.append("\":");
    const std::size_t pos = json.find(needle);
    atk::test::check(pos != std::string::npos, "json key found");
    std::size_t digits_pos = pos + needle.size();
    std::uint64_t value = 0ULL;
    while (digits_pos < json.size() && json.at(digits_pos) >= '0' && json.at(digits_pos) <= '9') {
        const auto digit = static_cast<std::uint64_t>(json.at(digits_pos) - '0');
        value = (value * 10U) + digit;
        ++digits_pos;
    }
    return value;
}

[[nodiscard]] std::size_t count_occurrences(const std::string& haystack, std::string_view needle) {
    std::size_t count = 0U;
    std::size_t pos = haystack.find(needle);
    while (pos != std::string::npos) {
        ++count;
        pos = haystack.find(needle, pos + needle.size());
    }
    return count;
}

// 16 通道全部逐采样翻转：每通道位流的每个字节都是 0xAA（bit k = k&1）。
// 对应采样字 word(i) = (i & 1) ? 0xFFFF : 0x0000，每对相邻采样全部通道翻转。
void write_toggling_capture(const std::filesystem::path& bin_path) {
    constexpr std::uint64_t k_samples_per_channel_bytes = (k_sample_count + 7ULL) / 8ULL;
    const auto byte_len = static_cast<std::size_t>(k_samples_per_channel_bytes);
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    const std::vector<std::uint8_t> toggling_bytes(byte_len, 0xAAU);
    const std::array<std::uint8_t, atk::proto::k_channel_count> enabled = {
        0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U, 13U, 14U, 15U,
    };
    for (std::size_t channel = 0U; channel < enabled.size(); ++channel) {
        streams.at(channel) = {.bytes = toggling_bytes, .bit_offset = 0U, .enabled = true};
    }

    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = k_test_rate_hz,
        .captured_samples = k_sample_count,
        .trigger_sample_index = 0ULL,
        .triggered = false,
        .enabled_channels = enabled,
        .threshold_v = 1.6,
        .actual_threshold_v = 1.6,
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
    atk::test::check(wr.has_value(), "write toggling capture fixture");
}

void run_and_assert_bound(const std::filesystem::path& bin_path, std::uint64_t limit,
                          std::uint8_t channel_count, bool use_single_channel) {
    const std::uint64_t bound = k_fixed_json_bytes + (limit * k_max_bytes_per_edge) +
                                (static_cast<std::uint64_t>(channel_count) * k_bytes_per_channel);
    const std::string limit_text = std::to_string(limit);

    CliRunResult res;
    if (use_single_channel) {
        res = run_cli_args({
            "atk-cli",
            "inspect",
            "--in",
            bin_path.string(),
            "--from",
            "0ns",
            "--to",
            "2s",
            "--limit",
            limit_text,
            "--channels",
            "0",
            "--json",
        });
    } else {
        res = run_cli_args({
            "atk-cli",
            "inspect",
            "--in",
            bin_path.string(),
            "--from",
            "0ns",
            "--to",
            "2s",
            "--limit",
            limit_text,
            "--json",
        });
    }
    atk::test::check(res.code == atk::cli::ExitCode::ok, "inspect size bound run exit 0");
    atk::test::check(res.out.front() == '{' && res.out.back() == '\n', "inspect single json object");
    atk::test::check(res.out.find('\n') == res.out.size() - 1U, "inspect json is one line");

    // 前置条件：窗口内总边沿数远大于 --limit（>= 100x）。
    const std::uint64_t total_edges = extract_json_uint(res.out, "total_edges_in_window");
    const std::uint64_t expected_total =
        (k_sample_count - 1ULL) * static_cast<std::uint64_t>(channel_count);
    atk::test::check(total_edges == expected_total, "inspect total edges in window");
    atk::test::check(total_edges >= (100ULL * limit), "edge count is at least 100x the limit");

    // 上界断言（C6）：输出字节数受 --limit 与通道数严格约束。
    const auto output_bytes = static_cast<std::uint64_t>(res.out.size());
    atk::test::check(output_bytes <= bound, "inspect json bytes within explicit bound");

    // 截断语义：恰好输出 --limit 条边沿，truncated == true。
    const std::size_t edge_count = count_occurrences(res.out, "\"dir\":");
    atk::test::check(edge_count == limit, "inspect returns exactly --limit edges");
    atk::test::check(res.out.contains(R"("truncated":true)"), "inspect truncated flag set");
}

} // namespace

int main() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_analyze_inspect_size";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    const std::filesystem::path bin_path = tmp_dir / "toggling.bin";
    write_toggling_capture(bin_path);

    for (const std::uint64_t limit : {1ULL, 200ULL, 10000ULL}) {
        run_and_assert_bound(bin_path, limit, 16U, false);
        run_and_assert_bound(bin_path, limit, 1U, true);
    }

    std::filesystem::remove_all(tmp_dir);
    static_cast<void>(std::puts("test_analyze_inspect_size: ok"));
    return 0;
}
