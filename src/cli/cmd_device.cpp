#include "capture/capture.hpp"
#include "capture/device_ops.hpp"
#include "cli/app.hpp"
#include "cli/app_internal.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"
#include "cli/parse.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace atk::cli::detail {
namespace {

constexpr std::string_view k_list_help =
    "usage: atk-cli list [--json] [--log-level <error|warn|info|debug>]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --json                        emit a single JSON object on stdout\n"
    "  --log-level <level>           stderr log level: error|warn|info|debug (default: warn)\n";

constexpr std::string_view k_reset_help =
    "usage: atk-cli reset [--device <usb-path>] [--usb-reset] [--json]\n"
    "                     [--log-level <error|warn|info|debug>]\n"
    "\n"
    "options (docs/SPEC.md section 5.2):\n"
    "  --device <usb-path>           USB port path selector\n"
    "  --usb-reset                   also issue USB device reset\n"
    "  --json                        emit a single JSON object on stdout\n"
    "  --log-level <level>           stderr log level: error|warn|info|debug (default: warn)\n";

constexpr std::string_view k_pwm_help =
    "usage: atk-cli pwm --ch <0|1> (--freq <f> --duty <pct> --enable | --disable)\n"
    "                   [--device <usb-path>] [--json] [--log-level <level>]\n"
    "\n"
    "options (docs/SPEC.md sections 4.7 and 5.2):\n"
    "  --ch <0|1>                    PWM channel (required)\n"
    "  --freq <f>                    frequency 1 Hz..20 MHz, SI suffix k|M|G (--enable only)\n"
    "  --duty <pct>                  duty cycle 1.0..99.0% (--enable only)\n"
    "  --enable                      enable PWM output (mutually exclusive with --disable)\n"
    "  --disable                     disable PWM output (mutually exclusive with --enable)\n"
    "  --device <usb-path>           USB port path selector\n"
    "  --json                        emit a single JSON object on stdout\n"
    "  --log-level <level>           stderr log level: error|warn|info|debug (default: warn)\n";

struct ParsedPwmArgs {
    bool has_ch{false};
    std::uint8_t channel{0U};
    bool has_freq{false};
    std::uint64_t freq_hz{0ULL};
    bool has_duty{false};
    std::int64_t duty_micro_pct{0};
    bool enable_flag{false};
    bool disable_flag{false};
    std::string_view device_path;
    OutputConfig output{};
};

void write_list_json(const OutputConfig& out_cfg, std::span<const ListedDevice> devices) noexcept {
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "list");
    writer.key("devices");
    writer.begin_array();
    for (const ListedDevice& dev : devices) {
        writer.begin_object();
        writer.field_string("usb_path", dev.usb_path);
        writer.field_uint("bus", dev.bus);
        writer.field_uint("address", dev.address);
        writer.field_string("usb_serial", dev.usb_serial);
        writer.field_string("model", dev.model);
        writer.field_uint("level", dev.level);
        writer.field_string("mcu_fw", dev.mcu_fw);
        writer.field_string("fpga_fw", dev.fpga_fw);
        writer.field_string("usb", dev.usb_speed);
        writer.field_bool("accessible", dev.accessible);
        if (!dev.accessible && !dev.reason.empty()) {
            writer.field_string("reason", dev.reason);
        }
        writer.end_object();
    }
    writer.end_array();
    writer.end_object();
    writer.newline();
}

