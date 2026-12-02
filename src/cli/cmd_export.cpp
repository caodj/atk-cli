#include "cli/app.hpp"
#include "cli/app_internal.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"
#include "cli/parse.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"
#include "storage/export_format.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace atk::cli::detail {
namespace {

constexpr std::uint64_t k_default_export_max_bytes = 268435456ULL; // 256 MiB（SPEC §5.2 第 7 项）

constexpr std::string_view k_export_help =
    "usage: atk-cli export --in <bin-path> --format vcd|sr --out <path> [options]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --in <bin-path>              input .bin file (companion .meta.json required)\n"
    "  --format <fmt>               output format: vcd or sr\n"
    "  --out <path>                 output file (written atomically via <path>.tmp)\n"
    "  --channels <list>            subset of enabled channels (default: all enabled)\n"
    "  --from <t>                   window start time relative to trigger (ns|us|ms|s, signed)\n"
    "  --to <t>                     window end time relative to trigger (ns|us|ms|s, signed)\n"
    "  --max-bytes <n>              output size limit (SI/binary suffixes, default: 256MiB)\n"
    "  --no-verify                  skip SHA-256 verification of the .bin file\n"
    "  --json                       emit a single JSON object on stdout\n"
    "  --log-level <level>          stderr log level: error|warn|info|debug (default: warn)\n";

// 字段按对齐要求排序（避免 clang-analyzer-optin.performance.Padding 告警）。
struct ParsedExportArgs {
    std::int64_t from_ns{0};
    std::int64_t to_ns{0};
    std::uint64_t max_bytes{k_default_export_max_bytes};
    std::string_view input_bin;
    std::string_view out_path;
    OutputConfig output{};
    ChannelList channels{};
    storage::ExportFormat format{storage::ExportFormat::vcd};
    bool has_in{false};
    bool has_out{false};
    bool has_format{false};
    bool has_channels{false};
    bool has_from{false};
    bool has_to{false};
    bool no_verify{false};
};

[[nodiscard]] capture::CaptureError make_read_error(storage::ReadError err) noexcept {
    return make_error(ErrorCode::corrupt_input, storage::describe_read_error(err));
}

[[nodiscard]] capture::CaptureError make_export_error(storage::ExportError err) noexcept {
    switch (err) {
    case storage::ExportError::invalid_argument:
        return make_error(ErrorCode::invalid_args, "invalid export arguments");
    case storage::ExportError::exceeds_max_bytes:
        return make_error(ErrorCode::exceeds_max_bytes,
                          "predicted or actual export output exceeds --max-bytes",
                          "narrow --from/--to or --channels, or increase --max-bytes");
    case storage::ExportError::open_failed:
        return make_error(ErrorCode::io_write, "failed to open export output file");
    case storage::ExportError::write_failed:
        return make_error(ErrorCode::io_write, "failed to write export output file");
    case storage::ExportError::sync_failed:
        return make_error(ErrorCode::io_write, "failed to fsync export output file");
    case storage::ExportError::rename_failed:
        return make_error(ErrorCode::io_write, "failed to rename export temp file to output path");
    case storage::ExportError::read_failed:
        return make_error(ErrorCode::corrupt_input, "failed while streaming samples from .bin");
    case storage::ExportError::interrupted:
        return make_error(ErrorCode::interrupted, "export aborted by signal");
    }
    return make_error(ErrorCode::internal, "unexpected export error");
}

// --in / --out / --format：路径与格式选项；返回 false 表示不属于本组。
[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_export_path_option(std::string_view name, std::string_view value,
                             ParsedExportArgs& parsed) noexcept {
    if (name == "--in") {
        if (value.empty()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "--in must not be empty"));
        }
        parsed.input_bin = value;
        parsed.has_in = true;
        return true;
    }
    if (name == "--out") {
        if (value.empty()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "--out must not be empty"));
        }
        parsed.out_path = value;
        parsed.has_out = true;
        return true;
    }
    if (name == "--format") {
        if (value == "vcd") {
            parsed.format = storage::ExportFormat::vcd;
        } else if (value == "sr") {
            parsed.format = storage::ExportFormat::sr;
        } else {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "--format must be vcd or sr"));
        }
        parsed.has_format = true;
        return true;
    }
    return false;
}

// --channels / --from / --to：通道与窗口选项；返回 false 表示不属于本组。
[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_export_window_option(std::string_view name, std::string_view value,
                               ParsedExportArgs& parsed) noexcept {
    if (name == "--channels") {
        const auto chs = parse_channel_list(value);
        if (!chs.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --channels list"));
        }
        parsed.channels = *chs;
        parsed.has_channels = true;
        return true;
    }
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
        return true;
    }
    return false;
}

