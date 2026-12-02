// ============================================================================
// L5 analyze period_ns 离线正确性测试（周期最短/最长统计）
//
// 覆盖：
// - 运行时随机种子生成 >= 24 组带周期抖动的多通道方波（周期序列、占空比、
//   采样率、首边沿方向各不相同），经真实 capture_writer 写为合法 .bin + .meta.json，
//   断言 compute_stats 与 CLI `stats --json` 输出的 period_ns.min / max 与生成期
//   已知完整周期的最短/最长值精确相等；
// - 固定边界用例：首尾半周期排除（刻意构造比完整周期更短与更长的首尾残段）、
//   仅 1 个同向边沿（1 边沿与 2 边沿）输出 null、无边沿（常 0/常 1）输出 null、
//   首边沿为下降沿（且上升沿周期区间与下降沿周期区间故意不同）、多通道互不影响。
//
// 可通过环境变量 ATK_TEST_PERIOD_SEED=<u64> 复现特定随机种子。
// ============================================================================

#include "analyze/analyze.hpp"
#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"
#include "storage/capture_writer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t k_ns_per_second = 1'000'000'000ULL;

// SPEC 表 4.6 全部普通版可用采样率（10^9 / rate_hz 均为精确整数纳秒）
constexpr std::array<std::uint64_t, 12U> k_spec_sample_rates_hz = {
    1'000'000ULL,   2'000'000ULL,   4'000'000ULL,   5'000'000ULL,   10'000'000ULL,  20'000'000ULL,
    25'000'000ULL,  40'000'000ULL,  50'000'000ULL,  100'000'000ULL, 200'000'000ULL, 250'000'000ULL,
};

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

void check_seeded(bool condition, const char* message, std::uint64_t seed) noexcept {
    if (condition) {
        return;
    }
    const std::string line =
        "test_analyze_period FAILED (seed=" + std::to_string(seed) +
        ", reproduce with ATK_TEST_PERIOD_SEED=" + std::to_string(seed) + ")\n";
    static_cast<void>(std::fputs(line.c_str(), stderr));
    atk::test::check(false, message);
}

[[nodiscard]] std::optional<std::uint64_t> parse_decimal_u64(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t acc = 0ULL;
    constexpr std::uint64_t k_max = std::numeric_limits<std::uint64_t>::max();
    for (const char digit_ch : text) {
        if (digit_ch < '0' || digit_ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(digit_ch - '0');
        if (acc > (k_max - digit) / 10ULL) {
            return std::nullopt;
        }
        acc = (acc * 10ULL) + digit;
    }
    return acc;
}

[[nodiscard]] std::uint64_t resolve_test_seed() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    const char* env_seed = std::getenv("ATK_TEST_PERIOD_SEED");
    if (env_seed != nullptr) {
        if (const auto parsed = parse_decimal_u64(std::string_view{env_seed}); parsed.has_value()) {
            return *parsed;
        }
    }
    std::random_device device;
    const auto now_val = static_cast<std::uint64_t>(std::time(nullptr));
    return (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device()) ^
           now_val;
}

[[nodiscard]] std::uint64_t uniform_range(std::mt19937_64& rng, std::uint64_t low_inc,
                                          std::uint64_t high_inc) {
    const std::uint64_t span = (high_inc - low_inc) + 1ULL;
    return low_inc + (rng() % span);
}