void write_list_text(const OutputConfig& out_cfg, std::span<const ListedDevice> devices) noexcept {
    if (devices.empty()) {
        write_text("no devices found\n", out_cfg.out);
        return;
    }
    for (const ListedDevice& dev : devices) {
        std::string line{dev.usb_path};
        line.append(" model=");
        line.append(dev.model);
        line.append(" accessible=");
        line.append(dev.accessible ? "true" : "false");
        if (!dev.accessible && !dev.reason.empty()) {
            line.append(" reason=\"");
            line.append(dev.reason);
            line.append("\"");
        }
        line.append("\n");
        write_text(line, out_cfg.out);
    }
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_pwm_channel(std::string_view value, ParsedPwmArgs& parsed) noexcept {
    if (value == "0") {
        parsed.channel = 0U;
        parsed.has_ch = true;
        return {};
    }
    if (value == "1") {
        parsed.channel = 1U;
        parsed.has_ch = true;
        return {};
    }
    return std::unexpected(make_error(ErrorCode::invalid_args, "--ch must be 0 or 1"));
}

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_pwm_value_option(std::string_view name, std::string_view value,
                       ParsedPwmArgs& parsed) noexcept {
    if (name == "--ch") {
        return parse_pwm_channel(value, parsed);
    }
    if (name == "--freq") {
        const auto freq = parse_si_u64(value);
        if (!freq.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --freq value"));
        }
        parsed.freq_hz = *freq;
        parsed.has_freq = true;
        return {};
    }
    if (name == "--duty") {
        const auto duty = parse_decimal_micro(value, false);
        if (!duty.has_value()) {
            return std::unexpected(make_error(ErrorCode::invalid_args, "invalid --duty value"));
        }
        parsed.duty_micro_pct = *duty;
        parsed.has_duty = true;
        return {};
    }
    if (name == "--device") {
        if (value.empty()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "--device value must not be empty"));
        }
        parsed.device_path = value;
        return {};
    }
    if (name == "--log-level") {
        const auto level = parse_log_level(value);
        if (!level.has_value()) {
            return std::unexpected(level.error());
        }
        parsed.output.log_level = *level;
        return {};
    }
    std::string msg{"unknown option for pwm: "};
    msg.append(name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_pwm_flag(std::string_view name, std::optional<std::string_view> inline_val,
                   ParsedPwmArgs& parsed) noexcept {
    if (name != "--json" && name != "--enable" && name != "--disable") {
        return false;
    }
    const auto flag_ok = reject_flag_value(inline_val, name);
    if (!flag_ok.has_value()) {
        return std::unexpected(flag_ok.error());
    }
    if (name == "--json") {
        parsed.output.json = true;
    } else if (name == "--enable") {
        parsed.enable_flag = true;
    } else {
        parsed.disable_flag = true;
    }
    return true;
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_pwm_args(std::span<const std::string_view> args, ParsedPwmArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res = try_apply_pwm_flag(name, inline_val, parsed);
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
        const auto opt_res = apply_pwm_value_option(name, *val, parsed);
        if (!opt_res.has_value()) {
            return std::unexpected(opt_res.error());
        }
    }
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
validate_pwm_args(const ParsedPwmArgs& parsed) noexcept {
    if (!parsed.has_ch) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "--ch <0|1> is required"));
    }
    if (parsed.enable_flag && parsed.disable_flag) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--enable and --disable are mutually exclusive"));
    }
    if (!parsed.enable_flag && !parsed.disable_flag) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "either --enable or --disable is required"));
    }

    if (parsed.enable_flag) {
        if (!parsed.has_freq || !parsed.has_duty) {
            return std::unexpected(make_error(ErrorCode::invalid_args,
                                              "--freq and --duty are required with --enable"));
        }
        const auto encoded =
            proto::encode_pwm_enable(parsed.channel, parsed.freq_hz, parsed.duty_micro_pct);
        if (!encoded.has_value()) {
            return std::unexpected(make_error(
                ErrorCode::invalid_args,
                "PWM frequency/duty out of range or quantizes to 0% / 100% (SPEC 4.7)",
                "use freq in 1..20M Hz and duty in 1.0..99.0% with non-degenerate quantization"));
        }
        return {};
    }

    if (parsed.has_freq || parsed.has_duty) {
        return std::unexpected(
            make_error(ErrorCode::invalid_args, "--freq and --duty cannot be used with --disable"));
    }
    if (!proto::encode_pwm_disable(parsed.channel).has_value()) {
        return std::unexpected(make_error(ErrorCode::invalid_args, "invalid PWM channel"));
    }
    return {};
}

struct ParsedResetArgs {
    std::string_view device_path;
    bool usb_reset{false};
    OutputConfig output{};
};

[[nodiscard]] std::expected<void, capture::CaptureError>
apply_reset_value_option(std::string_view name, std::string_view value,
                         ParsedResetArgs& parsed) noexcept {
    if (name == "--device") {
        if (value.empty()) {
            return std::unexpected(
                make_error(ErrorCode::invalid_args, "--device value must not be empty"));
        }
        parsed.device_path = value;
        return {};
    }
    const auto level = parse_log_level(value);
    if (!level.has_value()) {
        return std::unexpected(level.error());
    }
    parsed.output.log_level = *level;
    return {};
}

