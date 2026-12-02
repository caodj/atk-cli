#include "analyze/analyze.hpp"
#include "cli/app.hpp"
#include "cli/app_internal.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"
#include "cli/parse.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace atk::cli::detail {
namespace {

constexpr std::array<std::string_view, proto::k_channel_count> k_channel_keys = {
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15",
};

constexpr std::string_view k_stats_help =
    "usage: atk-cli stats --in <bin-path> [options]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --in <bin-path>              input .bin file (companion .meta.json required)\n"
    "  --channels <list>            subset of enabled channels (default: all enabled)\n"
    "  --glitch-max-samples <n>     max pulse width in samples counted as glitch (default: 1)\n"
    "  --no-verify                  skip SHA-256 verification of the .bin file\n"
    "  --json                       emit a single JSON object on stdout\n"
    "  --log-level <level>          stderr log level: error|warn|info|debug (default: warn)\n";

constexpr std::string_view k_inspect_help =
    "usage: atk-cli inspect --in <bin-path> --from <t> --to <t> [options]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --in <bin-path>              input .bin file (companion .meta.json required)\n"
    "  --channels <list>            subset of enabled channels (default: all enabled)\n"
    "  --from <t>                   window start time relative to trigger (ns|us|ms|s, signed)\n"
    "  --to <t>                     window end time relative to trigger (ns|us|ms|s, signed)\n"
    "  --limit <n>                  max edges returned, 1..10000 (default: 200)\n"
    "  --no-verify                  skip SHA-256 verification of the .bin file\n"
    "  --json                       emit a single JSON object on stdout\n"
    "  --log-level <level>          stderr log level: error|warn|info|debug (default: warn)\n";

[[nodiscard]] std::string_view channel_key(std::uint8_t ch_id) noexcept {
    return (ch_id < k_channel_keys.size()) ? k_channel_keys.at(ch_id) : "0";
}

[[nodiscard]] capture::CaptureError make_read_error(storage::ReadError err) noexcept {
    return make_error(ErrorCode::corrupt_input, storage::describe_read_error(err));
}

[[nodiscard]] capture::CaptureError make_analyze_error(analyze::AnalyzeError err) noexcept {
    switch (err) {
    case analyze::AnalyzeError::channel_not_enabled:
        return make_error(ErrorCode::invalid_args,
                          "requested channel is not present in enabled_channels");
    case analyze::AnalyzeError::reversed_window:
        return make_error(ErrorCode::invalid_args, "--from must be less than or equal to --to");
    case analyze::AnalyzeError::limit_out_of_range:
        return make_error(ErrorCode::invalid_args, "--limit must be within 1..10000");
    case analyze::AnalyzeError::invalid_argument:
        return make_error(ErrorCode::invalid_args, "invalid analysis argument");
    case analyze::AnalyzeError::io_failed:
        return make_error(ErrorCode::corrupt_input, "failed while streaming samples from .bin");
    }
    return make_error(ErrorCode::internal, "unexpected analysis error");
}

void write_pulse_range_json(JsonWriter& writer, std::string_view key_name,
                            const std::optional<analyze::PulseRangeNs>& range) noexcept {
    if (!range.has_value()) {
        writer.field_null(key_name);
        return;
    }
    writer.key(key_name);
    writer.begin_object();
    writer.field_uint("min", range->min);
    writer.field_uint("max", range->max);
    writer.end_object();
}

void write_single_channel_stats_json(JsonWriter& writer, const analyze::ChannelStats& stats) noexcept {
    writer.begin_object();
    writer.field_uint("edges", stats.edges);
    writer.field_uint("idle_level", stats.idle_level);
    if (stats.freq_hz_median.has_value()) {
        writer.field_double("freq_hz_median", *stats.freq_hz_median);
    } else {
        writer.field_null("freq_hz_median");
    }
    if (stats.duty_pct_median.has_value()) {
        writer.field_double("duty_pct_median", *stats.duty_pct_median);
    } else {
        writer.field_null("duty_pct_median");
    }
    write_pulse_range_json(writer, "high_ns", stats.high_ns);
    write_pulse_range_json(writer, "low_ns", stats.low_ns);
    write_pulse_range_json(writer, "period_ns", stats.period_ns);
    writer.field_uint("glitches", stats.glitches);
    writer.end_object();
}

void write_levels_object_json(JsonWriter& writer, std::string_view key_name,
                              std::span<const analyze::ChannelLevel> levels) noexcept {
    writer.key(key_name);
    writer.begin_object();
    for (const analyze::ChannelLevel& item : levels) {
        writer.field_uint(channel_key(item.ch), item.level);
    }
    writer.end_object();
}

struct ParsedStatsArgs {
    std::string_view input_bin;
    bool has_in{false};
    ChannelList channels{};
    bool has_channels{false};
    std::uint64_t glitch_max_samples{analyze::k_default_glitch_max_samples};
    bool no_verify{false};
    OutputConfig output{};
};

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_stats_value_option(std::string_view name, std::string_view value,
                         ParsedStatsArgs& parsed) noexcept {
    if (name == "--in") {
        if (value.empty()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "--in must not be empty"));
        }
        parsed.input_bin = value;
        parsed.has_in = true;
        return {};
    }
    if (name == "--channels") {
        const auto chs = parse_channel_list(value);
        if (!chs.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --channels list"));
        }
        parsed.channels = *chs;
        parsed.has_channels = true;
        return {};
    }
    if (name == "--glitch-max-samples") {
        const auto val = parse_si_u64(value);
        if (!val.has_value()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "invalid --glitch-max-samples value"));
        }
        parsed.glitch_max_samples = *val;
        return {};
    }
    if (name == "--log-level") {
        const auto lvl = parse_log_level(value);
        if (!lvl.has_value()) {
            return std::unexpected(lvl.error());
        }
        parsed.output.log_level = *lvl;
        return {};
    }
    std::string msg{"unknown option for stats: "};
    msg.append(name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_common_analyze_flag(std::string_view name, std::optional<std::string_view> inline_val,
                              bool& json_flag, bool& no_verify_flag) noexcept {
    if (name != "--json" && name != "--no-verify") {
        return false;
    }
    if (const auto ok = reject_flag_value(inline_val, name); !ok.has_value()) {
        return std::unexpected(ok.error());
    }
    if (name == "--json") {
        json_flag = true;
    } else {
        no_verify_flag = true;
    }
    return true;
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_stats_args(std::span<const std::string_view> args, ParsedStatsArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res =
            try_apply_common_analyze_flag(name, inline_val, parsed.output.json, parsed.no_verify);
        if (!flag_res.has_value()) {
            return std::unexpected(flag_res.error());
        }
        if (*flag_res) {
            continue;
        }
        if (!name.starts_with("--")) {
            std::string msg{"unexpected positional argument: "};
            msg.append(token);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }

        const auto val = consume_option_value(args, idx, inline_val, name);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        if (const auto res = apply_stats_value_option(name, *val, parsed); !res.has_value()) {
            return std::unexpected(res.error());
        }
    }
    if (!parsed.has_in || parsed.input_bin.empty()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--in <bin-path> is required"));
    }
    return {};
}

void write_stats_json(const OutputConfig& out_cfg, std::string_view input_bin,
                      const analyze::StatsResult& stats) noexcept {
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "stats");
    writer.field_string("input_bin", input_bin);
    writer.field_uint("sample_rate_hz", stats.sample_rate_hz);
    writer.field_uint("captured_samples", stats.captured_samples);
    writer.field_uint("trigger_sample_index", stats.trigger_sample_index);
    writer.field_uint("glitch_max_samples", stats.glitch_max_samples);
    write_channel_stats_map_json(writer, "channels", stats.channels);
    writer.end_object();
    writer.newline();
}