void write_synthetic_capture(const std::filesystem::path& bin_path, std::uint64_t sample_rate_hz,
                             std::span<const std::uint8_t> enabled_chs,
                             std::span<const std::uint16_t> samples, std::uint64_t seed) {
    const std::size_t bit_bytes = (samples.size() + 7U) / 8U;
    std::array<std::vector<std::uint8_t>, atk::proto::k_channel_count> ch_bufs{};
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};

    for (const std::uint8_t ch_id : enabled_chs) {
        ch_bufs.at(ch_id).assign(bit_bytes, 0U);
        std::size_t idx = 0U;
        for (const std::uint16_t word : samples) {
            if ((static_cast<unsigned>(word) & (1U << ch_id)) != 0U) {
                const auto mask = static_cast<std::uint8_t>(1U << (idx & 7U));
                ch_bufs.at(ch_id).at(idx >> 3U) =
                    static_cast<std::uint8_t>(ch_bufs.at(ch_id).at(idx >> 3U) | mask);
            }
            ++idx;
        }
        streams.at(ch_id) = {.bytes = ch_bufs.at(ch_id), .bit_offset = 0U, .enabled = true};
    }

    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = sample_rate_hz,
        .captured_samples = static_cast<std::uint64_t>(samples.size()),
        .trigger_sample_index = 0ULL,
        .triggered = false,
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
        .timestamp_utc = "2026-12-03T00:00:00Z",
        .atk_cli_version = "0.1.0",
    };

    std::vector<std::uint16_t> chunk(1024U);
    const auto wr_res = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk);
    check_seeded(wr_res.has_value(), "write_capture_files succeeded", seed);
}

[[nodiscard]] std::string read_tmp_file(std::FILE* file, std::uint64_t seed) {
    check_seeded(std::fflush(file) == 0, "fflush", seed);
    check_seeded(std::fseek(file, 0L, SEEK_END) == 0, "fseek end", seed);
    const long file_len = std::ftell(file);
    check_seeded(file_len >= 0L, "ftell", seed);
    check_seeded(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set", seed);
    std::string text(static_cast<std::size_t>(file_len), '\0');
    if (!text.empty()) {
        check_seeded(std::fread(text.data(), 1U, text.size(), file) == text.size(), "fread", seed);
    }
    return text;
}

[[nodiscard]] std::string run_stats_json_cli(const std::filesystem::path& bin_path,
                                             std::uint64_t seed) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile out_file{std::tmpfile()};
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile err_file{std::tmpfile()};
    check_seeded(out_file != nullptr && err_file != nullptr, "tmpfiles allocated", seed);

    const std::string bin_str = bin_path.string();
    const std::array<std::string_view, 5U> args = {
        "atk-cli", "stats", "--in", bin_str, "--json",
    };
    const atk::cli::CliContext ctx{
        .factory = nullptr,
        .out = out_file.get(),
        .err = err_file.get(),
        .version = "0.1.0-test",
        .install_signal_handlers = false,
    };
    const auto rc = atk::cli::run_cli(args, ctx);
    check_seeded(rc == atk::cli::ExitCode::ok, "cli stats --json exit ok", seed);
    return read_tmp_file(out_file.get(), seed);
}

[[nodiscard]] std::string extract_channel_json_object(std::string_view full_json,
                                                      std::uint8_t ch_id, std::uint64_t seed) {
    const std::size_t ch_map_pos = full_json.find("\"channels\":{");
    check_seeded(ch_map_pos != std::string_view::npos, "json contains channels map", seed);

    const std::string key_token = "\"" + std::to_string(ch_id) + "\":{";
    const std::size_t entry_pos = full_json.find(key_token, ch_map_pos);
    check_seeded(entry_pos != std::string_view::npos, "json contains channel entry", seed);

    const std::size_t obj_start = entry_pos + key_token.size() - 1U;
    std::size_t depth = 0U;
    for (std::size_t idx = obj_start; idx < full_json.size(); ++idx) {
        const char ch_val = full_json.at(idx);
        if (ch_val == '{') {
            ++depth;
        } else if (ch_val == '}') {
            --depth;
            if (depth == 0U) {
                return std::string{full_json.substr(obj_start, (idx - obj_start) + 1U)};
            }
        }
    }
    check_seeded(false, "unterminated channel json object", seed);
    return {};
}

void assert_channel_period_json(std::string_view full_json, std::uint8_t ch_id,
                                const std::optional<atk::analyze::PulseRangeNs>& expected,
                                std::uint64_t seed) {
    const std::string ch_obj = extract_channel_json_object(full_json, ch_id, seed);
    if (!expected.has_value()) {
        check_seeded(ch_obj.contains("\"period_ns\":null"), "json period_ns is null", seed);
        return;
    }
    const std::string want = std::string{R"("period_ns":{"min":)"} +
                             std::to_string(expected->min) + R"(,"max":)" +
                             std::to_string(expected->max) + "}";
    check_seeded(ch_obj.contains(want), "json period_ns exact match", seed);
}

