// ============================================================================
// hil_stream_edge_check — Gate 3 Stream 无丢包判定工具（真机 HIL 专用，不进 ctest）
//
// 用法：
//   hil_stream_edge_check <capture.bin> <samples> <rate_hz>
//       <ch>:<period_samples>:<high_samples> [...]
//
// 流式读取 u16 LE 位掩码 .bin（REQ-STOR-01），对每个指定通道统计整段记录中
// 全部同向沿间隔（rising→rising 与 falling→falling）的最小/最大值，并与配置
// 周期比较（±1 采样容差）；同时给出由上升沿间隔与高电平累计宽度推出的频率
// 与占空比（误差以 1 个采样分辨率为限）。全部判据通过退出 0，否则退出 1。
//
// 只读本地文件，不访问 USB 设备，也不发送任何协议指令（REQ-PROTO-07）。
// ============================================================================

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t k_chunk_samples = 1U << 18U; // 每次读入的采样数
constexpr std::size_t k_max_channel = 16U;
constexpr std::int64_t k_period_tolerance = 1; // 同向沿间隔与配置周期的允许偏差（采样）

struct ChannelStat {
    std::uint8_t channel{0U};
    std::int64_t period{0};
    std::int64_t high{0};

    bool have_prev{false};
    bool prev_level{false};

    std::int64_t last_rise{0};
    std::int64_t last_fall{0};
    bool have_rise{false};
    bool have_fall{false};

    std::int64_t rise_rise_min{0};
    std::int64_t rise_rise_max{0};
    std::int64_t fall_fall_min{0};
    std::int64_t fall_fall_max{0};
    std::uint64_t rise_rise_count{0U};
    std::uint64_t fall_fall_count{0U};

    std::uint64_t rising_edges{0U};
    std::uint64_t falling_edges{0U};
    std::uint64_t high_samples{0U}; // rise→fall 高电平累计宽度
    std::uint64_t interval_sum{0U}; // rise→rise 间隔累计
};

// --- 输出助手（不使用标准流库，使用 std::fwrite / std::fputs）---
void put_line(const std::string& line) noexcept {
    static_cast<void>(std::fwrite(line.data(), 1U, line.size(), stdout));
    static_cast<void>(std::fputc('\n', stdout));
}

template <typename Integer> void append_number(std::string& dst, Integer value) noexcept {
    std::array<char, 32U> text{};
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result = std::to_chars(text.data(), text.data() + text.size(), value);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (result.ec == std::errc{}) {
        dst.append(text.data(), static_cast<std::size_t>(result.ptr - text.data()));
    }
}

void append_double(std::string& dst, double value) noexcept {
    std::array<char, 64U> text{};
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result =
        std::to_chars(text.data(), text.data() + text.size(), value, std::chars_format::fixed, 4);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (result.ec == std::errc{}) {
        dst.append(text.data(), static_cast<std::size_t>(result.ptr - text.data()));
    }
}

// --- 边沿统计 ---
void note_rise(ChannelStat& stat, std::int64_t sample) noexcept {
    if (stat.have_rise) {
        const std::int64_t interval = sample - stat.last_rise;
        if (stat.rise_rise_count == 0U || interval < stat.rise_rise_min) {
            stat.rise_rise_min = interval;
        }
        if (stat.rise_rise_count == 0U || interval > stat.rise_rise_max) {
            stat.rise_rise_max = interval;
        }
        stat.interval_sum += static_cast<std::uint64_t>(interval);
        stat.rise_rise_count += 1U;
    }
    stat.last_rise = sample;
    stat.have_rise = true;
    stat.rising_edges += 1U;
}

void note_fall(ChannelStat& stat, std::int64_t sample) noexcept {
    if (stat.have_rise) {
        stat.high_samples += static_cast<std::uint64_t>(sample - stat.last_rise);
    }
    if (stat.have_fall) {
        const std::int64_t interval = sample - stat.last_fall;
        if (stat.fall_fall_count == 0U || interval < stat.fall_fall_min) {
            stat.fall_fall_min = interval;
        }
        if (stat.fall_fall_count == 0U || interval > stat.fall_fall_max) {
            stat.fall_fall_max = interval;
        }
        stat.fall_fall_count += 1U;
    }
    stat.last_fall = sample;
    stat.have_fall = true;
    stat.falling_edges += 1U;
}

void feed_sample(ChannelStat& stat, std::int64_t sample_idx, bool level) noexcept {
    if (!stat.have_prev) {
        stat.have_prev = true;
        stat.prev_level = level;
        return;
    }
    if (level == stat.prev_level) {
        return;
    }
    if (level) {
        note_rise(stat, sample_idx);
    } else {
        note_fall(stat, sample_idx);
    }
    stat.prev_level = level;
}

