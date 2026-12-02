// ============================================================================
// L5 analyze（stats / inspect）与 CLI 集成单测（准则 11）
//
// 覆盖：
// - 随机频率/占空比/采样率的合成方波（固定种子 PRNG，24 组）：频率、占空比、
//   high_ns / low_ns 误差均 <= 1 个采样；
// - null 边界（常 0/常 1、单边沿、仅单个完整高/低脉冲、首边沿为下降沿的 3 边沿完整周期）；
// - glitches 计数与 --glitch-max-samples 阈值，以及首尾截断半脉冲排除规则；
// - inspect：(t_ns, ch) 升序含多通道同时跳变、窗口起点处边沿归属语义、--limit 截断与
//   truncated/total_edges_in_window、双端窗口裁剪与空窗、负时间 ceil/floor 换算、
//   levels_at_from 与 levels_at_t0、非法参数与未启用通道返回退出码 2。
// ============================================================================

#include "analyze/analyze.hpp"
#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"
#include "storage/capture_writer.hpp"
#include "storage/sha256.hpp"

#include <array>
#include <cmath>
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

void write_synthetic_capture(const std::filesystem::path& bin_path, std::uint64_t sample_rate_hz,
                             std::uint64_t trigger_idx, std::span<const std::uint8_t> enabled_chs,
                             std::span<const std::uint16_t> samples) {
    // 直接将 u16 LE 样本经 write_capture_files 同格式写出（用真实 capture_writer 构造双文件）
    const std::size_t bit_bytes = (samples.size() + 7U) / 8U;
    std::array<std::vector<std::uint8_t>, atk::proto::k_channel_count> ch_bufs{};
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};

    for (const std::uint8_t ch_id : enabled_chs) {
        ch_bufs.at(ch_id).assign(bit_bytes, 0U);
        std::size_t idx = 0U;
        for (const std::uint16_t word : samples) {
            if ((static_cast<unsigned>(word) & (1U << ch_id)) != 0U) {
                ch_bufs.at(ch_id).at(idx >> 3U) =
                    static_cast<std::uint8_t>(ch_bufs.at(ch_id).at(idx >> 3U) | (1U << (idx & 7U)));
            }
            ++idx;
        }
        streams.at(ch_id) = {.bytes = ch_bufs.at(ch_id), .bit_offset = 0U, .enabled = true};
    }

    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = sample_rate_hz,
        .captured_samples = static_cast<std::uint64_t>(samples.size()),
        .trigger_sample_index = trigger_idx,
        .triggered = (trigger_idx > 0ULL),
        .enabled_channels = enabled_chs,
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
    atk::test::check(wr.has_value(), "write synthetic capture");
}

[[nodiscard]] std::string read_tmp_file(std::FILE* file) {
    atk::test::check(std::fflush(file) == 0, "fflush");
    atk::test::check(std::fseek(file, 0L, SEEK_END) == 0, "fseek end");
    const long len = std::ftell(file);
    atk::test::check(len >= 0L, "ftell");
    atk::test::check(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set");
    std::string text(static_cast<std::size_t>(len), '\0');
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
        .out = read_tmp_file(out_f.get()),
        .err = read_tmp_file(err_f.get()),
    };
}

