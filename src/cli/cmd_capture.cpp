#include "analyze/analyze.hpp"
#include "capture/capture.hpp"
#include "cli/app.hpp"
#include "cli/app_internal.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"
#include "cli/parse.hpp"
#include "core/sys_posix.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "storage/capture_reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace atk::cli::detail {
namespace {

constexpr std::string_view k_capture_help =
    "usage: atk-cli capture --out <bin-path> --rate <hz> (--samples <n> | --duration <t>)\n"
    "                       [options]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --out <bin-path>              output .bin path (also writes <bin-path>.meta.json)\n"
    "  --mode buffer|stream          capture mode (default: buffer)\n"
    "  --rate <hz>                   sample rate with optional SI suffix k|M|G (required)\n"
    "  --samples <n>                 samples per channel (mutually exclusive with --duration)\n"
    "  --duration <t>                capture duration ns|us|ms|s (mutually exclusive with "
    "--samples)\n"
    "  --channels <list>             channel list 0..15, e.g. 0-3,8 (default: 0-15)\n"
    "  --threshold <V>               logic threshold in volts -5.0..5.0 (default: 1.6)\n"
    "  --trigger none|<ch>:<cond>..  trigger spec: rising|falling|either|high|low (default: none)\n"
    "  --pre-trigger <pct>           pre-trigger percentage 1..90, buffer only (default: 10)\n"
    "  --rle auto|on|off             RLE compression mode (default: auto)\n"
    "  --timeout-ms <ms>             trigger/read timeout in milliseconds (default: 5000)\n"
    "  --max-bytes <n>               max disk & RAM budget, SI or KiB/MiB/GiB (default: 256MiB)\n"
    "  --summary                     include per-channel timing summary in output\n"
    "  --device <usb-path>           USB port path selector\n"
    "  --replay <file.frames>        offline replay fixture (non-default; Gate 1 testing)\n"
    "  --json                        emit a single JSON object on stdout\n"
    "  --log-level <level>           stderr log level: error|warn|info|debug (default: warn)\n";

struct ParsedCaptureArgs {
    capture::CaptureRequest request{};
    ChannelList channels{};
    bool has_out{false};
    bool has_rate{false};
    bool has_samples{false};
    bool has_duration{false};
    bool summary{false};
    std::int64_t duration_ns{0};
    std::string_view trigger_text{"none"};
    std::string_view device_path;
    std::string_view replay_path;
    OutputConfig output{};
};

[[nodiscard]] std::expected<std::uint64_t, capture::CaptureError>
parse_strict_uint(std::string_view text, std::string_view opt_name) noexcept {
    if (text.empty()) {
        std::string msg{"empty value for "};
        msg.append(opt_name);
        return std::unexpected(make_error(ErrorCode::invalid_args, msg));
    }
    std::uint64_t acc = 0ULL;
    constexpr std::uint64_t k_max = std::numeric_limits<std::uint64_t>::max();
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            std::string msg{"invalid integer for "};
            msg.append(opt_name);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (acc > (k_max - digit) / 10ULL) {
            std::string msg{"integer overflow for "};
            msg.append(opt_name);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }
        acc = (acc * 10ULL) + digit;
    }
    return acc;
}

[[nodiscard]] std::expected<proto::TriggerCondition, capture::CaptureError>
parse_trigger_condition(std::string_view text) noexcept {
    if (text == "rising") {
        return proto::TriggerCondition::rising;
    }
    if (text == "falling") {
        return proto::TriggerCondition::falling;
    }
    if (text == "either") {
        return proto::TriggerCondition::either;
    }
    if (text == "high") {
        return proto::TriggerCondition::high;
    }
    if (text == "low") {
        return proto::TriggerCondition::low;
    }
    return std::unexpected(
        make_error(ErrorCode::invalid_args,
                   "invalid trigger condition; expected rising|falling|either|high|low"));
}

