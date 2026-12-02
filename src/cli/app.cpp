#include "cli/app.hpp"

#include "capture/capture.hpp"
#include "cli/app_internal.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"
#include "hal/clock.hpp"
#include "hal/replay_transport.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace atk::cli {
namespace {

constexpr std::string_view k_global_usage =
    "usage: atk-cli <command> [options]\n"
    "\n"
    "commands (docs/SPEC.md section 5.2):\n"
    "  list       enumerate connected ATK-DL16 devices\n"
    "  reset      stop capture, disable PWM, and reset FPGA state\n"
    "  pwm        configure onboard PWM0 / PWM1 output\n"
    "  capture    capture digital channels to .bin + .meta.json\n"
    "  stats      compute channel timing statistics (coming in R4)\n"
    "  inspect    inspect edges in a time window (coming in R4)\n"
    "  export     export capture to VCD or sigrok .sr (deferred to Gate 3)\n"
    "\n"
    "global options:\n"
    "  -h, --help      show this message (or '<command> --help')\n"
    "  --version       show version\n"
    "\n"
    "common command options:\n"
    "  --json                             emit a single JSON object on stdout\n"
    "  --log-level <error|warn|info|debug>  stderr log verbosity (default: warn)\n";

constexpr std::string_view k_export_help =
    "usage: atk-cli export --in <bin-path> --format vcd|sr --out <path> [options]\n"
    "\n"
    "note: export is deferred to Gate 3 (docs/SPEC.md section 8).\n";

constexpr std::string_view k_stats_help =
    "usage: atk-cli stats --in <bin-path> [--channels <list>] [--glitch-max-samples <n>]\n"
    "                     [--no-verify] [--json] [--log-level <level>]\n"
    "\n"
    "note: stats is not yet implemented in this build.\n";

constexpr std::string_view k_inspect_help =
    "usage: atk-cli inspect --in <bin-path> --from <t> --to <t> [--channels <list>]\n"
    "                       [--limit <n>] [--no-verify] [--json] [--log-level <level>]\n"
    "\n"
    "note: inspect is not yet implemented in this build.\n";

[[nodiscard]] std::string_view log_level_tag(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::error:
        return "[error] ";
    case LogLevel::warn:
        return "[warn] ";
    case LogLevel::info:
        return "[info] ";
    case LogLevel::debug:
        return "[debug] ";
    }
    return "[log] ";
}

[[nodiscard]] CliContext resolve_context(const CliContext& ctx,
                                         DefaultTransportFactory& fallback_factory) noexcept {
    CliContext resolved = ctx;
    if (resolved.factory == nullptr) {
        resolved.factory = &fallback_factory;
    }
    if (resolved.out == nullptr) {
        resolved.out = stdout;
    }
    if (resolved.err == nullptr) {
        resolved.err = stderr;
    }
    return resolved;
}

[[nodiscard]] ExitCode run_deferred_command(std::string_view command, std::string_view reason,
                                            std::string_view help_text,
                                            std::span<const std::string_view> args,
                                            const CliContext& ctx) noexcept {
    bool has_json = false;
    bool has_help = false;
    detail::scan_common_flags(args, has_json, has_help);
    if (has_help) {
        detail::write_text(help_text, ctx.out);
        return ExitCode::ok;
    }

    detail::OutputConfig out_cfg{
        .json = has_json,
        .log_level = LogLevel::warn,
        .out = ctx.out,
        .err = ctx.err,
    };

    for (std::size_t idx = 0U; idx < args.size(); ++idx) {
        std::string_view name;
        std::optional<std::string_view> inline_val;
        detail::split_option(detail::arg_at(args, idx), name, inline_val);
        if (name == "--log-level") {
            const auto val = detail::consume_option_value(args, idx, inline_val, name);
            if (!val.has_value()) {
                detail::emit_error(out_cfg, command, val.error());
                return ExitCode::invalid_args;
            }
            const auto parsed = detail::parse_log_level(*val);
            if (!parsed.has_value()) {
                detail::emit_error(out_cfg, command, parsed.error());
                return ExitCode::invalid_args;
            }
            out_cfg.log_level = *parsed;
        }
    }

    const auto err = detail::make_error(ErrorCode::invalid_args, reason,
                                        "see docs/SPEC.md section 8 for gate schedule");
    detail::emit_error(out_cfg, command, err);
    return ExitCode::invalid_args;
}

} // namespace