void verify_random_square_wave_case(const std::filesystem::path& bin_path, std::uint64_t rate_hz,
                                    double freq_hz, double duty_pct, double phase_frac) {
    const double period_samples = static_cast<double>(rate_hz) / freq_hz;
    const double period_ns = 1e9 / static_cast<double>(rate_hz);
    const double true_high_ns = period_samples * (duty_pct / 100.0) * period_ns;
    const double true_low_ns = period_samples * ((100.0 - duty_pct) / 100.0) * period_ns;

    constexpr std::size_t k_sample_count = 4096U;
    std::vector<std::uint16_t> samples(k_sample_count, 0U);
    const double high_thresh = duty_pct / 100.0;

    for (std::size_t idx = 0U; idx < k_sample_count; ++idx) {
        const double cyc = std::fmod((static_cast<double>(idx) / period_samples) + phase_frac, 1.0);
        if (cyc < high_thresh) {
            samples.at(idx) = 0x0001U;
        }
    }

    const std::array<std::uint8_t, 1U> chs = {0U};
    write_synthetic_capture(bin_path, rate_hz, 0ULL, chs, samples);

    auto input = atk::storage::open_capture_input(bin_path.string(), true);
    atk::test::check(input.has_value(), "open random square wave capture");
    const auto stats = atk::analyze::compute_stats(*input, {}, 1ULL);
    atk::test::check(stats.has_value() && stats->channels.size() == 1U, "compute_stats ok");

    const auto& ch0 = stats->channels.at(0);
    if (!ch0.freq_hz_median.has_value() || !ch0.duty_pct_median.has_value() ||
        !ch0.high_ns.has_value() || !ch0.low_ns.has_value()) {
        atk::test::check(false, "square wave must have freq, duty, high_ns, and low_ns");
        return;
    }

    const double measured_period = static_cast<double>(rate_hz) / (*ch0.freq_hz_median);
    atk::test::check(std::fabs(measured_period - period_samples) <= (1.0 + 1e-9),
                     "measured period within 1 sample of truth");

    const double duty_tol = (100.0 / period_samples) + 1e-6;
    atk::test::check(std::fabs(*ch0.duty_pct_median - duty_pct) <= duty_tol,
                     "measured duty within 1 sample of truth");

    const double ns_tol = period_ns + 1e-6;
    atk::test::check(std::fabs(static_cast<double>(ch0.high_ns->min) - true_high_ns) <= ns_tol,
                     "high_ns.min within 1 sample");
    atk::test::check(std::fabs(static_cast<double>(ch0.high_ns->max) - true_high_ns) <= ns_tol,
                     "high_ns.max within 1 sample");
    atk::test::check(std::fabs(static_cast<double>(ch0.low_ns->min) - true_low_ns) <= ns_tol,
                     "low_ns.min within 1 sample");
    atk::test::check(std::fabs(static_cast<double>(ch0.low_ns->max) - true_low_ns) <= ns_tol,
                     "low_ns.max within 1 sample");
    atk::test::check(ch0.glitches == 0ULL, "clean square wave has 0 glitches");
}

struct SplitMix64 {
    std::uint64_t state{0x41544B444C3136ULL};