[[nodiscard]] std::expected<bool, capture::CaptureError>
try_apply_reset_flag(std::string_view name, std::optional<std::string_view> inline_val,
                     ParsedResetArgs& parsed) noexcept {
    if (name != "--json" && name != "--usb-reset") {
        return false;
    }
    const auto flag_ok = reject_flag_value(inline_val, name);
    if (!flag_ok.has_value()) {
        return std::unexpected(flag_ok.error());
    }
    if (name == "--json") {
        parsed.output.json = true;
    } else {
        parsed.usb_reset = true;
    }
    return true;
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_reset_args(std::span<const std::string_view> args, ParsedResetArgs& parsed) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);

        const auto flag_res = try_apply_reset_flag(name, inline_val, parsed);
        if (!flag_res.has_value()) {
            return std::unexpected(flag_res.error());
        }
        if (*flag_res) {
            continue;
        }
        if (name != "--device" && name != "--log-level") {
            std::string msg{"unknown argument for reset: "};
            msg.append(token);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }
        const auto val = consume_option_value(args, idx, inline_val, name);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        const auto opt_res = apply_reset_value_option(name, *val, parsed);
        if (!opt_res.has_value()) {
            return std::unexpected(opt_res.error());
        }
    }
    return {};
}

[[nodiscard]] std::expected<void, capture::CaptureError>
parse_list_args(std::span<const std::string_view> args, OutputConfig& out_cfg) noexcept {
    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        const std::string_view token = arg_at(args, idx);
        std::string_view name;
        std::optional<std::string_view> inline_val;
        split_option(token, name, inline_val);
        if (name == "--json") {
            const auto flag_ok = reject_flag_value(inline_val, name);
            if (!flag_ok.has_value()) {
                return std::unexpected(flag_ok.error());
            }
            out_cfg.json = true;
            continue;
        }
        if (name != "--log-level") {
            std::string msg{"unknown argument for list: "};
            msg.append(token);
            return std::unexpected(make_error(ErrorCode::invalid_args, msg));
        }
        const auto val = consume_option_value(args, idx, inline_val, name);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        const auto level = parse_log_level(*val);
        if (!level.has_value()) {
            return std::unexpected(level.error());
        }
        out_cfg.log_level = *level;
    }
    return {};
}


// 已通过 validate_pwm_args 校验的 0x17 载荷及量化后的实际输出（SPEC §4.7）。
struct PwmPlan {
    std::array<std::uint8_t, proto::k_pwm_enable_payload_len> bytes{};
    std::size_t length{0U};
    double actual_freq_hz{0.0};
    double actual_duty_pct{0.0};

    [[nodiscard]] std::span<const std::uint8_t> payload() const noexcept {
        return std::span<const std::uint8_t>{bytes}.first(length);
    }
};

[[nodiscard]] PwmPlan plan_pwm(const ParsedPwmArgs& parsed) noexcept {
    PwmPlan plan{};
    if (parsed.enable_flag) {
        const auto encoded =
            proto::encode_pwm_enable(parsed.channel, parsed.freq_hz, parsed.duty_micro_pct);
        if (!encoded.has_value()) {
            std::abort(); // validate_pwm_args 已保证可编码
        }
        plan.bytes = encoded->payload;
        plan.length = encoded->payload.size();
        plan.actual_freq_hz = encoded->actual_freq_hz;
        plan.actual_duty_pct = encoded->actual_duty_pct;
        return plan;
    }
    const auto encoded = proto::encode_pwm_disable(parsed.channel);
    if (!encoded.has_value()) {
        std::abort();
    }
    std::ranges::copy(*encoded, plan.bytes.begin());
    plan.length = encoded->size();
    return plan;
}

void write_pwm_result(const OutputConfig& out_cfg, const capture::DeviceIdentity& device,
                      const ParsedPwmArgs& parsed, const PwmPlan& plan) noexcept {
    if (!out_cfg.json) {
        std::string line{"pwm"};
        append_uint(line, parsed.channel);
        if (parsed.enable_flag) {
            line.append(" enabled: ");
            append_double(line, plan.actual_freq_hz);
            line.append(" Hz, duty ");
            append_double(line, plan.actual_duty_pct);
            line.append(" %\n");
        } else {
            line.append(" disabled\n");
        }
        write_text(line, out_cfg.out);
        return;
    }
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "pwm");
    write_device_json(writer, device);
    writer.key("pwm");
    writer.begin_object();
    writer.field_uint("ch", parsed.channel);
    writer.field_bool("enabled", parsed.enable_flag);
    if (parsed.enable_flag) {
        writer.field_uint("freq_hz", parsed.freq_hz);
        writer.field_double("actual_freq_hz", plan.actual_freq_hz);
        writer.field_double("actual_duty_pct", plan.actual_duty_pct);
    }
    writer.end_object();
    writer.end_object();
    writer.newline();
}

