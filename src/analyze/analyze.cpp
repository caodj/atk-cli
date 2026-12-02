#include "analyze/analyze.hpp"

#include "cli/parse.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace atk::analyze {
namespace {

constexpr std::size_t k_cycle_compact_threshold = 65536U;
constexpr std::size_t k_recent_cycle_probe = 4U;

struct SelectedChannels {
    std::array<std::uint8_t, proto::k_channel_count> ids{};
    std::uint8_t count{0U};
    std::uint16_t mask{0U};

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return std::span<const std::uint8_t>{ids}.first(count);
    }
};

[[nodiscard]] std::expected<SelectedChannels, AnalyzeError>
resolve_channels(const storage::CaptureMetadata& meta,
                 std::span<const std::uint8_t> requested) noexcept {
    SelectedChannels selected{};
    if (requested.empty()) {
        for (const std::uint8_t ch_id : meta.enabled_channels_span()) {
            selected.ids.at(selected.count) = ch_id;
            ++selected.count;
        }
        selected.mask = meta.enabled_channel_mask;
        return selected;
    }

    std::uint16_t req_mask = 0U;
    for (const std::uint8_t ch_id : requested) {
        if (ch_id >= proto::k_channel_count) {
            return std::unexpected(AnalyzeError::invalid_argument);
        }
        const auto bit = static_cast<std::uint16_t>(1U << ch_id);
        if ((meta.enabled_channel_mask & bit) == 0U) {
            return std::unexpected(AnalyzeError::channel_not_enabled);
        }
        req_mask = static_cast<std::uint16_t>(req_mask | bit);
    }

    selected.mask = req_mask;
    for (std::uint8_t ch_id = 0U; ch_id < proto::k_channel_count; ++ch_id) {
        if ((req_mask & static_cast<std::uint16_t>(1U << ch_id)) != 0U) {
            selected.ids.at(selected.count) = ch_id;
            ++selected.count;
        }
    }
    return selected;
}

struct CycleCount {
    std::uint64_t period_samples{0ULL};
    std::uint64_t high_samples{0ULL};
    std::uint64_t count{0ULL};
};

void compact_cycles(std::vector<CycleCount>& cycles) noexcept {
    if (cycles.size() <= 1U) {
        return;
    }
    std::ranges::sort(cycles, [](const CycleCount& lhs, const CycleCount& rhs) noexcept {
        if (lhs.period_samples != rhs.period_samples) {
            return lhs.period_samples < rhs.period_samples;
        }
        return lhs.high_samples < rhs.high_samples;
    });

    std::size_t write_idx = 0U;
    for (std::size_t read_idx = 1U; read_idx < cycles.size(); ++read_idx) {
        CycleCount& dst = cycles.at(write_idx);
        const CycleCount& src = cycles.at(read_idx);
        if (dst.period_samples == src.period_samples && dst.high_samples == src.high_samples) {
            dst.count += src.count;
        } else {
            ++write_idx;
            cycles.at(write_idx) = src;
        }
    }
    cycles.resize(write_idx + 1U);
}

void record_cycle(std::vector<CycleCount>& cycles, std::uint64_t period_samples,
                  std::uint64_t high_samples) noexcept {
    const std::size_t scan_begin =
        (cycles.size() > k_recent_cycle_probe) ? (cycles.size() - k_recent_cycle_probe) : 0U;
    for (std::size_t idx = cycles.size(); idx > scan_begin; --idx) {
        CycleCount& entry = cycles.at(idx - 1U);
        if (entry.period_samples == period_samples && entry.high_samples == high_samples) {
            ++entry.count;
            return;
        }
    }
    cycles.push_back(CycleCount{
        .period_samples = period_samples,
        .high_samples = high_samples,
        .count = 1ULL,
    });
    if (cycles.size() >= k_cycle_compact_threshold) {
        compact_cycles(cycles);
    }
}

[[nodiscard]] double compute_duty_pct(const CycleCount& cycle) noexcept {
    return (100.0 * static_cast<double>(cycle.high_samples)) /
           static_cast<double>(cycle.period_samples);
}