// --- 判定与报告 ---
[[nodiscard]] bool interval_ok(std::int64_t got_min, std::int64_t got_max,
                               std::int64_t period) noexcept {
    return (got_min >= period - k_period_tolerance) && (got_max <= period + k_period_tolerance);
}

struct IntervalSummary {
    std::int64_t got_min{0};
    std::int64_t got_max{0};
    std::uint64_t count{0U};
};

[[nodiscard]] std::string interval_verdict(std::string_view label, const IntervalSummary& summary,
                                           std::int64_t period, bool ok) {
    std::string line{"  "};
    line.append(label);
    line.append(": min=");
    append_number(line, summary.got_min);
    line.append(" max=");
    append_number(line, summary.got_max);
    line.append(" period=");
    append_number(line, period);
    line.append(" count=");
    append_number(line, summary.count);
    line.append(ok ? " OK" : " FAIL");
    return line;
}

[[nodiscard]] bool check_channel(const ChannelStat& stat) {
    std::string line{"CH"};
    append_number(line, stat.channel);
    line.append(": rising=");
    append_number(line, stat.rising_edges);
    line.append(" falling=");
    append_number(line, stat.falling_edges);
    put_line(line);

    const bool rise_ok = (stat.rise_rise_count > 0U) &&
                         interval_ok(stat.rise_rise_min, stat.rise_rise_max, stat.period);
    const bool fall_ok = (stat.fall_fall_count > 0U) &&
                         interval_ok(stat.fall_fall_min, stat.fall_fall_max, stat.period);

    put_line(interval_verdict("rise->rise",
                              {
                                  .got_min = stat.rise_rise_min,
                                  .got_max = stat.rise_rise_max,
                                  .count = stat.rise_rise_count,
                              },
                              stat.period, rise_ok));
    put_line(interval_verdict("fall->fall",
                              {
                                  .got_min = stat.fall_fall_min,
                                  .got_max = stat.fall_fall_max,
                                  .count = stat.fall_fall_count,
                              },
                              stat.period, fall_ok));

    if (stat.rise_rise_count == 0U) {
        put_line("  mean: n/a (no complete rising period)");
        return rise_ok && fall_ok;
    }
    const auto count_ld = static_cast<long double>(stat.rise_rise_count);
    const long double mean_period = static_cast<long double>(stat.interval_sum) / count_ld;
    const long double mean_high = static_cast<long double>(stat.high_samples) / count_ld;
    const long double period_err = mean_period - static_cast<long double>(stat.period);
    const long double high_err = mean_high - static_cast<long double>(stat.high);
    const auto period_lo = static_cast<std::int64_t>(std::llround(mean_period - 0.5L));
    const auto period_hi = static_cast<std::int64_t>(std::llround(mean_period + 0.5L));
    const bool freq_ok = interval_ok(period_lo, period_hi, stat.period);
    const auto high_lo = static_cast<std::int64_t>(std::llround(mean_high - 0.5L));
    const auto high_hi = static_cast<std::int64_t>(std::llround(mean_high + 0.5L));
    const bool duty_ok = interval_ok(high_lo, high_hi, stat.high);
    std::string mean_line{"  mean_period="};
    append_double(mean_line, static_cast<double>(mean_period));
    mean_line.append(" (err ");
    append_double(mean_line, static_cast<double>(period_err));
    mean_line.append(" sample) mean_high=");
    append_double(mean_line, static_cast<double>(mean_high));
    mean_line.append(" (err ");
    append_double(mean_line, static_cast<double>(high_err));
    mean_line.append(" sample) -> ");
    mean_line.append((freq_ok && duty_ok) ? "OK" : "FAIL");
    put_line(mean_line);
    return rise_ok && fall_ok && freq_ok && duty_ok;
}

// --- 参数解析 ---
[[nodiscard]] bool parse_positive(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::int64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        value = (value * 10) + static_cast<std::int64_t>(ch - '0');
    }
    out = value;
    return true;
}

[[nodiscard]] bool parse_channel_arg(std::string_view arg, ChannelStat& stat) noexcept {
    const std::size_t first_colon = arg.find(':');
    if (first_colon == std::string_view::npos) {
        return false;
    }
    const std::size_t second_colon = arg.find(':', first_colon + 1U);
    if (second_colon == std::string_view::npos) {
        return false;
    }
    std::int64_t channel = -1;
    const bool ok = parse_positive(arg.substr(0U, first_colon), channel) && (channel >= 0) &&
                    std::cmp_less(channel, static_cast<std::int64_t>(k_max_channel)) &&
                    parse_positive(arg.substr(first_colon + 1U, second_colon - first_colon - 1U),
                                   stat.period) &&
                    (stat.period > 0) && parse_positive(arg.substr(second_colon + 1U), stat.high) &&
                    (stat.high > 0) && (stat.high < stat.period);
    if (!ok) {
        return false;
    }
    stat.channel = static_cast<std::uint8_t>(channel);
    return true;
}