struct GeneratedChannelWave {
    std::uint8_t channel{0U};
    std::vector<std::uint8_t> levels;
    std::optional<atk::analyze::PulseRangeNs> expected_period_ns;
};

struct CyclePair {
    std::uint64_t first_half{1ULL};
    std::uint64_t second_half{1ULL};
};

struct WaveSpec {
    std::uint8_t channel{0U};
    std::uint8_t init_level{0U};
    std::uint64_t lead_samples{1ULL};
    std::uint64_t tail_opp_samples{0ULL};
    std::uint64_t tail_init_samples{0ULL};
};

void append_run(std::vector<std::uint8_t>& levels, std::uint8_t level, std::uint64_t count) {
    const auto old_size = levels.size();
    levels.resize(old_size + static_cast<std::size_t>(count), level);
}

[[nodiscard]] GeneratedChannelWave build_channel_from_cycles(const WaveSpec& spec,
                                                             std::span<const CyclePair> cycles,
                                                             std::uint64_t sample_period_ns) {
    const auto opp_level = static_cast<std::uint8_t>(1U - spec.init_level);
    GeneratedChannelWave wave{};
    wave.channel = spec.channel;

    append_run(wave.levels, spec.init_level, spec.lead_samples);

    std::uint64_t min_period = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_period = 0ULL;
    for (const CyclePair& cyc : cycles) {
        append_run(wave.levels, opp_level, cyc.first_half);
        append_run(wave.levels, spec.init_level, cyc.second_half);
        const std::uint64_t period_samples = cyc.first_half + cyc.second_half;
        min_period = std::min(min_period, period_samples);
        max_period = std::max(max_period, period_samples);
    }

    // tail_opp_samples >= 1 产生收尾同向边沿，闭合最后一个完整周期。
    if (spec.tail_opp_samples > 0ULL) {
        append_run(wave.levels, opp_level, spec.tail_opp_samples);
    }
    if (spec.tail_init_samples > 0ULL) {
        append_run(wave.levels, spec.init_level, spec.tail_init_samples);
    }

    if (!cycles.empty() && spec.tail_opp_samples > 0ULL) {
        wave.expected_period_ns = atk::analyze::PulseRangeNs{
            .min = min_period * sample_period_ns,
            .max = max_period * sample_period_ns,
        };
    }
    return wave;
}

[[nodiscard]] std::vector<std::uint16_t>
pack_channel_waves(std::span<const GeneratedChannelWave> waves) {
    std::size_t max_len = 0U;
    for (const GeneratedChannelWave& wave : waves) {
        max_len = std::max(max_len, wave.levels.size());
    }
    std::vector<std::uint16_t> samples(max_len, 0U);
    for (const GeneratedChannelWave& wave : waves) {
        const auto bit = static_cast<std::uint16_t>(1U << wave.channel);
        const std::uint8_t hold_level = wave.levels.empty() ? 0U : wave.levels.back();
        for (std::size_t idx = 0U; idx < max_len; ++idx) {
            const std::uint8_t lvl = (idx < wave.levels.size()) ? wave.levels.at(idx) : hold_level;
            if (lvl != 0U) {
                samples.at(idx) = static_cast<std::uint16_t>(samples.at(idx) | bit);
            }
        }
    }
    return samples;
}