void write_stats_text(const OutputConfig& out_cfg, std::string_view input_bin,
                      const analyze::StatsResult& stats) noexcept {
    std::string header{"stats: in="};
    header.append(input_bin);
    header.append(" rate=");
    append_uint(header, stats.sample_rate_hz);
    header.append(" samples=");
    append_uint(header, stats.captured_samples);
    header.append("\n");
    write_text(header, out_cfg.out);
    write_channel_stats_text(out_cfg, stats.channels);
}

struct ParsedInspectArgs {
    std::string_view input_bin;
    bool has_in{false};
    ChannelList channels{};
    bool has_channels{false};
    std::int64_t from_ns{0};
    bool has_from{false};
    std::int64_t to_ns{0};
    bool has_to{false};
    std::uint64_t limit{analyze::k_default_inspect_limit};
    bool no_verify{false};
    OutputConfig output{};
};

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_inspect_time_or_limit(std::string_view name, std::string_view value,
                            ParsedInspectArgs& parsed) noexcept {
    if (name == "--from" || name == "--to") {
        const auto time_ns = parse_time_ns(value, true);
        if (!time_ns.has_value()) {
            std::string msg{"invalid time value for "};
            msg.append(name);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }
        if (name == "--from") {
            parsed.from_ns = *time_ns;
            parsed.has_from = true;
        } else {
            parsed.to_ns = *time_ns;
            parsed.has_to = true;
        }
        return {};
    }
    const auto lim = parse_si_u64(value);
    if (!lim.has_value()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --limit value"));
    }
    if (*lim < analyze::k_min_inspect_limit || *lim > analyze::k_max_inspect_limit) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--limit must be within 1..10000"));
    }
    parsed.limit = *lim;
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_inspect_value_option(std::string_view name, std::string_view value,
                           ParsedInspectArgs& parsed) noexcept {
    if (name == "--in") {
        if (value.empty()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "--in must not be empty"));
        }
        parsed.input_bin = value;
        parsed.has_in = true;
        return {};
    }
    if (name == "--channels") {
        const auto chs = parse_channel_list(value);
        if (!chs.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --channels list"));
        }
        parsed.channels = *chs;
        parsed.has_channels = true;
        return {};
    }
    if (name == "--from" || name == "--to" || name == "--limit") {
        return apply_inspect_time_or_limit(name, value, parsed);
    }
    if (name == "--log-level") {
        const auto lvl = parse_log_level(value);
        if (!lvl.has_value()) {
            return std::unexpected(lvl.error());
        }
        parsed.output.log_level = *lvl;
        return {};
    }
    std::string msg{"unknown option for inspect: "};
    msg.append(name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
validate_required_inspect_args(const ParsedInspectArgs& parsed) noexcept {
    if (!parsed.has_in || parsed.input_bin.empty()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--in <bin-path> is required"));
    }
    if (!parsed.has_from || !parsed.has_to) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--from <t> and --to <t> are required"));
    }
    if (parsed.from_ns > parsed.to_ns) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--from must be less than or equal to --to"));
    }
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_inspect_args(std::span<const std::string_view> args, ParsedInspectArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res =
            try_apply_common_analyze_flag(name, inline_val, parsed.output.json, parsed.no_verify);
        if (!flag_res.has_value()) {
            return std::unexpected(flag_res.error());
        }
        if (*flag_res) {
            continue;
        }
        if (!name.starts_with("--")) {
            std::string msg{"unexpected positional argument: "};
            msg.append(token);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }

        const auto val = consume_option_value(args, idx, inline_val, name);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        if (const auto res = apply_inspect_value_option(name, *val, parsed); !res.has_value()) {
            return std::unexpected(res.error());
        }
    }
    return validate_required_inspect_args(parsed);
}