template <typename ValueFn>
[[nodiscard]] double weighted_median_sorted(const std::vector<CycleCount>& sorted_cycles,
                                            std::uint64_t total_count, ValueFn value_fn) noexcept {
    const std::uint64_t idx_hi = total_count / 2ULL;
    const std::uint64_t idx_lo = ((total_count & 1ULL) == 0ULL) ? (idx_hi - 1ULL) : idx_hi;

    bool found_lo = false;
    double val_lo = 0.0;
    double val_hi = 0.0;
    std::uint64_t seen = 0ULL;

    for (const CycleCount& entry : sorted_cycles) {
        seen += entry.count;
        if (!found_lo && seen > idx_lo) {
            val_lo = value_fn(entry);
            found_lo = true;
        }
        if (seen > idx_hi) {
            val_hi = value_fn(entry);
            break;
        }
    }
    if (idx_lo == idx_hi) {
        return val_lo;
    }
    return 0.5 * (val_lo + val_hi);
}

struct ChannelAccumulator {
    std::uint8_t channel{0U};
    std::uint16_t bit_mask{0U};
    std::uint8_t idle_level{0U};
    std::uint8_t prev_level{0U};
    std::uint64_t edges{0ULL};
    bool has_prev_edge{false};
    std::uint64_t prev_edge_idx{0ULL};
    bool first_edge_rising{false};
    std::uint64_t prev_same_dir_edge_idx{0ULL};
    std::uint64_t pending_first_half_samples{0ULL};
    bool has_high{false};
    std::uint64_t high_min_samples{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t high_max_samples{0ULL};
    bool has_low{false};
    std::uint64_t low_min_samples{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t low_max_samples{0ULL};
    std::uint64_t period_min_samples{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t period_max_samples{0ULL};
    std::uint64_t glitches{0ULL};
    std::vector<CycleCount> cycles;
    std::uint64_t total_cycles{0ULL};

    void record_complete_pulse(std::uint64_t width_samples, std::uint8_t pulse_level,
                               std::uint64_t glitch_max_samples) noexcept {
        if (pulse_level == 1U) {
            has_high = true;
            high_min_samples = std::min(high_min_samples, width_samples);
            high_max_samples = std::max(high_max_samples, width_samples);
        } else {
            has_low = true;
            low_min_samples = std::min(low_min_samples, width_samples);
            low_max_samples = std::max(low_max_samples, width_samples);
        }
        if (width_samples <= glitch_max_samples) {
            ++glitches;
        }
    }

    void on_edge(std::uint64_t sample_idx, std::uint8_t cur_level,
                 std::uint64_t glitch_max_samples) noexcept {
        const bool rising = (cur_level == 1U);
        ++edges;

        if (!has_prev_edge) {
            has_prev_edge = true;
            prev_edge_idx = sample_idx;
            first_edge_rising = rising;
            prev_same_dir_edge_idx = sample_idx;
            prev_level = cur_level;
            return;
        }

        const std::uint64_t pulse_samples = sample_idx - prev_edge_idx;
        record_complete_pulse(pulse_samples, prev_level, glitch_max_samples);

        if (rising != first_edge_rising) {
            pending_first_half_samples = pulse_samples;
        } else {
            const std::uint64_t period_samples = sample_idx - prev_same_dir_edge_idx;
            const std::uint64_t high_samples =
                first_edge_rising ? pending_first_half_samples : pulse_samples;
            period_min_samples = std::min(period_min_samples, period_samples);
            period_max_samples = std::max(period_max_samples, period_samples);
            record_cycle(cycles, period_samples, high_samples);
            ++total_cycles;
            prev_same_dir_edge_idx = sample_idx;
        }

        prev_edge_idx = sample_idx;
        prev_level = cur_level;
    }

    [[nodiscard]] ChannelStats finalize(std::uint64_t sample_rate_hz,
                                        std::uint64_t period_ns) noexcept {
        ChannelStats out{};
        out.channel = channel;
        out.edges = edges;
        out.idle_level = idle_level;
        out.glitches = glitches;

        if (has_high) {
            out.high_ns = PulseRangeNs{
                .min = high_min_samples * period_ns,
                .max = high_max_samples * period_ns,
            };
        }
        if (has_low) {
            out.low_ns = PulseRangeNs{
                .min = low_min_samples * period_ns,
                .max = low_max_samples * period_ns,
            };
        }
        if (total_cycles == 0ULL) {
            return out;
        }

        out.period_ns = PulseRangeNs{
            .min = period_min_samples * period_ns,
            .max = period_max_samples * period_ns,
        };

        std::ranges::sort(cycles, [](const CycleCount& lhs, const CycleCount& rhs) noexcept {
            return lhs.period_samples < rhs.period_samples;
        });
        out.freq_hz_median = weighted_median_sorted(
            cycles, total_cycles, [sample_rate_hz](const CycleCount& entry) noexcept {
                return static_cast<double>(sample_rate_hz) /
                       static_cast<double>(entry.period_samples);
            });

        std::ranges::sort(cycles, [](const CycleCount& lhs, const CycleCount& rhs) noexcept {
            return compute_duty_pct(lhs) < compute_duty_pct(rhs);
        });
        out.duty_pct_median = weighted_median_sorted(
            cycles, total_cycles,
            [](const CycleCount& entry) noexcept { return compute_duty_pct(entry); });
        return out;
    }
};

struct StatsScanState {
    std::uint16_t selected_mask{0U};
    std::uint64_t glitch_max_samples{k_default_glitch_max_samples};
    std::vector<ChannelAccumulator> accumulators;
    std::uint16_t prev_word{0U};
};

void apply_stats_sample_edges(std::uint16_t word, unsigned diff_u, std::uint64_t sample_idx,
                              StatsScanState& state) noexcept {
    for (ChannelAccumulator& acc : state.accumulators) {
        if ((diff_u & static_cast<unsigned>(acc.bit_mask)) == 0U) {
            continue;
        }
        const auto cur_level = static_cast<std::uint8_t>(
            (static_cast<unsigned>(word) & static_cast<unsigned>(acc.bit_mask)) != 0U ? 1U : 0U);
        acc.on_edge(sample_idx, cur_level, state.glitch_max_samples);
    }
}

void process_stats_chunk(std::span<const std::uint16_t> samples, std::uint64_t base_index,
                         StatsScanState& state) noexcept {
    std::uint64_t sample_idx = base_index;
    for (const std::uint16_t word : samples) {
        const unsigned diff_u =
            (static_cast<unsigned>(word) ^ static_cast<unsigned>(state.prev_word)) &
            static_cast<unsigned>(state.selected_mask);
        if (diff_u != 0U) {
            apply_stats_sample_edges(word, diff_u, sample_idx, state);
            state.prev_word = word;
        }
        ++sample_idx;
    }
}

[[nodiscard]] std::vector<ChannelLevel> extract_levels(std::uint16_t sample_word,
                                                       const SelectedChannels& selected) noexcept {
    std::vector<ChannelLevel> levels;
    levels.reserve(selected.count);
    for (const std::uint8_t ch_id : selected.span()) {
        const auto bit = static_cast<std::uint16_t>(1U << ch_id);
        levels.push_back(ChannelLevel{
            .ch = ch_id,
            .level = static_cast<std::uint8_t>((sample_word & bit) != 0U ? 1U : 0U),
        });
    }
    return levels;
}

struct ClippedRange {
    bool empty{true};
    std::uint64_t from_sample{0ULL};
    std::uint64_t to_sample{0ULL};
};

[[nodiscard]] ClippedRange clip_inspect_range(const cli::InspectSampleWindow& win,
                                              std::uint64_t captured_samples,
                                              std::uint64_t trigger_sample_index) noexcept {
    const auto t0_i64 = static_cast<std::int64_t>(trigger_sample_index);
    const auto max_idx = static_cast<std::int64_t>(captured_samples - 1ULL);
    const std::int64_t max_offset = max_idx - t0_i64;

    std::uint64_t clamped_from = 0ULL;
    if (win.from_offset <= -t0_i64) {
        clamped_from = 0ULL;
    } else if (win.from_offset >= max_offset) {
        clamped_from = captured_samples - 1ULL;
    } else {
        clamped_from = static_cast<std::uint64_t>(t0_i64 + win.from_offset);
    }

    if (win.from_offset > win.to_offset || win.to_offset < -t0_i64 || win.from_offset > max_offset) {
        return ClippedRange{
            .empty = true,
            .from_sample = clamped_from,
            .to_sample = clamped_from,
        };
    }

    std::uint64_t clamped_to = 0ULL;
    if (win.to_offset >= max_offset) {
        clamped_to = captured_samples - 1ULL;
    } else {
        clamped_to = static_cast<std::uint64_t>(t0_i64 + win.to_offset);
    }

    return ClippedRange{
        .empty = false,
        .from_sample = clamped_from,
        .to_sample = clamped_to,
    };
}

struct InspectScanContext {
    SelectedChannels selected{};
    std::int64_t t0_i64{0};
    std::int64_t period_i64{0};
    std::uint64_t scan_start{0ULL};
    std::uint64_t scan_end{0ULL};
    std::uint64_t limit{k_default_inspect_limit};
    std::uint16_t prev_word{0U};
};

void emit_edges_for_sample(std::uint16_t word, unsigned diff_u, std::int64_t t_ns,
                           const InspectScanContext& ctx, InspectResult& result) noexcept {
    for (const std::uint8_t ch_id : ctx.selected.span()) {
        const unsigned bit = 1U << ch_id;
        if ((diff_u & bit) == 0U) {
            continue;
        }
        ++result.total_edges_in_window;
        if (result.edges.size() < ctx.limit) {
            const bool rising = (static_cast<unsigned>(word) & bit) != 0U;
            result.edges.push_back(EdgeEvent{
                .t_ns = t_ns,
                .ch = ch_id,
                .dir = rising ? EdgeDirection::rising : EdgeDirection::falling,
            });
        } else {
            result.truncated = true;
        }
    }
}

void scan_inspect_chunk(std::span<const std::uint16_t> samples, std::uint64_t base_index,
                        InspectScanContext& ctx, InspectResult& result) noexcept {
    std::uint64_t sample_idx = base_index;
    for (const std::uint16_t word : samples) {
        const unsigned diff_u =
            (static_cast<unsigned>(word) ^ static_cast<unsigned>(ctx.prev_word)) &
            static_cast<unsigned>(ctx.selected.mask);
        if (diff_u != 0U) {
            const std::int64_t t_ns =
                (static_cast<std::int64_t>(sample_idx) - ctx.t0_i64) * ctx.period_i64;
            emit_edges_for_sample(word, diff_u, t_ns, ctx, result);
            ctx.prev_word = word;
        }
        ++sample_idx;
    }
}

[[nodiscard]] std::expected<void, AnalyzeError>
stream_inspect_edges(storage::CaptureInput& input, InspectScanContext& ctx,
                     InspectResult& result) noexcept {
    if (ctx.scan_start > ctx.scan_end) {
        return {};
    }
    if (const auto seek_res = input.seek_sample(ctx.scan_start); !seek_res.has_value()) {
        return std::unexpected(AnalyzeError::io_failed);
    }

    std::vector<std::uint16_t> chunk(storage::k_stream_read_chunk_samples);
    std::uint64_t remaining = (ctx.scan_end - ctx.scan_start) + 1ULL;
    std::uint64_t current = ctx.scan_start;
    const std::uint64_t max_iters = (remaining / chunk.size()) + 2ULL;

    for (std::uint64_t iter = 0ULL; iter < max_iters && remaining > 0ULL; ++iter) {
        const auto want = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(chunk.size())));
        const auto read_res = input.read_samples(std::span<std::uint16_t>{chunk}.first(want));
        if (!read_res.has_value() || *read_res != want) {
            return std::unexpected(AnalyzeError::io_failed);
        }
        scan_inspect_chunk(std::span<const std::uint16_t>{chunk}.first(want), current, ctx, result);
        current += static_cast<std::uint64_t>(want);
        remaining -= static_cast<std::uint64_t>(want);
    }
    return {};
}


[[nodiscard]] std::expected<InspectScanContext, AnalyzeError>
build_inspect_scan_context(storage::CaptureInput& input, const SelectedChannels& selected,
                           const ClippedRange& clipped, std::uint16_t from_word,
                           std::uint64_t limit) noexcept {
    const storage::CaptureMetadata& meta = input.metadata();
    InspectScanContext ctx{};
    ctx.selected = selected;
    ctx.t0_i64 = static_cast<std::int64_t>(meta.trigger_sample_index);
    ctx.period_i64 = static_cast<std::int64_t>(meta.period_ns);
    ctx.scan_end = clipped.to_sample;
    ctx.limit = limit;
    ctx.prev_word = from_word;
    ctx.scan_start = 1ULL;

    if (clipped.from_sample > 0ULL) {
        const auto pred_word = input.read_sample_at(clipped.from_sample - 1ULL);
        if (!pred_word.has_value()) {
            return std::unexpected(AnalyzeError::io_failed);
        }
        ctx.prev_word = *pred_word;
        ctx.scan_start = clipped.from_sample;
    }
    return ctx;
}

} // namespace