[[nodiscard]] std::expected<proto::TriggerTerm, capture::CaptureError>
parse_trigger_term(std::string_view token) noexcept {
    const std::size_t colon = token.find(':');
    if (colon == std::string_view::npos || colon == 0U || (colon + 1U) >= token.size()) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "trigger term must have form <ch>:<cond>"));
    }
    const std::string_view ch_str = token.substr(0U, colon);
    const std::string_view cond_str = token.substr(colon + 1U);
    if (cond_str.contains(':')) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "trigger term must have form <ch>:<cond>"));
    }

    const auto ch_val = parse_strict_uint(ch_str, "--trigger");
    if (!ch_val.has_value()) {
        return std::unexpected(ch_val.error());
    }
    if (*ch_val >= proto::k_channel_count) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "trigger channel must be within 0..15"));
    }
    const auto cond = parse_trigger_condition(cond_str);
    if (!cond.has_value()) {
        return std::unexpected(cond.error());
    }
    return proto::TriggerTerm{
        .channel = static_cast<std::uint8_t>(*ch_val),
        .condition = *cond,
    };
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_trigger_spec(std::string_view text, capture::CaptureRequest& request) noexcept {
    if (text.empty()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--trigger must not be empty"));
    }
    if (text == "none") {
        request.immediate_trigger = true;
        request.trigger_term_count = 0U;
        return {};
    }

    request.immediate_trigger = false;
    request.trigger_term_count = 0U;
    std::size_t pos = 0U;
    for (std::size_t iter = 0U; iter <= text.size(); ++iter) {
        const std::size_t comma = text.find(',', pos);
        const std::string_view token =
            (comma == std::string_view::npos) ? text.substr(pos) : text.substr(pos, comma - pos);
        const auto term = parse_trigger_term(token);
        if (!term.has_value()) {
            return std::unexpected(term.error());
        }
        if (request.trigger_term_count >= request.trigger_terms.size()) {
            return std::unexpected(
                make_error(ErrorCode::unsupported_trigger, "too many trigger terms"));
        }
        request.trigger_terms.at(request.trigger_term_count) = *term;
        ++request.trigger_term_count;
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1U;
    }
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_mode_and_rle(std::string_view name, std::string_view value,
                   capture::CaptureRequest& request) noexcept {
    if (name == "--mode") {
        if (value == "buffer") {
            request.mode = proto::CaptureMode::buffer;
            return {};
        }
        if (value == "stream") {
            request.mode = proto::CaptureMode::stream;
            return {};
        }
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--mode must be buffer or stream"));
    }

    if (value == "auto") {
        request.rle_mode = capture::RleMode::auto_select;
        return {};
    }
    if (value == "on") {
        request.rle_mode = capture::RleMode::on;
        return {};
    }
    if (value == "off") {
        request.rle_mode = capture::RleMode::off;
        return {};
    }
    return std::unexpected(make_error(ErrorCode::invalid_args, "--rle must be auto, on, or off"));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_numeric_capture_option(std::string_view name, std::string_view value,
                             ParsedCaptureArgs& parsed) noexcept {
    if (name == "--rate") {
        const auto rate = parse_si_u64(value);
        if (!rate.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --rate value"));
        }
        parsed.request.sample_rate_hz = *rate;
        parsed.has_rate = true;
        return {};
    }
    if (name == "--samples") {
        const auto samples = parse_si_u64(value);
        if (!samples.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --samples value"));
        }
        parsed.request.samples = *samples;
        parsed.has_samples = true;
        return {};
    }
    if (name == "--duration") {
        const auto dur = parse_time_ns(value, false);
        if (!dur.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --duration value"));
        }
        parsed.duration_ns = *dur;
        parsed.has_duration = true;
        return {};
    }
    if (name == "--threshold") {
        const auto thresh = parse_decimal_micro(value, true);
        if (!thresh.has_value()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "invalid --threshold value"));
        }
        parsed.request.threshold_uv = *thresh;
        return {};
    }
    if (name == "--max-bytes") {
        const auto bytes = parse_capacity_bytes(value);
        if (!bytes.has_value()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "invalid --max-bytes value"));
        }
        parsed.request.max_bytes = *bytes;
        return {};
    }
    return std::unexpected(make_error(ErrorCode::internal, "unexpected numeric option"));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_timing_capture_option(std::string_view name, std::string_view value,
                            ParsedCaptureArgs& parsed) noexcept {
    if (name == "--pre-trigger") {
        const auto pct = parse_strict_uint(value, "--pre-trigger");
        if (!pct.has_value()) {
            return std::unexpected(pct.error());
        }
        parsed.request.pre_trigger_specified = true;
        if (*pct > std::numeric_limits<std::uint8_t>::max()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "--pre-trigger must be within 1..90"));
        }
        parsed.request.pre_trigger_pct = static_cast<std::uint8_t>(*pct);
        return {};
    }
    if (name == "--stream-host-stall-ms") {
        // 隐藏选项（Gate 3 C2，SPEC §5.2/§7.2）：不出现在 --help 中；仅与 --mode
        // stream 组合，其余组合退出 2（capture.cpp validate_mode_and_depth）。
        const auto ms = parse_strict_uint(value, "--stream-host-stall-ms");
        if (!ms.has_value()) {
            return std::unexpected(ms.error());
        }
        if (*ms == 0ULL || *ms > std::numeric_limits<std::uint32_t>::max()) {
            return std::unexpected(make_error(ErrorCode::invalid_args,
                                              "--stream-host-stall-ms must be a positive 32-bit int"));
        }
        parsed.request.stream_host_stall_ms = static_cast<std::uint32_t>(*ms);
        return {};
    }
    const auto timeout = parse_strict_uint(value, "--timeout-ms");
    if (!timeout.has_value()) {
        return std::unexpected(timeout.error());
    }
    if (*timeout == 0ULL || *timeout > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--timeout-ms must be a positive 32-bit int"));
    }
    parsed.request.timeout_ms = static_cast<std::uint32_t>(*timeout);
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_channel_or_trigger_option(std::string_view name, std::string_view value,
                                ParsedCaptureArgs& parsed) noexcept {
    if (name == "--channels") {
        const auto channels = parse_channel_list(value);
        if (!channels.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --channels list"));
        }
        parsed.channels = *channels;
        parsed.request.enabled_channel_mask = channels->mask;
        return {};
    }
    const auto trig_res = parse_trigger_spec(value, parsed.request);
    if (!trig_res.has_value()) {
        return std::unexpected(trig_res.error());
    }
    parsed.trigger_text = value;
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_path_capture_option(std::string_view name, std::string_view value,
                          ParsedCaptureArgs& parsed) noexcept {
    if (value.empty()) {
        std::string msg{"empty value for "};
        msg.append(name);
        return std::unexpected(make_error(ErrorCode::invalid_args, msg));
    }
    if (name == "--out") {
        parsed.request.output_bin_path = value;
        parsed.has_out = true;
        return {};
    }
    if (name == "--device") {
        parsed.device_path = value;
        return {};
    }
    if (name == "--replay") {
        parsed.replay_path = value;
        return {};
    }
    return std::unexpected(make_error(ErrorCode::internal, "unexpected path option"));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
dispatch_capture_option(std::string_view name, std::string_view value,
                        ParsedCaptureArgs& parsed) noexcept {
    if (name == "--out" || name == "--device" || name == "--replay") {
        return parse_path_capture_option(name, value, parsed);
    }
    if (name == "--mode" || name == "--rle") {
        return parse_mode_and_rle(name, value, parsed.request);
    }
    if (name == "--rate" || name == "--samples" || name == "--duration" || name == "--threshold" ||
        name == "--max-bytes") {
        return parse_numeric_capture_option(name, value, parsed);
    }
    if (name == "--pre-trigger" || name == "--timeout-ms" || name == "--stream-host-stall-ms") {
        return parse_timing_capture_option(name, value, parsed);
    }
    if (name == "--channels" || name == "--trigger") {
        return parse_channel_or_trigger_option(name, value, parsed);
    }
    if (name == "--log-level") {
        const auto level = parse_log_level(value);
        if (!level.has_value()) {
            return std::unexpected(level.error());
        }
        parsed.output.log_level = *level;
        return {};
    }
    std::string msg{"unknown option for capture: "};
    msg.append(name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_capture_flag(std::string_view name, std::optional<std::string_view> inline_val,
                       ParsedCaptureArgs& parsed) noexcept {
    // 隐藏选项（Gate 3 C2，SPEC §5.2/§7.2）：跳过 Stream 带宽校验以触发设备侧溢出上报。
    // 仅限 --mode stream；不出现在 --help 中，默认关闭，常规路径校验行为不变。
    if (name == "--allow-stream-bandwidth-oversubscribe") {
        if (const auto flag_ok = reject_flag_value(inline_val, name); !flag_ok.has_value()) {
            return std::unexpected(flag_ok.error());
        }
        parsed.request.stream_bandwidth_oversubscribe = true;
        return true;
    }
    if (name != "--json" && name != "--summary") {
        return false;
    }
    if (const auto flag_ok = reject_flag_value(inline_val, name); !flag_ok.has_value()) {
        return std::unexpected(flag_ok.error());
    }
    if (name == "--json") {
        parsed.output.json = true;
    } else {
        parsed.summary = true;
    }
    return true;
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_all_capture_args(std::span<const std::string_view> args, ParsedCaptureArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res = try_apply_capture_flag(name, inline_val, parsed);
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
        const auto opt_res = dispatch_capture_option(name, *val, parsed);
        if (!opt_res.has_value()) {
            return std::unexpected(opt_res.error());
        }
    }
    return {};
}

[[nodiscard]] std::string format_available_rates_hint(proto::CaptureMode mode,
                                                      std::uint8_t channel_count) noexcept {
    const auto avail = proto::available_sample_rates(mode, channel_count);
    std::string hint{"available rates (Hz): "};
    for (std::size_t idx = 0U; idx < avail.count; ++idx) {
        if (idx > 0U) {
            hint.append(", ");
        }
        append_uint(hint, avail.rates_hz.at(idx));
    }
    return hint;
}

// 调试输出用：把待下发的指令载荷以空格分隔的十六进制字节回显到 stderr 日志。
[[nodiscard]] std::string hex_frame_line(std::string_view label,
                                         std::span<const std::uint8_t> payload) noexcept {
    static constexpr std::array<char, 17U> k_hex_digits = {
        '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f', '\0',
    };
    std::string line{label};
    line.append(":");
    for (const std::uint8_t byte : payload) {
        const auto hi = static_cast<std::size_t>(byte >> 4U);
        const auto lo = static_cast<std::size_t>(byte & 0x0FU);
        line.push_back(' ');
        line.push_back(k_hex_digits.at(hi));
        line.push_back(k_hex_digits.at(lo));
    }
    return line;
}

[[nodiscard]] std::expected<void, capture::CaptureError>
finalize_required_capture_fields(ParsedCaptureArgs& parsed) noexcept {
    if (!parsed.has_out || parsed.request.output_bin_path.empty()) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--out <bin-path> is required for capture"));
    }
    if (!parsed.has_rate) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--rate <hz> is required for capture"));
    }
    if (parsed.has_samples && parsed.has_duration) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--samples and --duration are mutually exclusive"));
    }
    if (!parsed.has_samples && !parsed.has_duration) {
        return std::unexpected(make_error(ErrorCode::invalid_args,
                                          "either --samples or --duration must be specified"));
    }

    if (parsed.has_duration) {
        const auto rate_info = proto::lookup_sample_rate(
            parsed.request.sample_rate_hz, parsed.request.mode, parsed.channels.count,
            parsed.request.stream_bandwidth_oversubscribe);
        if (!rate_info.has_value()) {
            const std::string hint =
                format_available_rates_hint(parsed.request.mode, parsed.channels.count);
            return std::unexpected(make_error(ErrorCode::unsupported_rate,
                                              "sample rate not supported for mode/channels", hint));
        }
        const auto samples = duration_ns_to_samples(parsed.duration_ns, rate_info->period_ns);
        if (!samples.has_value()) {
            return std::unexpected(make_error(
                ErrorCode::invalid_args, "--duration must be evenly divisible by sample period"));
        }
        parsed.request.samples = *samples;
    }
    return {};
}

void write_capture_json(const OutputConfig& out_cfg, const capture::ValidatedCaptureConfig& config,
                        const capture::CaptureResult& result, std::string_view trigger_text,
                        const analyze::StatsResult* summary) noexcept {
    const std::string meta_path = std::string{config.output_bin_path} + ".meta.json";
    const double threshold_v = static_cast<double>(config.threshold_uv) /
                               static_cast<double>(proto::k_decimal_micro_scale);
    const std::uint64_t pre_pct =
        (config.mode == proto::CaptureMode::buffer) ? config.pre_trigger_pct : 0ULL;

    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "capture");

    write_device_json(writer, result.device);

    writer.key("config");
    writer.begin_object();
    writer.field_string("mode", (config.mode == proto::CaptureMode::buffer) ? "buffer" : "stream");
    writer.field_uint("sample_rate_hz", config.sample_rate_hz);
    writer.field_uint("requested_samples", config.samples);
    writer.key("channels");
    writer.begin_array();
    for (const std::uint8_t ch_id : config.enabled_channels_span()) {
        writer.uint_value(ch_id);
    }
    writer.end_array();
    writer.field_double("threshold_v", threshold_v);
    writer.field_double("actual_threshold_v", result.actual_threshold_v);
    writer.field_string("trigger", trigger_text);
    writer.field_uint("pre_trigger_pct", pre_pct);
    writer.field_bool("rle_enabled", result.rle_enabled);
    writer.end_object();

    writer.key("result");
    writer.begin_object();
    writer.field_bool("triggered", result.triggered);
    writer.field_uint("trigger_sample_index", result.trigger_sample_index);
    // SPEC §4.5（DL16_PROTOCOL.md §12.1 冻结）：--trigger 非 none 即硬件触发采集。
    if (!config.immediate_trigger) {
        writer.field_string("trigger_source", "hardware");
    }
    writer.field_uint("captured_samples", result.captured_samples);
    writer.field_bool("overflow", result.overflow);
    writer.field_uint("elapsed_ms", result.elapsed_ms);
    writer.field_string("output_bin", config.output_bin_path);
    writer.field_string("output_meta", meta_path);
    writer.end_object();

    if (summary != nullptr) {
        write_channel_stats_map_json(writer, "summary", summary->channels);
    }

    writer.end_object();
    writer.newline();
}