void write_inspect_json(const OutputConfig& out_cfg, std::string_view input_bin,
                        const analyze::InspectResult& res) noexcept {
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "inspect");
    writer.field_string("input_bin", input_bin);
    writer.field_uint("sample_rate_hz", res.sample_rate_hz);
    writer.field_uint("captured_samples", res.captured_samples);
    writer.field_uint("trigger_sample_index", res.trigger_sample_index);

    writer.key("window");
    writer.begin_object();
    writer.field_int("from_ns", res.requested_from_ns);
    writer.field_int("to_ns", res.requested_to_ns);
    if (res.window_empty) {
        writer.field_null("from_sample");
        writer.field_null("to_sample");
    } else {
        writer.field_uint("from_sample", res.clipped_from_sample);
        writer.field_uint("to_sample", res.clipped_to_sample);
    }
    writer.field_bool("empty", res.window_empty);
    writer.end_object();

    write_levels_object_json(writer, "levels_at_from", res.levels_at_from);
    write_levels_object_json(writer, "levels_at_t0", res.levels_at_t0);

    writer.key("edges");
    writer.begin_array();
    for (const analyze::EdgeEvent& edge : res.edges) {
        writer.begin_object();
        writer.field_int("t_ns", edge.t_ns);
        writer.field_uint("ch", edge.ch);
        writer.field_string("dir", analyze::to_string(edge.dir));
        writer.end_object();
    }
    writer.end_array();

    writer.field_uint("total_edges_in_window", res.total_edges_in_window);
    writer.field_bool("truncated", res.truncated);
    writer.end_object();
    writer.newline();
}