// --max-bytes / --log-level：容量与日志选项；未知选项返回错误。
[[nodiscard]] std::expected<void, capture::CaptureError>
apply_export_limit_option(std::string_view name, std::string_view value,
                          ParsedExportArgs& parsed) noexcept {
    if (name == "--max-bytes") {
        const auto cap = parse_capacity_bytes(value);
        if (!cap.has_value() || *cap == 0ULL) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --max-bytes value"));
        }
        parsed.max_bytes = *cap;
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
    std::string msg{"unknown option for export: "};
    msg.append(name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_export_value_option(std::string_view name, std::string_view value,
                          ParsedExportArgs& parsed) noexcept {
    const auto path_res = try_apply_export_path_option(name, value, parsed);
    if (!path_res.has_value()) {
        return std::unexpected(path_res.error());
    }
    if (*path_res) {
        return {};
    }
    const auto window_res = try_apply_export_window_option(name, value, parsed);
    if (!window_res.has_value()) {
        return std::unexpected(window_res.error());
    }
    if (*window_res) {
        return {};
    }
    return apply_export_limit_option(name, value, parsed);
}

// --json / --no-verify 公共旗标；返回 false 表示不属于本组（与 cmd_analyze 同构）。
[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_common_export_flag(std::string_view name, std::optional<std::string_view> inline_val,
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
validate_required_export_args(const ParsedExportArgs& parsed) noexcept {
    if (!parsed.has_in || parsed.input_bin.empty()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--in <bin-path> is required"));
    }
    if (!parsed.has_format) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--format vcd|sr is required"));
    }
    if (!parsed.has_out || parsed.out_path.empty()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--out <path> is required"));
    }
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_export_args(std::span<const std::string_view> args, ParsedExportArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res =
            try_apply_common_export_flag(name, inline_val, parsed.output.json, parsed.no_verify);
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
        if (const auto res = apply_export_value_option(name, *val, parsed); !res.has_value()) {
            return std::unexpected(res.error());
        }
    }
    return validate_required_export_args(parsed);
}

struct ExportChannelSet {
    std::array<std::uint8_t, proto::k_channel_count> ids{};
    std::uint8_t count{0U};

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return std::span<const std::uint8_t>{ids}.first(count);
    }
};

[[nodiscard]] std::expected<ExportChannelSet, capture::CaptureError>
resolve_export_channels(const storage::CaptureMetadata& meta,
                        const ParsedExportArgs& parsed) noexcept {
    ExportChannelSet set{};
    if (parsed.has_channels) {
        for (const std::uint8_t channel : parsed.channels.span()) {
            const auto bit = static_cast<std::uint16_t>(1U << channel);
            if ((meta.enabled_channel_mask & bit) == 0U) {
                return std::unexpected(make_error(
                    ErrorCode::invalid_args,
                    "requested channel is not present in enabled_channels"));
            }
            set.ids.at(set.count) = channel;
            ++set.count;
        }
        return set;
    }
    for (const std::uint8_t channel : meta.enabled_channels_span()) {
        set.ids.at(set.count) = channel;
        ++set.count;
    }
    return set;
}

struct ExportWindow {
    std::uint64_t from_sample{0ULL};
    std::uint64_t to_sample{0ULL};
    std::int64_t from_ns{0}; // 相对触发时刻（trigger_sample_index 为 t=0）
    std::int64_t to_ns{0};
};

[[nodiscard]] std::expected<ExportWindow, capture::CaptureError>
compute_export_window(const storage::CaptureMetadata& meta, const ParsedExportArgs& parsed) noexcept {
    if (meta.period_ns == 0ULL || meta.captured_samples == 0ULL) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "export window is empty"));
    }
    const auto t0 = static_cast<std::int64_t>(meta.trigger_sample_index);
    const std::int64_t lo = -t0; // 采样 0 的偏移
    const std::int64_t hi = static_cast<std::int64_t>(meta.captured_samples - 1ULL) - t0;
    const auto period = static_cast<std::int64_t>(meta.period_ns);
    const std::int64_t ns_limit = std::numeric_limits<std::int64_t>::max() / period;
    if (static_cast<std::uint64_t>(hi) > static_cast<std::uint64_t>(ns_limit)) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "window exceeds representable nanosecond range"));
    }

    std::int64_t from_offset = lo;
    std::int64_t to_offset = hi;
    if (parsed.has_from && parsed.has_to) {
        const auto win = cli::inspect_window_to_offsets(parsed.from_ns, parsed.to_ns, meta.period_ns);
        if (!win.has_value()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "--from must be less than or equal to --to"));
        }
        from_offset = win->from_offset;
        to_offset = win->to_offset;
    } else if (parsed.has_from) {
        from_offset = cli::ceil_div_i64(parsed.from_ns, period);
    } else if (parsed.has_to) {
        to_offset = cli::floor_div_i64(parsed.to_ns, period);
    }

    // 与 inspect 相同的空窗判定：窗口整体落在捕获范围外即为空。
    if ((from_offset > to_offset) || (to_offset < lo) || (from_offset > hi)) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "export window is empty"));
    }
    const std::int64_t clamped_from = std::clamp(from_offset, lo, hi);
    const std::int64_t clamped_to = std::clamp(to_offset, lo, hi);
    return ExportWindow{
        .from_sample = static_cast<std::uint64_t>(t0 + clamped_from),
        .to_sample = static_cast<std::uint64_t>(t0 + clamped_to),
        .from_ns = clamped_from * period,
        .to_ns = clamped_to * period,
    };
}

