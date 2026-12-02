#pragma once

// ============================================================================
// L5 离线分析引擎：stats（通道时序统计）与 inspect（时间窗边沿钻取）
//
// 契约来源：docs/SPEC.md §5.2 第 5/6 项、§5.3、REQ-CLI-04。
//
// inspect 窗口起点边沿语义（精确定义）：
//   通道 ch 在采样序号 s（s >= 1）处发生跳变沿，当且仅当
//   level(s, ch) != level(s - 1, ch)，对应时间戳 t_ns = (s - trigger_sample_index) * period_ns。
//   该边沿属于裁剪后闭区间窗口 [clipped_from_sample, clipped_to_sample]，当且仅当
//   clipped_from_sample <= s <= clipped_to_sample。
//   - 当 clipped_from_sample > 0 时，恰好落在窗口起点 s == clipped_from_sample 的边沿
//     （通过预读 sample[clipped_from_sample - 1] 判定）包含在窗口结果中；
//   - 当 clipped_from_sample == 0 时，采样 0 没有前驱采样，不产生边沿，边沿从 s == 1 起计。
// ============================================================================

#include "storage/capture_reader.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace atk::analyze {

inline constexpr std::uint64_t k_default_glitch_max_samples = 1ULL;
inline constexpr std::uint64_t k_default_inspect_limit = 200ULL;
inline constexpr std::uint64_t k_min_inspect_limit = 1ULL;
inline constexpr std::uint64_t k_max_inspect_limit = 10000ULL;

enum class AnalyzeError : std::uint8_t {
    invalid_argument,
    channel_not_enabled,
    reversed_window,
    limit_out_of_range,
    io_failed,
};

[[nodiscard]] constexpr std::string_view to_string(AnalyzeError err) noexcept {
    switch (err) {
    case AnalyzeError::invalid_argument:
        return "invalid_argument";
    case AnalyzeError::channel_not_enabled:
        return "channel_not_enabled";
    case AnalyzeError::reversed_window:
        return "reversed_window";
    case AnalyzeError::limit_out_of_range:
        return "limit_out_of_range";
    case AnalyzeError::io_failed:
        return "io_failed";
    }
    return "unknown_analyze_error";
}

struct PulseRangeNs {
    std::uint64_t min{0ULL};
    std::uint64_t max{0ULL};
};

struct ChannelStats {
    std::uint8_t channel{0U};
    std::uint64_t edges{0ULL};
    std::uint8_t idle_level{0U};
    std::optional<double> freq_hz_median;
    std::optional<double> duty_pct_median;
    std::optional<PulseRangeNs> high_ns;
    std::optional<PulseRangeNs> low_ns;
    std::uint64_t glitches{0ULL};
};

struct StatsResult {
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t captured_samples{0ULL};
    std::uint64_t trigger_sample_index{0ULL};
    std::uint64_t glitch_max_samples{k_default_glitch_max_samples};
    std::vector<ChannelStats> channels; // 按通道号升序
};

enum class EdgeDirection : std::uint8_t {
    rising = 0U,
    falling = 1U,
};

[[nodiscard]] constexpr std::string_view to_string(EdgeDirection dir) noexcept {
    return (dir == EdgeDirection::rising) ? "rising" : "falling";
}

struct EdgeEvent {
    std::int64_t t_ns{0};
    std::uint8_t ch{0U};
    EdgeDirection dir{EdgeDirection::rising};
};

struct ChannelLevel {
    std::uint8_t ch{0U};
    std::uint8_t level{0U};
};

struct InspectOptions {
    std::span<const std::uint8_t> channels; // 为空时默认使用 metadata.enabled_channels
    std::int64_t from_ns{0};
    std::int64_t to_ns{0};
    std::uint64_t limit{k_default_inspect_limit};
};

struct InspectResult {
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t captured_samples{0ULL};
    std::uint64_t trigger_sample_index{0ULL};
    std::int64_t requested_from_ns{0};
    std::int64_t requested_to_ns{0};
    bool window_empty{false};
    std::uint64_t clipped_from_sample{0ULL};
    std::uint64_t clipped_to_sample{0ULL};
    std::vector<ChannelLevel> levels_at_from;
    std::vector<ChannelLevel> levels_at_t0;
    std::vector<EdgeEvent> edges;
    std::uint64_t total_edges_in_window{0ULL};
    bool truncated{false};
};

// 流式计算各通道时序统计（channels 为空时默认取 metadata.enabled_channels）。
[[nodiscard]] std::expected<StatsResult, AnalyzeError>
compute_stats(storage::CaptureInput& input, std::span<const std::uint8_t> channels = {},
              std::uint64_t glitch_max_samples = k_default_glitch_max_samples) noexcept;

// 流式钻取指定时间窗内的跳变沿（以 trigger_sample_index 为 t=0）。
[[nodiscard]] std::expected<InspectResult, AnalyzeError>
inspect_window(storage::CaptureInput& input, const InspectOptions& opts) noexcept;

} // namespace atk::analyze