std::expected<StatsResult, AnalyzeError> compute_stats(storage::CaptureInput& input,
                                                       std::span<const std::uint8_t> channels,
                                                       std::uint64_t glitch_max_samples) noexcept {
    const storage::CaptureMetadata& meta = input.metadata();
    const auto selected = resolve_channels(meta, channels);
    if (!selected.has_value()) {
        return std::unexpected(selected.error());
    }

    StatsResult result{};
    result.sample_rate_hz = meta.sample_rate_hz;
    result.captured_samples = meta.captured_samples;
    result.trigger_sample_index = meta.trigger_sample_index;
    result.glitch_max_samples = glitch_max_samples;
    result.channels.reserve(selected->count);

    if (meta.captured_samples == 0ULL) {
        for (const std::uint8_t ch_id : selected->span()) {
            ChannelStats empty_stats{};
            empty_stats.channel = ch_id;
            result.channels.push_back(empty_stats);
        }
        return result;
    }

    const auto first_sample = input.read_sample_at(0ULL);
    if (!first_sample.has_value()) {
        return std::unexpected(AnalyzeError::io_failed);
    }

    StatsScanState state{};
    state.selected_mask = selected->mask;
    state.glitch_max_samples = glitch_max_samples;
    state.prev_word = *first_sample;
    state.accumulators.reserve(selected->count);
    for (const std::uint8_t ch_id : selected->span()) {
        const auto bit = static_cast<std::uint16_t>(1U << ch_id);
        const auto init_lvl = static_cast<std::uint8_t>((*first_sample & bit) != 0U ? 1U : 0U);
        ChannelAccumulator acc{};
        acc.channel = ch_id;
        acc.bit_mask = bit;
        acc.idle_level = init_lvl;
        acc.prev_level = init_lvl;
        state.accumulators.push_back(acc);
    }

    std::vector<std::uint16_t> chunk(storage::k_stream_read_chunk_samples);
    std::uint64_t next_idx = 1ULL;
    const std::uint64_t max_iters = (meta.captured_samples / chunk.size()) + 2ULL;

    for (std::uint64_t iter = 0ULL; iter < max_iters && next_idx < meta.captured_samples; ++iter) {
        const auto read_res = input.read_samples(chunk);
        if (!read_res.has_value() || *read_res == 0U) {
            return std::unexpected(AnalyzeError::io_failed);
        }
        process_stats_chunk(std::span<const std::uint16_t>{chunk}.first(*read_res), next_idx,
                            state);
        next_idx += static_cast<std::uint64_t>(*read_res);
    }

    for (ChannelAccumulator& acc : state.accumulators) {
        result.channels.push_back(acc.finalize(meta.sample_rate_hz, meta.period_ns));
    }
    return result;
}