[[nodiscard]] int report_result(std::int64_t total_samples, std::int64_t samples,
                                const std::vector<ChannelStat>& stats) {
    std::string header{"record: "};
    append_number(header, total_samples);
    header.append(" samples, rate check vs samples=");
    append_number(header, samples);
    put_line(header);
    bool all_ok = (total_samples == samples);
    for (const ChannelStat& stat : stats) {
        all_ok = check_channel(stat) && all_ok;
    }
    put_line(all_ok ? "RESULT: OK" : "RESULT: FAIL");
    return all_ok ? 0 : 1;
}

[[nodiscard]] std::int64_t stream_chunks(std::FILE* file, std::int64_t samples,
                                         std::vector<ChannelStat>& stats) {
    std::vector<std::uint16_t> chunk(k_chunk_samples);
    std::int64_t total_samples = 0;
    while (std::cmp_less(total_samples, samples)) {
        const std::int64_t remaining = samples - total_samples;
        const std::size_t want =
            std::cmp_less(remaining, static_cast<std::int64_t>(k_chunk_samples))
                ? static_cast<std::size_t>(remaining)
                : k_chunk_samples;
        const std::size_t got = std::fread(chunk.data(), sizeof(std::uint16_t), want, file);
        if (got != want) {
            break;
        }
        for (std::size_t idx = 0U; idx < got; ++idx) {
            const std::uint16_t sample = chunk.at(idx);
            const auto sample_idx = total_samples + static_cast<std::int64_t>(idx);
            const auto sample_bits = static_cast<unsigned>(sample);
            for (ChannelStat& stat : stats) {
                const bool level = ((sample_bits >> stat.channel) & 1U) != 0U;
                feed_sample(stat, sample_idx, level);
            }
        }
        total_samples += static_cast<std::int64_t>(got);
    }
    return total_samples;
}

[[nodiscard]] int stream_and_check(const char* bin_path, std::int64_t samples,
                                   std::vector<ChannelStat>& stats) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* file = std::fopen(bin_path, "rb");
    if (file == nullptr) {
        std::string msg{"cannot open "};
        msg.append(bin_path);
        msg.push_back('\n');
        static_cast<void>(std::fputs(msg.c_str(), stderr));
        return 2;
    }
    const std::int64_t total_samples = stream_chunks(file, samples, stats);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const int close_rc = std::fclose(file);
    if (total_samples != samples) {
        static_cast<void>(std::fputs("short read: file smaller than samples*2 bytes\n", stderr));
        return 2;
    }
    if (close_rc != 0) {
        static_cast<void>(std::fputs("close failed\n", stderr));
        return 2;
    }
    return report_result(total_samples, samples, stats);
}

[[nodiscard]] bool parse_top_args(std::span<const std::string_view> args, std::int64_t& samples,
                                  std::int64_t& rate_hz) {
    if (args.size() < 4U) {
        return false;
    }
    return parse_positive(args.subspan(2U).front(), samples) && (samples > 0) &&
           parse_positive(args.subspan(3U).front(), rate_hz) && (rate_hz > 0);
}

[[nodiscard]] int run_checks(std::span<const std::string_view> args) {
    std::int64_t samples = 0;
    std::int64_t rate_hz = 0;
    if (!parse_top_args(args, samples, rate_hz)) {
        static_cast<void>(std::fputs("invalid samples/rate argument\n", stderr));
        return 2;
    }
    std::vector<ChannelStat> stats;
    for (const std::string_view arg : args.subspan(4U)) {
        ChannelStat stat{};
        if (!parse_channel_arg(arg, stat)) {
            std::string msg{"invalid channel spec: "};
            msg.append(arg);
            msg.push_back('\n');
            static_cast<void>(std::fputs(msg.c_str(), stderr));
            return 2;
        }
        stats.push_back(stat);
    }
    // rate_hz 仅用于打印核对（判据全部以采样为单位）。
    std::string rate_line{"config: rate_hz="};
    append_number(rate_line, rate_hz);
    put_line(rate_line);
    return stream_and_check(std::string{args.subspan(1U).front()}.c_str(), samples, stats);
}

} // namespace

int main(int argc, char* argv[]) {
    const std::span<char* const> raw{argv, static_cast<std::size_t>(argc)};
    if (raw.size() < 5U) {
        static_cast<void>(
            std::fputs("usage: hil_stream_edge_check <capture.bin> <samples> <rate_hz> "
                       "<ch>:<period_samples>:<high_samples> [...]\n",
                       stderr));
        return 2;
    }
    std::vector<std::string_view> args;
    args.reserve(raw.size());
    for (const char* const arg : raw) {
        args.emplace_back(arg);
    }
    return run_checks(args);
}