void verify_waves_capture(const std::filesystem::path& bin_path, std::uint64_t sample_rate_hz,
                          std::span<const GeneratedChannelWave> waves, bool verify_json,
                          std::uint64_t seed) {
    std::vector<std::uint8_t> enabled_chs;
    enabled_chs.reserve(waves.size());
    for (const GeneratedChannelWave& wave : waves) {
        enabled_chs.push_back(wave.channel);
    }
    const std::vector<std::uint16_t> samples = pack_channel_waves(waves);
    write_synthetic_capture(bin_path, sample_rate_hz, enabled_chs, samples, seed);

    auto input = atk::storage::open_capture_input(bin_path.string(), true);
    check_seeded(input.has_value(), "open_capture_input with SHA-256 verify", seed);
    const auto stats = atk::analyze::compute_stats(*input, {}, 1ULL);
    check_seeded(stats.has_value() && stats->channels.size() == waves.size(), "compute_stats ok",
                 seed);

    std::size_t idx = 0U;
    for (const GeneratedChannelWave& exp : waves) {
        const auto& got = stats->channels.at(idx);
        check_seeded(got.channel == exp.channel, "channel id matches", seed);
        check_seeded(got.period_ns.has_value() == exp.expected_period_ns.has_value(),
                     "period_ns nullness matches", seed);
        if (exp.expected_period_ns.has_value() && got.period_ns.has_value()) {
            check_seeded(got.period_ns->min == exp.expected_period_ns->min &&
                             got.period_ns->max == exp.expected_period_ns->max,
                         "period_ns min/max exact match", seed);
        }
        ++idx;
    }

    if (verify_json) {
        const std::string json_out = run_stats_json_cli(bin_path, seed);
        for (const GeneratedChannelWave& exp : waves) {
            assert_channel_period_json(json_out, exp.channel, exp.expected_period_ns, seed);
        }
    }
}

void append_null_edge_cases(std::vector<GeneratedChannelWave>& waves, std::uint64_t period_ns) {
    // 1. 常 0 与常 1（无边沿 -> period_ns == null）
    waves.push_back(build_channel_from_cycles(
        {.channel = 0U, .init_level = 0U, .lead_samples = 80ULL}, {}, period_ns));
    waves.push_back(build_channel_from_cycles(
        {.channel = 1U, .init_level = 1U, .lead_samples = 80ULL}, {}, period_ns));

    // 2. 只有 1 个同向边沿：单边沿（ch2）、上升+下降共 2 边沿（ch3）、下降+上升共 2 边沿（ch4）
    waves.push_back(build_channel_from_cycles(
        {.channel = 2U, .init_level = 0U, .lead_samples = 10ULL, .tail_opp_samples = 30ULL}, {},
        period_ns));
    waves.push_back(build_channel_from_cycles(
        {
            .channel = 3U,
            .init_level = 0U,
            .lead_samples = 10ULL,
            .tail_opp_samples = 12ULL,
            .tail_init_samples = 25ULL,
        },
        {}, period_ns));
    waves.push_back(build_channel_from_cycles(
        {
            .channel = 4U,
            .init_level = 1U,
            .lead_samples = 15ULL,
            .tail_opp_samples = 8ULL,
            .tail_init_samples = 20ULL,
        },
        {}, period_ns));
}