void write_inspect_text(const OutputConfig& out_cfg, std::string_view input_bin,
                        const analyze::InspectResult& res) noexcept {
    std::string out{"inspect: in="};
    out.append(input_bin);
    out.append(" total_edges=");
    append_uint(out, res.total_edges_in_window);
    out.append(" shown=");
    append_uint(out, res.edges.size());
    out.append(" truncated=");
    out.append(res.truncated ? "true" : "false");
    out.append("\n");
    for (const analyze::EdgeEvent& edge : res.edges) {
        out.append("  t_ns=");
        append_int(out, edge.t_ns);
        out.append(" ch=");
        append_uint(out, edge.ch);
        out.append(" dir=");
        out.append(analyze::to_string(edge.dir));
        out.append("\n");
    }
    write_text(out, out_cfg.out);
}

} // namespace

void write_channel_stats_map_json(JsonWriter& writer, std::string_view field_name,
                                  std::span<const analyze::ChannelStats> channels) noexcept {
    writer.key(field_name);
    writer.begin_object();
    for (const analyze::ChannelStats& stats : channels) {
        writer.key(channel_key(stats.channel));
        write_single_channel_stats_json(writer, stats);
    }
    writer.end_object();
}

void write_channel_stats_text(const OutputConfig& cfg,
                              std::span<const analyze::ChannelStats> channels) noexcept {
    for (const analyze::ChannelStats& stats : channels) {
        std::string line{"  ch"};
        append_uint(line, stats.channel);
        line.append(": edges=");
        append_uint(line, stats.edges);
        line.append(" idle=");
        append_uint(line, stats.idle_level);
        line.append(" freq_hz=");
        if (stats.freq_hz_median.has_value()) {
            append_double(line, *stats.freq_hz_median);
        } else {
            line.append("null");
        }
        line.append(" duty_pct=");
        if (stats.duty_pct_median.has_value()) {
            append_double(line, *stats.duty_pct_median);
        } else {
            line.append("null");
        }
        line.append(" glitches=");
        append_uint(line, stats.glitches);
        line.append("\n");
        write_text(line, cfg.out);
    }
}

ExitCode run_stats_command(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_stats_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedStatsArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;

    if (const auto parse_res = parse_stats_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "stats", parse_res.error());
        return parse_res.error().exit_code();
    }

    log_line(parsed.output, LogLevel::info, "stats: opening capture input");
    auto input = storage::open_capture_input(parsed.input_bin, !parsed.no_verify);
    if (!input.has_value()) {
        const auto err = make_read_error(input.error());
        emit_error(parsed.output, "stats", err);
        return err.exit_code();
    }

    const std::span<const std::uint8_t> req_chs =
        parsed.has_channels ? parsed.channels.span() : std::span<const std::uint8_t>{};
    const auto stats = analyze::compute_stats(*input, req_chs, parsed.glitch_max_samples);
    if (!stats.has_value()) {
        const auto err = make_analyze_error(stats.error());
        emit_error(parsed.output, "stats", err);
        return err.exit_code();
    }

    if (parsed.output.json) {
        write_stats_json(parsed.output, parsed.input_bin, *stats);
    } else {
        write_stats_text(parsed.output, parsed.input_bin, *stats);
    }
    return ExitCode::ok;
}

ExitCode run_inspect_command(std::span<const std::string_view> args,
                             const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_inspect_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedInspectArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;

    if (const auto parse_res = parse_inspect_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "inspect", parse_res.error());
        return parse_res.error().exit_code();
    }

    log_line(parsed.output, LogLevel::info, "inspect: opening capture input");
    auto input = storage::open_capture_input(parsed.input_bin, !parsed.no_verify);
    if (!input.has_value()) {
        const auto err = make_read_error(input.error());
        emit_error(parsed.output, "inspect", err);
        return err.exit_code();
    }

    const analyze::InspectOptions opts{
        .channels = parsed.has_channels ? parsed.channels.span() : std::span<const std::uint8_t>{},
        .from_ns = parsed.from_ns,
        .to_ns = parsed.to_ns,
        .limit = parsed.limit,
    };
    const auto inspect_res = analyze::inspect_window(*input, opts);
    if (!inspect_res.has_value()) {
        const auto err = make_analyze_error(inspect_res.error());
        emit_error(parsed.output, "inspect", err);
        return err.exit_code();
    }

    if (parsed.output.json) {
        write_inspect_json(parsed.output, parsed.input_bin, *inspect_res);
    } else {
        write_inspect_text(parsed.output, parsed.input_bin, *inspect_res);
    }
    return ExitCode::ok;
}

} // namespace atk::cli::detail