std::expected<InspectResult, AnalyzeError> inspect_window(storage::CaptureInput& input,
                                                          const InspectOptions& opts) noexcept {
    if (opts.from_ns > opts.to_ns) {
        return std::unexpected(AnalyzeError::reversed_window);
    }
    if (opts.limit < k_min_inspect_limit || opts.limit > k_max_inspect_limit) {
        return std::unexpected(AnalyzeError::limit_out_of_range);
    }

    const storage::CaptureMetadata& meta = input.metadata();
    const auto selected = resolve_channels(meta, opts.channels);
    if (!selected.has_value()) {
        return std::unexpected(selected.error());
    }

    InspectResult result{};
    result.sample_rate_hz = meta.sample_rate_hz;
    result.captured_samples = meta.captured_samples;
    result.trigger_sample_index = meta.trigger_sample_index;
    result.requested_from_ns = opts.from_ns;
    result.requested_to_ns = opts.to_ns;

    if (meta.captured_samples == 0ULL) {
        result.window_empty = true;
        return result;
    }

    const auto win = cli::inspect_window_to_offsets(opts.from_ns, opts.to_ns, meta.period_ns);
    if (!win.has_value()) {
        return std::unexpected(AnalyzeError::reversed_window);
    }

    const auto t0_word = input.read_sample_at(meta.trigger_sample_index);
    if (!t0_word.has_value()) {
        return std::unexpected(AnalyzeError::io_failed);
    }
    result.levels_at_t0 = extract_levels(*t0_word, *selected);

    const ClippedRange clipped =
        clip_inspect_range(*win, meta.captured_samples, meta.trigger_sample_index);
    result.window_empty = clipped.empty;
    result.clipped_from_sample = clipped.from_sample;
    result.clipped_to_sample = clipped.to_sample;

    const auto from_word = input.read_sample_at(clipped.from_sample);
    if (!from_word.has_value()) {
        return std::unexpected(AnalyzeError::io_failed);
    }
    result.levels_at_from = extract_levels(*from_word, *selected);

    if (clipped.empty) {
        return result;
    }

    auto scan_ctx =
        build_inspect_scan_context(input, *selected, clipped, *from_word, opts.limit);
    if (!scan_ctx.has_value()) {
        return std::unexpected(scan_ctx.error());
    }

    result.edges.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(opts.limit, 256ULL)));
    if (const auto scan_res = stream_inspect_edges(input, *scan_ctx, result);
        !scan_res.has_value()) {
        return std::unexpected(scan_res.error());
    }
    return result;
}

} // namespace atk::analyze