void write_reset_result(const OutputConfig& out_cfg, const capture::DeviceIdentity& device,
                        bool usb_reset) noexcept {
    if (!out_cfg.json) {
        std::string line{"reset done: "};
        line.append(device.usb_path_view());
        line.append(usb_reset ? " (with USB reset)\n" : "\n");
        write_text(line, out_cfg.out);
        return;
    }
    JsonWriter writer{out_cfg.out};
    writer.begin_object();
    writer.field_string("schema_version", "1.0");
    writer.field_bool("ok", true);
    writer.field_string("command", "reset");
    write_device_json(writer, device);
    writer.field_bool("usb_reset", usb_reset);
    writer.end_object();
    writer.newline();
}

} // namespace

ExitCode run_list_command(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_list_help, ctx.out);
        return ExitCode::ok;
    }

    OutputConfig out_cfg{
        .json = has_json,
        .log_level = LogLevel::warn,
        .out = ctx.out,
        .err = ctx.err,
    };

    if (const auto parse_res = parse_list_args(args, out_cfg); !parse_res.has_value()) {
        emit_error(out_cfg, "list", parse_res.error());
        return parse_res.error().exit_code();
    }

    log_line(out_cfg, LogLevel::info, "list: enumerating devices");
    const auto devices = ctx.factory->list_devices();
    if (!devices.has_value()) {
        emit_error(out_cfg, "list", devices.error());
        return devices.error().exit_code();
    }

    if (out_cfg.json) {
        write_list_json(out_cfg, *devices);
    } else {
        write_list_text(out_cfg, *devices);
    }
    return ExitCode::ok;
}

ExitCode run_reset_command(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_reset_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedResetArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;

    if (const auto parse_res = parse_reset_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "reset", parse_res.error());
        return parse_res.error().exit_code();
    }

    log_line(parsed.output, LogLevel::info, "reset: opening USB device");
    const auto session = ctx.factory->open_usb(parsed.device_path);
    if (!session.has_value()) {
        emit_error(parsed.output, "reset", session.error());
        return session.error().exit_code();
    }

    const auto identity =
        capture::reset_device(*session->transport, *session->clock, parsed.usb_reset);
    if (!identity.has_value()) {
        emit_error(parsed.output, "reset", identity.error());
        return identity.error().exit_code();
    }
    write_reset_result(parsed.output, *identity, parsed.usb_reset);
    return ExitCode::ok;
}

ExitCode run_pwm_command(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    scan_common_flags(args, has_json, has_help);
    if (has_help) {
        write_text(k_pwm_help, ctx.out);
        return ExitCode::ok;
    }

    ParsedPwmArgs parsed{};
    parsed.output.json = has_json;
    parsed.output.out = ctx.out;
    parsed.output.err = ctx.err;

    if (const auto parse_res = parse_pwm_args(args, parsed); !parse_res.has_value()) {
        emit_error(parsed.output, "pwm", parse_res.error());
        return parse_res.error().exit_code();
    }
    if (const auto val_res = validate_pwm_args(parsed); !val_res.has_value()) {
        emit_error(parsed.output, "pwm", val_res.error());
        return val_res.error().exit_code();
    }

    log_line(parsed.output, LogLevel::info, "pwm: opening USB device");
    const auto session = ctx.factory->open_usb(parsed.device_path);
    if (!session.has_value()) {
        emit_error(parsed.output, "pwm", session.error());
        return session.error().exit_code();
    }

    const PwmPlan plan = plan_pwm(parsed);
    const auto identity = capture::apply_pwm(*session->transport, *session->clock, plan.payload());
    if (!identity.has_value()) {
        emit_error(parsed.output, "pwm", identity.error());
        return identity.error().exit_code();
    }
    write_pwm_result(parsed.output, *identity, parsed, plan);
    return ExitCode::ok;
}

} // namespace atk::cli::detail