void append_periodic_edge_cases(std::vector<GeneratedChannelWave>& waves, std::uint64_t period_ns) {
    // 3. 首尾半周期排除：ch5 完整周期 12,18,15，前导 1 采样（<12），尾部 2+40（2<12 且 42>18）
    const std::array<CyclePair, 3U> ch5_cycles = {
        {
            {.first_half = 4ULL, .second_half = 8ULL},
            {.first_half = 11ULL, .second_half = 7ULL},
            {.first_half = 6ULL, .second_half = 9ULL},
        },
    };
    waves.push_back(build_channel_from_cycles(
        {
            .channel = 5U,
            .init_level = 0U,
            .lead_samples = 1ULL,
            .tail_opp_samples = 2ULL,
            .tail_init_samples = 40ULL,
        },
        ch5_cycles, period_ns));

    //    ch6 前导 55 采样（>14），完整周期 10,14，收尾仅 1 采样（<10）
    const std::array<CyclePair, 2U> ch6_cycles = {
        {{.first_half = 3ULL, .second_half = 7ULL}, {.first_half = 9ULL, .second_half = 5ULL}},
    };
    waves.push_back(build_channel_from_cycles(
        {.channel = 6U, .init_level = 0U, .lead_samples = 55ULL, .tail_opp_samples = 1ULL},
        ch6_cycles, period_ns));

    // 4. 首边沿为下降沿（ch8）：下降-下降周期全为 10，而上升-上升周期为 15（反证方向口径）
    const std::array<CyclePair, 2U> ch8_fall_cycles = {
        {{.first_half = 3ULL, .second_half = 7ULL}, {.first_half = 8ULL, .second_half = 2ULL}},
    };
    waves.push_back(build_channel_from_cycles(
        {
            .channel = 8U,
            .init_level = 1U,
            .lead_samples = 5ULL,
            .tail_opp_samples = 1ULL,
            .tail_init_samples = 35ULL,
        },
        ch8_fall_cycles, period_ns));

    // 5. 首边沿为下降沿带抖动（ch12）：完整周期 9,21,13
    const std::array<CyclePair, 3U> ch12_fall_cycles = {
        {
            {.first_half = 2ULL, .second_half = 7ULL},
            {.first_half = 15ULL, .second_half = 6ULL},
            {.first_half = 4ULL, .second_half = 9ULL},
        },
    };
    waves.push_back(build_channel_from_cycles(
        {
            .channel = 12U,
            .init_level = 1U,
            .lead_samples = 3ULL,
            .tail_opp_samples = 25ULL,
            .tail_init_samples = 1ULL,
        },
        ch12_fall_cycles, period_ns));

    // 6. 单一完整周期（ch15）：min == max == 6 * 50 ns
    const std::array<CyclePair, 1U> ch15_single = {{{.first_half = 2ULL, .second_half = 4ULL}}};
    waves.push_back(build_channel_from_cycles(
        {.channel = 15U, .init_level = 0U, .lead_samples = 19ULL, .tail_opp_samples = 3ULL},
        ch15_single, period_ns));
}

void test_fixed_edge_cases(const std::filesystem::path& dir, std::uint64_t seed) {
    // 20 MHz -> sample_period_ns = 50 ns；10 通道同框验证多通道互不影响。
    constexpr std::uint64_t k_rate_hz = 20'000'000ULL;
    constexpr std::uint64_t k_period_ns = k_ns_per_second / k_rate_hz;

    std::vector<GeneratedChannelWave> waves;
    waves.reserve(10U);
    append_null_edge_cases(waves, k_period_ns);
    append_periodic_edge_cases(waves, k_period_ns);
    verify_waves_capture(dir / "fixed_edges.bin", k_rate_hz, waves, true, seed);
}

[[nodiscard]] std::vector<std::uint8_t> pick_random_channels(std::mt19937_64& rng,
                                                             std::size_t count) {
    std::array<std::uint8_t, atk::proto::k_channel_count> pool{};
    for (std::size_t idx = 0U; idx < pool.size(); ++idx) {
        pool.at(idx) = static_cast<std::uint8_t>(idx);
    }
    for (std::size_t idx = 0U; idx < count; ++idx) {
        const std::size_t swap_idx =
            idx + static_cast<std::size_t>(rng() % (pool.size() - idx));
        std::swap(pool.at(idx), pool.at(swap_idx));
    }
    std::vector<std::uint8_t> selected;
    selected.reserve(count);
    for (std::size_t idx = 0U; idx < count; ++idx) {
        selected.push_back(pool.at(idx));
    }
    std::ranges::sort(selected);
    return selected;
}