    [[nodiscard]] std::uint64_t next_u64() noexcept {
        state += 0x9E3779B97F4A7C15ULL;
        std::uint64_t mixed = state;
        mixed = (mixed ^ (mixed >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        mixed = (mixed ^ (mixed >> 27U)) * 0x94D049BB133111EBULL;
        return mixed ^ (mixed >> 31U);
    }

    [[nodiscard]] double next_unit() noexcept {
        return static_cast<double>(next_u64() >> 11U) * (1.0 / 9007199254740992.0);
    }
};

void test_stats_random_square_waves(const std::filesystem::path& dir) {
    constexpr std::array<std::uint64_t, 8U> k_rates = {
        1'000'000ULL,  2'000'000ULL,  5'000'000ULL,   10'000'000ULL,
        20'000'000ULL, 50'000'000ULL, 100'000'000ULL, 250'000'000ULL,
    };
    SplitMix64 rng{};

    const std::filesystem::path bin_path = dir / "sqwave.bin";
    for (std::size_t iter = 0U; iter < 24U; ++iter) {
        const std::uint64_t rate_hz = k_rates.at(iter % k_rates.size());
        const double period_samples = 25.0 + (rng.next_unit() * 195.0);
        const double freq_hz = static_cast<double>(rate_hz) / period_samples;
        const double duty_pct = 12.0 + (rng.next_unit() * 76.0);
        const double phase = rng.next_unit() * 0.99;
        verify_random_square_wave_case(bin_path, rate_hz, freq_hz, duty_pct, phase);
    }
}

void assert_null_edge_channels(const atk::analyze::StatsResult& st1) {
    atk::test::check(st1.channels.at(0).edges == 0ULL && st1.channels.at(0).idle_level == 0U &&
                         !st1.channels.at(0).freq_hz_median.has_value() &&
                         !st1.channels.at(0).duty_pct_median.has_value() &&
                         !st1.channels.at(0).high_ns.has_value() &&
                         !st1.channels.at(0).low_ns.has_value() &&
                         st1.channels.at(0).glitches == 0ULL,
                     "ch0 constant 0");
    atk::test::check(st1.channels.at(1).edges == 0ULL && st1.channels.at(1).idle_level == 1U &&
                         !st1.channels.at(1).freq_hz_median.has_value(),
                     "ch1 constant 1");
    atk::test::check(st1.channels.at(2).edges == 1ULL && st1.channels.at(2).idle_level == 0U &&
                         !st1.channels.at(2).high_ns.has_value() &&
                         !st1.channels.at(2).low_ns.has_value() &&
                         !st1.channels.at(2).freq_hz_median.has_value() &&
                         st1.channels.at(2).glitches == 0ULL,
                     "ch2 single edge excludes leading/trailing partial pulses");
    const auto& ch3 = st1.channels.at(3);
    if (!ch3.high_ns.has_value()) {
        atk::test::check(false, "ch3 must have complete high pulse");
        return;
    }
    atk::test::check(ch3.edges == 2ULL && ch3.high_ns->min == 250ULL &&
                         ch3.high_ns->max == 250ULL && !ch3.low_ns.has_value() &&
                         !ch3.freq_hz_median.has_value() && !ch3.duty_pct_median.has_value(),
                     "ch3 two edges: complete high pulse only, no full period");
}

void test_stats_null_edges_and_glitches(const std::filesystem::path& dir) {
    std::vector<std::uint16_t> samples(24U, 0U);
    const auto set_ch = [&](std::uint8_t ch_id, std::string_view bits) {
        for (std::size_t idx = 0U; idx < bits.size(); ++idx) {
            if (bits.at(idx) == '1') {
                samples.at(idx) = static_cast<std::uint16_t>(
                    samples.at(idx) | static_cast<std::uint16_t>(1U << ch_id));
            }
        }
    };
    set_ch(0U, "000000000000000000000000");
    set_ch(1U, "111111111111111111111111");
    set_ch(2U, "011111111111111111111111");
    set_ch(3U, "000111110000000000000000");
    set_ch(4U, "110001111000000000000000");
    set_ch(5U, "101100010000011111111110");

    const std::array<std::uint8_t, 6U> chs = {0U, 1U, 2U, 3U, 4U, 5U};
    const std::filesystem::path bin_path = dir / "edge_cases.bin";
    write_synthetic_capture(bin_path, 20'000'000ULL, 0ULL, chs, samples);

    auto input = atk::storage::open_capture_input(bin_path.string(), true);
    atk::test::check(input.has_value(), "open edge_cases");

    const auto st1 = atk::analyze::compute_stats(*input, {}, 1ULL);
    atk::test::check(st1.has_value() && st1->channels.size() == 6U, "stats glitch=1");
    assert_null_edge_channels(*st1);

    const auto& ch4 = st1->channels.at(4);
    if (!ch4.high_ns.has_value() || !ch4.low_ns.has_value() || !ch4.freq_hz_median.has_value() ||
        !ch4.duty_pct_median.has_value()) {
        atk::test::check(false, "ch4 must have full period and both pulses");
        return;
    }
    atk::test::check(ch4.edges == 3ULL && ch4.idle_level == 1U && ch4.high_ns->min == 200ULL &&
                         ch4.low_ns->min == 150ULL &&
                         std::fabs(*ch4.freq_hz_median - (20'000'000.0 / 7.0)) < 1e-6 &&
                         std::fabs(*ch4.duty_pct_median - (400.0 / 7.0)) < 1e-6,
                     "ch4 exact freq, duty, high_ns, low_ns");
    atk::test::check(st1->channels.at(5).glitches == 2ULL,
                     "ch5 glitch_max=1 counts only 2 interior width-1 pulses");

    const auto st2 = atk::analyze::compute_stats(*input, {}, 2ULL);
    atk::test::check(st2.has_value() && st2->channels.at(5).glitches == 3ULL,
                     "ch5 glitch_max=2 counts width 1 and 2");
    const auto st3 = atk::analyze::compute_stats(*input, {}, 3ULL);
    atk::test::check(st3.has_value() && st3->channels.at(5).glitches == 4ULL,
                     "ch5 glitch_max=3 counts width 1, 2, and 3");
    const auto st0 = atk::analyze::compute_stats(*input, {}, 0ULL);
    atk::test::check(st0.has_value() && st0->channels.at(5).glitches == 0ULL,
                     "ch5 glitch_max=0 counts 0");
}

[[nodiscard]] std::filesystem::path write_inspect_fixture(const std::filesystem::path& dir) {
    std::vector<std::uint16_t> samples(20U, 0U);
    const auto pack = [](bool c0, bool c2, bool c5, bool c15) -> std::uint16_t {
        return static_cast<std::uint16_t>((c0 ? (1U << 0U) : 0U) | (c2 ? (1U << 2U) : 0U) |
                                          (c5 ? (1U << 5U) : 0U) | (c15 ? (1U << 15U) : 0U));
    };
    samples.at(0) = pack(false, true, false, false);
    for (std::size_t idx = 1U; idx < 8U; ++idx) {
        samples.at(idx) = pack(true, true, false, false);
    }
    for (std::size_t idx = 8U; idx < 10U; ++idx) {
        samples.at(idx) = pack(false, false, false, true);
    }
    for (std::size_t idx = 10U; idx < 12U; ++idx) {
        samples.at(idx) = pack(true, false, true, true);
    }
    for (std::size_t idx = 12U; idx < 19U; ++idx) {
        samples.at(idx) = pack(true, true, true, true);
    }
    samples.at(19) = pack(true, true, true, false);

    const std::array<std::uint8_t, 4U> chs = {0U, 2U, 5U, 15U};
    const std::filesystem::path bin_path = dir / "inspect_case.bin";
    write_synthetic_capture(bin_path, 20'000'000ULL, 10ULL, chs, samples);
    return bin_path;
}

void test_inspect_ordering_and_levels(atk::storage::CaptureInput& input) {
    const auto full = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = -1'000'000, .to_ns = 1'000'000, .limit = 200ULL});
    atk::test::check(full.has_value() && !full->window_empty, "full clipped inspect ok");
    atk::test::check(full->clipped_from_sample == 0ULL && full->clipped_to_sample == 19ULL,
                     "window clipped to [0, 19]");
    atk::test::check(full->total_edges_in_window == 8ULL && full->edges.size() == 8ULL &&
                         !full->truncated,
                     "8 total edges, not truncated");