void write_capture_text(const OutputConfig& out_cfg, const capture::ValidatedCaptureConfig& config,
                        const capture::CaptureResult& result,
                        const analyze::StatsResult* summary) noexcept {
    std::string line{"capture ok: mode="};
    line.append((config.mode == proto::CaptureMode::buffer) ? "buffer" : "stream");
    line.append(" rate=");
    append_uint(line, config.sample_rate_hz);
    line.append(" samples=");
    append_uint(line, result.captured_samples);
    line.append(" triggered=");
    line.append(result.triggered ? "true" : "false");
    line.append(" trigger_index=");
    append_uint(line, result.trigger_sample_index);
    line.append(" overflow=");
    line.append(result.overflow ? "true" : "false");
    line.append(" out=");
    line.append(config.output_bin_path);
    line.append("\n");
    write_text(line, out_cfg.out);
    if (summary != nullptr) {
        write_channel_stats_text(out_cfg, summary->channels);
    }
}

[[nodiscard]] std::expected<analyze::StatsResult, capture::CaptureError>
compute_capture_summary(const capture::ValidatedCaptureConfig& validated) noexcept {
    auto input = storage::open_capture_input(validated.output_bin_path, false);
    if (!input.has_value()) {
        return std::unexpected(
            make_error(ErrorCode::corrupt_input, storage::describe_read_error(input.error())));
    }
    auto stats = analyze::compute_stats(*input, validated.enabled_channels_span(),
                                        analyze::k_default_glitch_max_samples);
    if (!stats.has_value()) {
        return std::unexpected(
            make_error(ErrorCode::internal, "failed to compute --summary statistics"));
    }
    return std::move(*stats);
}