[[nodiscard]] GeneratedChannelWave generate_random_channel_wave(std::mt19937_64& rng,
                                                                std::uint8_t ch_id,
                                                                std::uint64_t sample_period_ns,
                                                                bool force_null) {
    const auto init_level = static_cast<std::uint8_t>(rng() & 1ULL);
    const std::uint64_t lead_samples = uniform_range(rng, 1ULL, 90ULL);

    if (force_null) {
        const std::uint64_t null_kind = rng() % 3ULL;
        const std::uint64_t tail_opp = (null_kind == 0ULL) ? 0ULL : uniform_range(rng, 1ULL, 40ULL);
        const std::uint64_t tail_init =
            (null_kind == 2ULL) ? uniform_range(rng, 1ULL, 40ULL) : 0ULL;
        return build_channel_from_cycles(
            {
                .channel = ch_id,
                .init_level = init_level,
                .lead_samples = lead_samples,
                .tail_opp_samples = tail_opp,
                .tail_init_samples = tail_init,
            },
            {}, sample_period_ns);
    }

    const std::uint64_t cycle_count = uniform_range(rng, 1ULL, 24ULL);
    const std::uint64_t base_period = uniform_range(rng, 6ULL, 110ULL);
    const std::uint64_t jitter_max = uniform_range(rng, 0ULL, std::min<std::uint64_t>(base_period - 2ULL, 35ULL));
    const std::uint64_t duty_pct = uniform_range(rng, 10ULL, 90ULL);

    std::vector<CyclePair> cycles;
    cycles.reserve(static_cast<std::size_t>(cycle_count));
    for (std::uint64_t cyc_idx = 0ULL; cyc_idx < cycle_count; ++cyc_idx) {
        const std::uint64_t period_lo = std::max<std::uint64_t>(2ULL, base_period - jitter_max);
        const std::uint64_t period_hi = base_period + jitter_max;
        const std::uint64_t period_samples = uniform_range(rng, period_lo, period_hi);
        const std::uint64_t raw_first = (period_samples * duty_pct) / 100ULL;
        const std::uint64_t first_half =
            std::clamp<std::uint64_t>(raw_first, 1ULL, period_samples - 1ULL);
        const std::uint64_t second_half = period_samples - first_half;
        cycles.push_back(CyclePair{.first_half = first_half, .second_half = second_half});
    }

    const std::uint64_t tail_opp = uniform_range(rng, 1ULL, 120ULL);
    const std::uint64_t tail_init =
        ((rng() & 1ULL) == 0ULL) ? 0ULL : uniform_range(rng, 1ULL, 140ULL);
    return build_channel_from_cycles(
        {
            .channel = ch_id,
            .init_level = init_level,
            .lead_samples = lead_samples,
            .tail_opp_samples = tail_opp,
            .tail_init_samples = tail_init,
        },
        cycles, sample_period_ns);
}

void test_random_jittered_waveforms(const std::filesystem::path& dir, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    constexpr std::size_t k_case_count = 32U;
    const std::filesystem::path bin_path = dir / "rand_period.bin";

    for (std::size_t case_idx = 0U; case_idx < k_case_count; ++case_idx) {
        const std::uint64_t rate_hz =
            k_spec_sample_rates_hz.at((case_idx + static_cast<std::size_t>(rng())) %
                                      k_spec_sample_rates_hz.size());
        const std::uint64_t sample_period_ns = k_ns_per_second / rate_hz;
        const auto ch_count = static_cast<std::size_t>(uniform_range(rng, 1ULL, 4ULL));
        const std::vector<std::uint8_t> channels = pick_random_channels(rng, ch_count);

        std::vector<GeneratedChannelWave> waves;
        waves.reserve(ch_count);
        for (std::size_t pos = 0U; pos < channels.size(); ++pos) {
            // 多通道用例中偶尔混入无完整周期通道，验证各通道独立输出 null 与非 null。
            const bool force_null = (ch_count > 1U && pos == 0U && (case_idx % 4U == 0U));
            waves.push_back(generate_random_channel_wave(rng, channels.at(pos), sample_period_ns,
                                                         force_null));
        }
        const bool verify_json = (case_idx < 8U);
        verify_waves_capture(bin_path, rate_hz, waves, verify_json, seed);
    }
}

} // namespace

int main() {
    const std::uint64_t seed = resolve_test_seed();
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_analyze_period";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    test_fixed_edge_cases(tmp_dir, seed);
    test_random_jittered_waveforms(tmp_dir, seed);

    std::filesystem::remove_all(tmp_dir);
    static_cast<void>(std::puts("test_analyze_period: ok"));
    return 0;
}