struct ExportOutput {
    std::string_view input_bin;
    storage::ExportOptions options{};
    storage::ExportResult result{};
    ExportWindow window{};
    std::span<const std::uint8_t> channels;
};

void write_export_json(const OutputConfig& out_cfg, const ExportOutput& out) noexcept {
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "export");
    writer.field_string("input_bin", out.input_bin);
    writer.field_string("format", storage::export_format_name(out.options.format));
    writer.field_string("output", out.options.out_path);
    writer.field_uint("bytes_written", out.result.bytes_written);
    writer.field_uint("exported_samples", out.result.samples_exported);
    writer.field_uint("sample_rate_hz", out.options.sample_rate_hz);
    writer.key("channels");
    writer.begin_array();
    for (const std::uint8_t channel : out.channels) {
        writer.uint_value(channel);
    }
    writer.end_array();
    writer.key("window");
    writer.begin_object();
    writer.field_int("from_ns", out.window.from_ns);
    writer.field_int("to_ns", out.window.to_ns);
    writer.field_uint("from_sample", out.window.from_sample);
    writer.field_uint("to_sample", out.window.to_sample);
    writer.end_object();
    writer.end_object();
    writer.newline();
}

void append_channel_list(std::string& dst, std::span<const std::uint8_t> channels) noexcept {
    std::size_t index = 0U;
    for (const std::uint8_t channel : channels) {
        if (index != 0U) {
            dst.push_back(',');
        }
        append_uint(dst, channel);
        ++index;
    }
}

void write_export_text(const OutputConfig& out_cfg, const ExportOutput& out) noexcept {
    std::string text{"export: in="};
    text.append(out.input_bin);
    text.append(" format=");
    text.append(storage::export_format_name(out.options.format));
    text.append(" out=");
    text.append(out.options.out_path);
    text.append(" bytes=");
    append_uint(text, out.result.bytes_written);
    text.append(" samples=");
    append_uint(text, out.result.samples_exported);
    text.append(" window=[");
    append_uint(text, out.window.from_sample);
    text.append("..");
    append_uint(text, out.window.to_sample);
    text.append("] channels=");
    append_channel_list(text, out.channels);
    text.push_back('\n');
    write_text(text, out_cfg.out);
}

} // namespace

ExitCode run_export_command(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_export_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedExportArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;

    if (const auto parse_res = parse_export_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "export", parse_res.error());
        return parse_res.error().exit_code();
    }

    log_line(parsed.output, LogLevel::info, "export: opening capture input");
    auto input = storage::open_capture_input(parsed.input_bin, !parsed.no_verify);
    if (!input.has_value()) {
        const auto err = make_read_error(input.error());
        emit_error(parsed.output, "export", err);
        return err.exit_code();
    }

    const auto channel_set = resolve_export_channels(input->metadata(), parsed);
    if (!channel_set.has_value()) {
        emit_error(parsed.output, "export", channel_set.error());
        return channel_set.error().exit_code();
    }

    const auto window = compute_export_window(input->metadata(), parsed);
    if (!window.has_value()) {
        emit_error(parsed.output, "export", window.error());
        return window.error().exit_code();
    }

    ExportOutput out{};
    out.input_bin = parsed.input_bin;
    out.window = *window;
    out.channels = channel_set->span();
    out.options = storage::ExportOptions{
        .format = parsed.format,
        .out_path = parsed.out_path,
        .channels = out.channels,
        .from_sample = window->from_sample,
        .sample_count = (window->to_sample - window->from_sample) + 1ULL,
        .sample_rate_hz = input->metadata().sample_rate_hz,
        .period_ns = input->metadata().period_ns,
        .tool_version = ctx.version,
        .max_bytes = parsed.max_bytes,
    };
    const auto result = storage::write_export_file(*input, out.options);
    if (!result.has_value()) {
        const auto err = make_export_error(result.error());
        emit_error(parsed.output, "export", err);
        return err.exit_code();
    }
    out.result = *result;

    if (parsed.output.json) {
        write_export_json(parsed.output, out);
    } else {
        write_export_text(parsed.output, out);
    }
    return ExitCode::ok;
}

} // namespace atk::cli::detail