namespace detail {

void write_text(std::string_view text, std::FILE* stream) noexcept {
    if (stream == nullptr || text.empty()) {
        return;
    }
    static_cast<void>(std::fwrite(text.data(), 1U, text.size(), stream));
}

capture::CaptureError make_error(ErrorCode code, std::string_view message,
                                 std::string_view hint) noexcept {
    capture::CaptureError err{};
    err.code = code;
    const std::size_t msg_len = std::min(message.size(), err.message.size());
    std::ranges::copy(message.substr(0U, msg_len), err.message.begin());
    err.message_len = msg_len;

    const std::string_view eff_hint = hint.empty() ? default_error_hint(code) : hint;
    const std::size_t hint_len = std::min(eff_hint.size(), err.hint.size());
    std::ranges::copy(eff_hint.substr(0U, hint_len), err.hint.begin());
    err.hint_len = hint_len;
    return err;
}

void log_line(const OutputConfig& cfg, LogLevel level, std::string_view message) noexcept {
    if (static_cast<unsigned>(level) > static_cast<unsigned>(cfg.log_level)) {
        return;
    }
    write_text(log_level_tag(level), cfg.err);
    write_text(message, cfg.err);
    write_text("\n", cfg.err);
}

void emit_error(const OutputConfig& cfg, std::string_view command,
                const capture::CaptureError& error) noexcept {
    const std::string_view code_str = error_code_string(error.code);
    if (cfg.json) {
        JsonWriter writer{cfg.out};
        writer.begin_object();
        writer.field_string("schema_version", "1.0");
        writer.field_bool("ok", false);
        writer.field_string("command", command);
        writer.key("error");
        writer.begin_object();
        writer.field_string("code", code_str);
        writer.field_string("message", error.message_view());
        writer.field_bool("retryable", error_is_retryable(error.code));
        writer.field_string("hint", error.hint_view());
        writer.end_object();
        writer.end_object();
        writer.newline();

        std::string log_msg;
        log_msg.append(code_str);
        log_msg.append(": ");
        log_msg.append(error.message_view());
        log_line(cfg, LogLevel::error, log_msg);
        return;
    }

    write_text("error[", cfg.err);
    write_text(code_str, cfg.err);
    write_text("]: ", cfg.err);
    write_text(error.message_view(), cfg.err);
    write_text("\n", cfg.err);
    if (!error.hint_view().empty()) {
        write_text("hint: ", cfg.err);
        write_text(error.hint_view(), cfg.err);
        write_text("\n", cfg.err);
    }
}

std::expected<LogLevel, capture::CaptureError> parse_log_level(std::string_view value) noexcept {
    if (value == "error") {
        return LogLevel::error;
    }
    if (value == "warn") {
        return LogLevel::warn;
    }
    if (value == "info") {
        return LogLevel::info;
    }
    if (value == "debug") {
        return LogLevel::debug;
    }
    return std::unexpected(
        make_error(ErrorCode::invalid_args, "--log-level must be one of error|warn|info|debug"));
}

void scan_common_flags(std::span<const std::string_view> args, bool& has_json,
                       bool& has_help) noexcept {
    has_json = false;
    has_help = false;
    for (const std::string_view arg : args) {
        if (arg == "--json") {
            has_json = true;
        } else if (arg == "--help" || arg == "-h") {
            has_help = true;
        }
    }
}

void split_option(std::string_view arg, std::string_view& name,
                  std::optional<std::string_view>& inline_val) noexcept {
    const std::size_t eq_pos = arg.find('=');
    if (eq_pos == std::string_view::npos) {
        name = arg;
        inline_val = std::nullopt;
        return;
    }
    name = arg.substr(0U, eq_pos);
    inline_val = arg.substr(eq_pos + 1U);
}

std::expected<std::string_view, capture::CaptureError>
consume_option_value(std::span<const std::string_view> args, std::size_t& idx,
                     std::optional<std::string_view> inline_val,
                     std::string_view opt_name) noexcept {
    if (inline_val.has_value()) {
        return *inline_val;
    }
    if ((idx + 1U) >= args.size()) {
        std::string msg{"missing value for option "};
        msg.append(opt_name);
        return std::unexpected(make_error(ErrorCode::invalid_args, msg));
    }
    ++idx;
    return arg_at(args, idx);
}

std::expected<void, capture::CaptureError>
reject_flag_value(std::optional<std::string_view> inline_val, std::string_view opt_name) noexcept {
    if (!inline_val.has_value()) {
        return {};
    }
    std::string msg{"flag does not accept a value: "};
    msg.append(opt_name);
    return std::unexpected(make_error(ErrorCode::invalid_args, msg));
}

void append_uint(std::string& dst, std::uint64_t value) noexcept {
    std::array<char, 32U> buf{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dst.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    }
}

void append_double(std::string& dst, double value) noexcept {
    if (!std::isfinite(value)) {
        dst.append("null");
        return;
    }
    const double normalized = (value == 0.0) ? 0.0 : value;
    std::array<char, 64U> buf{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), normalized);
    if (res.ec == std::errc{}) {
        dst.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    }
}

} // namespace detail