    const std::array<atk::analyze::EdgeEvent, 8U> expected_edges = {
        {
            {.t_ns = -450, .ch = 0U, .dir = atk::analyze::EdgeDirection::rising},
            {.t_ns = -100, .ch = 0U, .dir = atk::analyze::EdgeDirection::falling},
            {.t_ns = -100, .ch = 2U, .dir = atk::analyze::EdgeDirection::falling},
            {.t_ns = -100, .ch = 15U, .dir = atk::analyze::EdgeDirection::rising},
            {.t_ns = 0, .ch = 0U, .dir = atk::analyze::EdgeDirection::rising},
            {.t_ns = 0, .ch = 5U, .dir = atk::analyze::EdgeDirection::rising},
            {.t_ns = 100, .ch = 2U, .dir = atk::analyze::EdgeDirection::rising},
            {.t_ns = 450, .ch = 15U, .dir = atk::analyze::EdgeDirection::falling},
        },
    };
    for (std::size_t idx = 0U; idx < expected_edges.size(); ++idx) {
        const auto& got = full->edges.at(idx);
        const auto& exp = expected_edges.at(idx);
        atk::test::check(got.t_ns == exp.t_ns && got.ch == exp.ch && got.dir == exp.dir,
                         "(t_ns, ch, dir) exact match");
    }

    atk::test::check(full->levels_at_from.size() == 4U && full->levels_at_from.at(0).level == 0U &&
                         full->levels_at_from.at(1).level == 1U &&
                         full->levels_at_from.at(2).level == 0U &&
                         full->levels_at_from.at(3).level == 0U,
                     "levels_at_from matches s=0");
    atk::test::check(full->levels_at_t0.size() == 4U && full->levels_at_t0.at(0).level == 1U &&
                         full->levels_at_t0.at(1).level == 0U &&
                         full->levels_at_t0.at(2).level == 1U &&
                         full->levels_at_t0.at(3).level == 1U,
                     "levels_at_t0 matches s=10");
}