[[nodiscard]] ExitCode execute_validated_capture(const ParsedCaptureArgs& parsed,
                                                 const capture::ValidatedCaptureConfig& validated,
                                                 const CliContext& ctx) noexcept {
    std::string dbg_msg{"capture: validated mode="};
    dbg_msg.append((validated.mode == proto::CaptureMode::buffer) ? "buffer" : "stream");
    dbg_msg.append(" rate=");
    append_uint(dbg_msg, validated.sample_rate_hz);
    dbg_msg.append(" samples=");
    append_uint(dbg_msg, validated.samples);
    log_line(parsed.output, LogLevel::debug, dbg_msg);
    // V12 证据：--log-level debug 下回显将下发的 0x11 / 0x12 载荷字节
    // （run_capture 使用同一 validated 配置下发，载荷逐字节一致）。
    log_line(parsed.output, LogLevel::debug,
             hex_frame_line("0x11 payload", validated.config_payload));
    log_line(parsed.output, LogLevel::debug,
             hex_frame_line("0x12 payload", validated.trigger_payload));

    if (ctx.install_signal_handlers) {
        static_cast<void>(core::install_interrupt_handlers());
    }

    auto session = [&] noexcept {
        if (!parsed.replay_path.empty()) {
            log_line(parsed.output, LogLevel::info, "capture: using offline replay transport");
            return ctx.factory->open_replay(parsed.replay_path);
        }
        log_line(parsed.output, LogLevel::info, "capture: opening USB transport");
        return ctx.factory->open_usb(parsed.device_path);
    }();
    if (!session.has_value()) {
        emit_error(parsed.output, "capture", session.error());
        return session.error().exit_code();
    }

    const auto cap_res = capture::run_capture(parsed.request, *session->transport, *session->clock);
    if (!cap_res.has_value()) {
        emit_error(parsed.output, "capture", cap_res.error());
        return cap_res.error().exit_code();
    }

    std::optional<analyze::StatsResult> summary_stats;
    if (parsed.summary) {
        auto sum_res = compute_capture_summary(validated);
        if (!sum_res.has_value()) {
            emit_error(parsed.output, "capture", sum_res.error());
            return sum_res.error().exit_code();
        }
        summary_stats = std::move(*sum_res);
    }

    log_line(parsed.output, LogLevel::info, "capture: completed");
    const analyze::StatsResult* summary_ptr =
        summary_stats.has_value() ? &(*summary_stats) : nullptr;
    if (parsed.output.json) {
        write_capture_json(parsed.output, validated, *cap_res, parsed.trigger_text, summary_ptr);
    } else {
        write_capture_text(parsed.output, validated, *cap_res, summary_ptr);
    }
    return ExitCode::ok;
}

} // namespace

ExitCode run_capture_command(std::span<const std::string_view> args,
                             const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_capture_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedCaptureArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;
    parsed.channels = parse_channel_list("0-15").value();
    parsed.request.enabled_channel_mask = parsed.channels.mask;
    parsed.request.atk_cli_version = ctx.version;

    if (const auto parse_res = parse_all_capture_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "capture", parse_res.error());
        return parse_res.error().exit_code();
    }
    if (const auto req_res = finalize_required_capture_fields(parsed); !req_res.has_value()) {
        emit_error(parsed.output, "capture", req_res.error());
        return req_res.error().exit_code();
    }

    // 预校验（SPEC §5.2、准则 8）：在创建或打开任何 Transport 之前完成。
    const auto validated = capture::validate_capture_request(parsed.request);
    if (!validated.has_value()) {
        emit_error(parsed.output, "capture", validated.error());
        return validated.error().exit_code();
    }

    return execute_validated_capture(parsed, *validated, ctx);
}

} // namespace atk::cli::detail