std::expected<TransportSession, capture::CaptureError>
DefaultTransportFactory::open_usb(std::string_view device_path) noexcept {
    static_cast<void>(device_path);
    return std::unexpected(detail::make_error(
        ErrorCode::no_device, "USB device backend is not available in Gate 1",
        "USB backend arrives in Gate 2; use 'atk-cli capture --replay <file.frames>' for offline "
        "replay"));
}

std::expected<TransportSession, capture::CaptureError>
DefaultTransportFactory::open_replay(std::string_view replay_path) noexcept {
    if (replay_path.empty()) {
        return std::unexpected(
            detail::make_error(ErrorCode::invalid_args, "--replay path must not be empty"));
    }
    const std::string path_str{replay_path};
    auto records = hal::load_frames_file(path_str.c_str());
    if (!records.has_value()) {
        std::string msg{"invalid replay fixture"};
        if (records.error().line_number > 0U) {
            msg.append(" (line ");
            detail::append_uint(msg, records.error().line_number);
            msg.append(")");
        }
        msg.append(": ");
        msg.append(records.error().message_view());
        return std::unexpected(detail::make_error(
            ErrorCode::invalid_args, msg,
            "verify .frames file exists and matches tests/replay/fixtures/README.md section 3"));
    }

    auto clock = std::make_unique<hal::VirtualClock>(0ULL);
    auto transport = std::make_unique<hal::ReplayTransport>(std::move(*records), *clock);
    return TransportSession{
        .clock = std::move(clock),
        .transport = std::move(transport),
    };
}

std::expected<std::vector<ListedDevice>, capture::CaptureError>
DefaultTransportFactory::list_devices() noexcept {
    // Gate 1 无 USB 后端：返回空设备列表（SPEC §5.2：无设备不是错误，退出码 0）。
    return std::vector<ListedDevice>{};
}

ExitCode run_cli(std::span<const std::string_view> args, const CliContext& ctx) noexcept {
    DefaultTransportFactory fallback_factory{};
    const CliContext resolved = resolve_context(ctx, fallback_factory);

    if (args.size() < 2U) {
        detail::write_text(k_global_usage, resolved.out);
        return ExitCode::ok;
    }

    const std::string_view command = detail::arg_at(args, 1U);
    if (command == "--help" || command == "-h") {
        detail::write_text(k_global_usage, resolved.out);
        return ExitCode::ok;
    }
    if (command == "--version") {
        detail::write_text("atk-cli ", resolved.out);
        detail::write_text(resolved.version, resolved.out);
        detail::write_text("\n", resolved.out);
        return ExitCode::ok;
    }

    const auto sub_args = args.subspan(2U);
    if (command == "capture") {
        return detail::run_capture_command(sub_args, resolved);
    }
    if (command == "list") {
        return detail::run_list_command(sub_args, resolved);
    }
    if (command == "reset") {
        return detail::run_reset_command(sub_args, resolved);
    }
    if (command == "pwm") {
        return detail::run_pwm_command(sub_args, resolved);
    }
    if (command == "export") {
        return run_deferred_command("export", "export subcommand is deferred to Gate 3",
                                    k_export_help, sub_args, resolved);
    }
    if (command == "stats") {
        return run_deferred_command("stats", "stats subcommand is not yet implemented (planned R4)",
                                    k_stats_help, sub_args, resolved);
    }
    if (command == "inspect") {
        return run_deferred_command("inspect",
                                    "inspect subcommand is not yet implemented (planned R4)",
                                    k_inspect_help, sub_args, resolved);
    }

    bool has_json = false;
    bool has_help = false;
    detail::scan_common_flags(sub_args, has_json, has_help);
    const detail::OutputConfig out_cfg{
        .json = has_json,
        .log_level = LogLevel::warn,
        .out = resolved.out,
        .err = resolved.err,
    };
    std::string msg{"unknown command: "};
    msg.append(command);
    detail::emit_error(
        out_cfg, command,
        detail::make_error(ErrorCode::invalid_args, msg, "run 'atk-cli --help' to list commands"));
    return ExitCode::invalid_args;
}

ExitCode run_cli(std::span<char* const> args, const CliContext& ctx) noexcept {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const char* item : args) {
        views.emplace_back((item != nullptr) ? item : "");
    }
    return run_cli(std::span<const std::string_view>{views}, ctx);
}

} // namespace atk::cli