void test_inspect_windows_and_limits(atk::storage::CaptureInput& input) {
    // 窗口起点处边沿归属（闭区间：恰好在 clipped_from_sample==10 处的边沿必须包含）
    const auto at_start = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = 0, .to_ns = 0, .limit = 200ULL});
    atk::test::check(at_start.has_value() && !at_start->window_empty &&
                         at_start->clipped_from_sample == 10ULL &&
                         at_start->clipped_to_sample == 10ULL &&
                         at_start->total_edges_in_window == 2ULL && at_start->edges.size() == 2ULL,
                     "edge exactly at clipped_from_sample (>0) is inside window");
    atk::test::check(at_start->edges.at(0).t_ns == 0 && at_start->edges.at(0).ch == 0U &&
                         at_start->edges.at(1).t_ns == 0 && at_start->edges.at(1).ch == 5U,
                     "t=0 window captures both ch0 and ch5 edges");

    // 负时间 ceil/floor 换算：from=-120ns -> ceil=-2 (s=8), to=-30ns -> floor=-1 (s=9)
    const auto neg_win = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = -120, .to_ns = -30, .limit = 200ULL});
    atk::test::check(neg_win.has_value() && neg_win->clipped_from_sample == 8ULL &&
                         neg_win->clipped_to_sample == 9ULL &&
                         neg_win->total_edges_in_window == 3ULL,
                     "negative time ceil/floor mapping includes s=8 edges");
    atk::test::check(neg_win->levels_at_from.at(0).level == 0U &&
                         neg_win->levels_at_from.at(3).level == 1U,
                     "levels_at_from matches s=8");

    // --limit 截断与精确匹配边界
    const auto lim3 = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = -1'000'000, .to_ns = 1'000'000, .limit = 3ULL});
    atk::test::check(lim3.has_value() && lim3->edges.size() == 3U &&
                         lim3->total_edges_in_window == 8ULL && lim3->truncated,
                     "limit=3 truncates 8 edges with truncated=true");
    const auto lim8 = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = -1'000'000, .to_ns = 1'000'000, .limit = 8ULL});
    atk::test::check(lim8.has_value() && lim8->edges.size() == 8ULL &&
                         lim8->total_edges_in_window == 8ULL && !lim8->truncated,
                     "limit==total sets truncated=false");

    // 空窗口：子采样区间 [10ns, 20ns]（ceil=1 > floor=0）与完全越界窗口
    const auto empty_sub = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = 10, .to_ns = 20, .limit = 200ULL});
    atk::test::check(empty_sub.has_value() && empty_sub->window_empty &&
                         empty_sub->edges.empty() && empty_sub->total_edges_in_window == 0ULL &&
                         !empty_sub->truncated,
                     "sub-sample empty window returns 0 edges");
    const auto empty_past = atk::analyze::inspect_window(
        input, {.channels = {}, .from_ns = 10'000, .to_ns = 20'000, .limit = 200ULL});
    atk::test::check(empty_past.has_value() && empty_past->window_empty &&
                         empty_past->edges.empty(),
                     "window past capture end is empty");
}

void test_analyze_cli_errors(const std::filesystem::path& bin_path) {
    const std::string bin_str = bin_path.string();
    const auto bad_ch_stats =
        run_cli_args({"atk-cli", "stats", "--in", bin_str, "--channels", "0,1", "--json"});
    atk::test::check(bad_ch_stats.code == atk::cli::ExitCode::invalid_args &&
                         bad_ch_stats.out.contains("\"INVALID_ARGS\""),
                     "stats non-enabled channel returns 2");

    const auto bad_ch_insp = run_cli_args({
        "atk-cli",
        "inspect",
        "--in",
        bin_str,
        "--channels",
        "3",
        "--from",
        "-100ns",
        "--to",
        "100ns",
        "--json",
    });
    atk::test::check(bad_ch_insp.code == atk::cli::ExitCode::invalid_args &&
                         bad_ch_insp.out.contains("\"INVALID_ARGS\""),
                     "inspect non-enabled channel returns 2");

    const auto rev_win = run_cli_args(
        {"atk-cli", "inspect", "--in", bin_str, "--from", "100ns", "--to", "-100ns", "--json"});
    atk::test::check(rev_win.code == atk::cli::ExitCode::invalid_args, "inspect --from > --to -> 2");

    const auto lim_zero = run_cli_args({
        "atk-cli",
        "inspect",
        "--in",
        bin_str,
        "--from",
        "-100ns",
        "--to",
        "100ns",
        "--limit",
        "0",
        "--json",
    });
    atk::test::check(lim_zero.code == atk::cli::ExitCode::invalid_args, "inspect --limit 0 -> 2");

    const auto lim_big = run_cli_args({
        "atk-cli",
        "inspect",
        "--in",
        bin_str,
        "--from",
        "-100ns",
        "--to",
        "100ns",
        "--limit",
        "10001",
        "--json",
    });
    atk::test::check(lim_big.code == atk::cli::ExitCode::invalid_args,
                     "inspect --limit 10001 -> 2");
}

void test_inspect_suite(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = write_inspect_fixture(dir);
    auto input = atk::storage::open_capture_input(bin_path.string(), true);
    atk::test::check(input.has_value(), "open inspect_case");
    test_inspect_ordering_and_levels(*input);
    test_inspect_windows_and_limits(*input);
    test_analyze_cli_errors(bin_path);
}

} // namespace

int main() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_analyze";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    test_stats_random_square_waves(tmp_dir);
    test_stats_null_edges_and_glitches(tmp_dir);
    test_inspect_suite(tmp_dir);

    std::filesystem::remove_all(tmp_dir);
    static_cast<void>(std::puts("test_analyze: ok"));
    return 0;
}
