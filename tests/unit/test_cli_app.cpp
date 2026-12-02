// ============================================================================
// CLI 分发、退出码映射表与预校验不触碰设备单测（SPEC §5、准则 7 & 8）
//
// 覆盖：
// - SPEC §5.1 全部 ErrorCode -> ExitCode / error.code / retryable 映射表；
// - 全局 --help/-h/--version 与各子命令 --help/-h；
// - 未知子命令与推迟子命令（export）；
// - 准则 8：capture 全部非法参数组合与预算超限均返回退出码 2 且绝不触发工厂；
// - REQ-CLI-04 经由 CLI 可达的全部正例与反例（SI/二进制后缀、小数余数、时间单位、
//   负时间、--duration 整除校验）；
// - list / reset / pwm 全部非法参数（含 PWM 4.7 越界与量化 high==0 / high>=period）
//   返回退出码 2 且绝不打开设备；合法参数下 list 返回 0 空列表，reset/pwm 返回 3 NO_DEVICE
//   （SpyTransportFactory 以离线桩替代 USB，单测不接触真机）。
// ============================================================================

#include "capture/capture.hpp"
#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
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

[[nodiscard]] std::string read_tmp_file(std::FILE* file) {
    atk::test::check(std::fflush(file) == 0, "fflush tmpfile");
    atk::test::check(std::fseek(file, 0L, SEEK_END) == 0, "fseek end tmpfile");
    const long size_long = std::ftell(file);
    atk::test::check(size_long >= 0L, "ftell tmpfile");
    atk::test::check(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set tmpfile");
    std::string out(static_cast<std::size_t>(size_long), '\0');
    if (!out.empty()) {
        atk::test::check(std::fread(out.data(), 1U, out.size(), file) == out.size(),
                         "fread tmpfile");
    }
    return out;
}

class SpyTransportFactory final : public atk::cli::TransportFactory {
  public:
    std::size_t open_usb_calls{0U};
    std::size_t open_replay_calls{0U};
    std::size_t list_devices_calls{0U};

    // 单测绝不接触真机：USB 打开一律返回 NO_DEVICE（与无设备时的真实工厂一致）。
    [[nodiscard]] std::expected<atk::cli::TransportSession, atk::capture::CaptureError>
    open_usb(std::string_view device_path) noexcept override {
        static_cast<void>(device_path);
        ++open_usb_calls;
        atk::capture::CaptureError err{};
        err.code = atk::cli::ErrorCode::no_device;
        return std::unexpected(err);
    }

    [[nodiscard]] std::expected<atk::cli::TransportSession, atk::capture::CaptureError>
    open_replay(std::string_view replay_path) noexcept override {
        ++open_replay_calls;
        return fallback_.open_replay(replay_path);
    }

    [[nodiscard]] std::expected<std::vector<atk::cli::ListedDevice>, atk::capture::CaptureError>
    list_devices() noexcept override {
        ++list_devices_calls;
        return std::vector<atk::cli::ListedDevice>{};
    }

  private:
    atk::cli::DefaultTransportFactory fallback_{};
};

struct InvocationResult {
    atk::cli::ExitCode exit_code{atk::cli::ExitCode::ok};
    std::string out_text;
    std::string err_text;
    std::size_t open_usb_calls{0U};
    std::size_t open_replay_calls{0U};
    std::size_t list_devices_calls{0U};

    [[nodiscard]] std::size_t total_factory_calls() const noexcept {
        return open_usb_calls + open_replay_calls + list_devices_calls;
    }
};

[[nodiscard]] InvocationResult invoke_cli(const std::vector<std::string_view>& args) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile out_file{std::tmpfile()};
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile err_file{std::tmpfile()};
    atk::test::check(out_file != nullptr && err_file != nullptr, "create tmpfiles");

    SpyTransportFactory spy{};
    const atk::cli::CliContext ctx{
        .factory = &spy,
        .out = out_file.get(),
        .err = err_file.get(),
        .version = "0.1.0-test",
        .install_signal_handlers = false,
    };

    const auto code = atk::cli::run_cli(std::span<const std::string_view>{args}, ctx);
    return InvocationResult{
        .exit_code = code,
        .out_text = read_tmp_file(out_file.get()),
        .err_text = read_tmp_file(err_file.get()),
        .open_usb_calls = spy.open_usb_calls,
        .open_replay_calls = spy.open_replay_calls,
        .list_devices_calls = spy.list_devices_calls,
    };
}

// 按空格拆分为 argv（"<empty>" 表示空字符串参数），用于简洁构造命令行用例。
[[nodiscard]] InvocationResult invoke_cmdline(std::string_view cmdline) {
    std::vector<std::string_view> args;
    args.emplace_back("atk-cli");
    std::size_t pos = 0U;
    for (std::size_t iter = 0U; iter <= cmdline.size() && pos < cmdline.size(); ++iter) {
        const std::size_t space = cmdline.find(' ', pos);
        const std::string_view tok = (space == std::string_view::npos)
                                         ? cmdline.substr(pos)
                                         : cmdline.substr(pos, space - pos);
        if (!tok.empty()) {
            args.emplace_back((tok == "<empty>") ? std::string_view{} : tok);
        }
        if (space == std::string_view::npos) {
            break;
        }
        pos = space + 1U;
    }
    return invoke_cli(args);
}

void assert_single_json_line(std::string_view text) {
    atk::test::check(text.size() >= 3U, "JSON output non-empty");
    atk::test::check(text.front() == '{', "JSON starts with {");
    atk::test::check(text.back() == '\n', "JSON ends with newline");
    const std::string_view body = text.substr(0U, text.size() - 1U);
    atk::test::check(body.back() == '}', "JSON body ends with }");
    atk::test::check(!body.contains('\n'), "JSON output must be exactly one line");
}

struct ErrorTableRow {
    atk::cli::ErrorCode code;
    int expected_exit;
    std::string_view expected_str;
    bool expected_retryable;
};

constexpr std::array<ErrorTableRow, 17U> k_error_code_table = {
    {
        {
            .code = atk::cli::ErrorCode::invalid_args,
            .expected_exit = 2,
            .expected_str = "INVALID_ARGS",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::unsupported_rate,
            .expected_exit = 2,
            .expected_str = "UNSUPPORTED_RATE",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::unsupported_trigger,
            .expected_exit = 2,
            .expected_str = "UNSUPPORTED_TRIGGER",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::exceeds_max_bytes,
            .expected_exit = 2,
            .expected_str = "EXCEEDS_MAX_BYTES",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::ambiguous_device,
            .expected_exit = 2,
            .expected_str = "AMBIGUOUS_DEVICE",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::no_device,
            .expected_exit = 3,
            .expected_str = "NO_DEVICE",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::device_busy,
            .expected_exit = 3,
            .expected_str = "DEVICE_BUSY",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::access_denied,
            .expected_exit = 3,
            .expected_str = "ACCESS_DENIED",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::unknown_model,
            .expected_exit = 3,
            .expected_str = "UNKNOWN_MODEL",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::trigger_timeout,
            .expected_exit = 4,
            .expected_str = "TRIGGER_TIMEOUT",
            .expected_retryable = true,
        },
        {
            .code = atk::cli::ErrorCode::usb_io,
            .expected_exit = 5,
            .expected_str = "USB_IO",
            .expected_retryable = true,
        },
        {
            .code = atk::cli::ErrorCode::stream_overflow,
            .expected_exit = 5,
            .expected_str = "STREAM_OVERFLOW",
            .expected_retryable = true,
        },
        {
            .code = atk::cli::ErrorCode::device_nack,
            .expected_exit = 5,
            .expected_str = "DEVICE_NACK",
            .expected_retryable = true,
        },
        {
            .code = atk::cli::ErrorCode::io_write,
            .expected_exit = 6,
            .expected_str = "IO_WRITE",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::corrupt_input,
            .expected_exit = 6,
            .expected_str = "CORRUPT_INPUT",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::internal,
            .expected_exit = 6,
            .expected_str = "INTERNAL",
            .expected_retryable = false,
        },
        {
            .code = atk::cli::ErrorCode::interrupted,
            .expected_exit = 7,
            .expected_str = "INTERRUPTED",
            .expected_retryable = false,
        },
    },
};

void test_error_code_exit_table() {
    for (const ErrorTableRow& row : k_error_code_table) {
        atk::test::check(atk::cli::to_int(atk::cli::exit_code_of(row.code)) == row.expected_exit,
                         "ErrorCode -> ExitCode must match SPEC 5.1");
        atk::test::check(atk::cli::error_code_string(row.code) == row.expected_str,
                         "ErrorCode string must match SPEC 5.1");
        atk::test::check(atk::cli::error_is_retryable(row.code) == row.expected_retryable,
                         "ErrorCode retryable must match SPEC 5.1");
        atk::test::check(!atk::cli::default_error_hint(row.code).empty(),
                         "ErrorCode must have non-empty default hint");
    }
}

// 隐藏选项（Gate 3 C2，SPEC §5.2）：不得出现在任何 --help 文本中。
void test_hidden_option_not_in_help() {
    const auto capture_help = invoke_cli({"atk-cli", "capture", "--help"});
    atk::test::check(capture_help.exit_code == atk::cli::ExitCode::ok &&
                         !capture_help.out_text.contains("oversubscribe") &&
                         !capture_help.out_text.contains("host-stall"),
                     "hidden oversubscribe/stall options must not appear in capture --help");
}

void test_help_version_and_deferred() {
    const auto no_args = invoke_cli({"atk-cli"});
    atk::test::check(no_args.exit_code == atk::cli::ExitCode::ok && !no_args.out_text.empty() &&
                         no_args.err_text.empty() && no_args.total_factory_calls() == 0U,
                     "no args prints usage and exits 0");

    for (const std::string_view flag : {"--help", "-h"}) {
        const auto res = invoke_cli({"atk-cli", flag});
        atk::test::check(res.exit_code == atk::cli::ExitCode::ok && !res.out_text.empty() &&
                             res.err_text.empty() && res.total_factory_calls() == 0U,
                         "global help exits 0 on stdout");
    }

    const auto ver = invoke_cli({"atk-cli", "--version"});
    atk::test::check(ver.exit_code == atk::cli::ExitCode::ok &&
                         ver.out_text == "atk-cli 0.1.0-test\n" && ver.err_text.empty(),
                     "--version prints version and exits 0");

    for (const std::string_view cmd :
         {"capture", "list", "reset", "pwm", "stats", "inspect", "export"}) {
        const auto res = invoke_cli({"atk-cli", cmd, "--help"});
        atk::test::check(res.exit_code == atk::cli::ExitCode::ok && !res.out_text.empty() &&
                             res.err_text.empty() && res.total_factory_calls() == 0U,
                         "subcommand --help exits 0 on stdout");
    }

    const auto unknown_txt = invoke_cmdline("no-such-cmd");
    atk::test::check(unknown_txt.exit_code == atk::cli::ExitCode::invalid_args &&
                         unknown_txt.out_text.empty() && !unknown_txt.err_text.empty() &&
                         unknown_txt.total_factory_calls() == 0U,
                     "unknown command writes stderr and exits 2");

    const auto unknown_json = invoke_cmdline("no-such-cmd --json");
    atk::test::check(unknown_json.exit_code == atk::cli::ExitCode::invalid_args &&
                         unknown_json.total_factory_calls() == 0U,
                     "unknown command --json exits 2");
    assert_single_json_line(unknown_json.out_text);

    const auto exp_res = invoke_cmdline("export --json");
    atk::test::check(exp_res.exit_code == atk::cli::ExitCode::invalid_args &&
                         exp_res.total_factory_calls() == 0U,
                     "export missing required args exits 2 without touching factory");
    assert_single_json_line(exp_res.out_text);
    atk::test::check(exp_res.out_text.contains("\"INVALID_ARGS\""), "export error code");
    atk::test::check(!exp_res.out_text.contains("Gate 3"), "export is no longer deferred");

    for (const std::string_view bad_analyze : {
             "stats --json",
             "stats --in <empty> --json",
             "stats --in /tmp/a.bin --glitch-max-samples -1 --json",
             "stats --in /tmp/a.bin --channels 16 --json",
             "stats --in /tmp/a.bin --no-verify=1 --json",
             "inspect --json",
             "inspect --in /tmp/a.bin --from 0ns --json",
             "inspect --in /tmp/a.bin --from 1us --to 0ns --json",
             "inspect --in /tmp/a.bin --from 0ns --to 1us --limit 0 --json",
             "inspect --in /tmp/a.bin --from 0ns --to 1us --limit 10001 --json",
             "inspect --in /tmp/a.bin --from 0ns --to 1us --limit 1.5 --json",
             "capture --out /tmp/x.bin --rate 20M --samples 100 --summary=1 --json",
         }) {
        const auto res = invoke_cmdline(bad_analyze);
        atk::test::check(res.exit_code == atk::cli::ExitCode::invalid_args &&
                             res.total_factory_calls() == 0U,
                         "invalid stats/inspect/summary args exit 2 without touching factory");
        assert_single_json_line(res.out_text);
        atk::test::check(res.out_text.contains("\"INVALID_ARGS\""), "expected INVALID_ARGS");
    }
}

void assert_rejected_no_device(std::string_view cmdline, std::string_view expected_code,
                               const char* label) {
    const auto res = invoke_cmdline(cmdline);
    atk::test::check(res.exit_code == atk::cli::ExitCode::invalid_args, label);
    atk::test::check(res.total_factory_calls() == 0U,
                     "factory must never be called on invalid args");
    assert_single_json_line(res.out_text);
    const std::string needle = std::string{R"("code":")"} + std::string{expected_code} + "\"";
    atk::test::check(res.out_text.contains(needle), label);
}

void test_capture_illegal_combinations_criterion8_part1() {
    assert_rejected_no_device("capture --rate 20M --samples 100 --json", "INVALID_ARGS",
                              "missing --out");
    assert_rejected_no_device("capture --out /tmp/x.bin --samples 100 --json", "INVALID_ARGS",
                              "missing --rate");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --json", "INVALID_ARGS",
                              "neither --samples nor --duration");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --duration 5us --json", "INVALID_ARGS",
        "both --samples and --duration");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --channels 16 --json", "INVALID_ARGS",
        "channel 16 out of range");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --channels <empty> --json",
        "INVALID_ARGS", "empty channels");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --channels 3-1 --json", "INVALID_ARGS",
        "reversed channel range");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --channels 0-2,2 --json", "INVALID_ARGS",
        "duplicate channel");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --samples 99 --json",
                              "INVALID_ARGS", "samples < 100");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 300M --samples 100 --json",
                              "UNSUPPORTED_RATE", "300M unsupported");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 500M --samples 100 --json",
                              "UNSUPPORTED_RATE", "Plus 500M rejected in v1");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 1G --samples 100 --json",
                              "UNSUPPORTED_RATE", "Plus 1G rejected in v1");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --mode stream --rate 100M --channels 0-3 --samples 100 --json",
        "UNSUPPORTED_RATE", "stream 100M * 4ch > 320M");
}

void test_capture_illegal_combinations_criterion8_part2() {
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --mode stream --rate 20M --samples 100 --rle on --json",
        "INVALID_ARGS", "stream with --rle on");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --mode stream --rate 20M --samples 100 --trigger 0:rising --json",
        "UNSUPPORTED_TRIGGER", "stream with non-none trigger");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --mode stream --rate 20M --samples 100 --pre-trigger 10 --json",
        "INVALID_ARGS", "stream with --pre-trigger");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --pre-trigger 0 --json", "INVALID_ARGS",
        "--pre-trigger 0");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --pre-trigger 91 --json", "INVALID_ARGS",
        "--pre-trigger 91");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --threshold 5.1 --json", "INVALID_ARGS",
        "threshold 5.1");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --threshold -5.1 --json", "INVALID_ARGS",
        "threshold -5.1");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --channels 0 --samples 10M --max-bytes 10MiB --json",
        "EXCEEDS_MAX_BYTES", "disk budget over --max-bytes");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --channels 0-15 --samples 1000 --max-bytes 1MiB "
        "--json",
        "EXCEEDS_MAX_BYTES", "memory budget over --max-bytes");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --channels 0 --samples 100 --trigger 1:rising --json",
        "UNSUPPORTED_TRIGGER", "trigger channel not enabled");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --channels 0,1 --samples 100 "
                              "--trigger 0:rising,1:falling --json",
                              "UNSUPPORTED_TRIGGER", "two edge conditions");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --channels 0 --samples 100 "
                              "--trigger 0:rising,0:high --json",
                              "UNSUPPORTED_TRIGGER", "duplicate trigger channel");
}

void test_cli_units_and_duration_rules() {
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --samples 1.5 --json",
                              "INVALID_ARGS", "samples fractional remainder");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --samples 1.2345k --json",
                              "INVALID_ARGS", "samples k fractional remainder");
    assert_rejected_no_device(
        "capture --out /tmp/x.bin --rate 20M --samples 100 --max-bytes 1.3KiB --json",
        "INVALID_ARGS", "max-bytes binary fractional remainder");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --duration -1ms --json",
                              "INVALID_ARGS", "negative duration");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --duration 75ns --json",
                              "INVALID_ARGS", "duration not divisible by 50ns period");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 20M --duration 10.5ns --json",
                              "INVALID_ARGS", "duration fractional ns");
    assert_rejected_no_device("capture --out /tmp/x.bin --rate 300M --duration 1ms --json",
                              "UNSUPPORTED_RATE", "unsupported rate with duration");

    const auto si_ok = invoke_cmdline(
        "capture --out /tmp/x.bin --rate 1000k --samples 1.5k --max-bytes 2.5MiB --json");
    atk::test::check(si_ok.exit_code == atk::cli::ExitCode::no_device && si_ok.open_usb_calls == 1U,
                     "SI + binary suffixes pass validation and reach open_usb");
    assert_single_json_line(si_ok.out_text);
    atk::test::check(si_ok.out_text.contains("\"NO_DEVICE\""),
                     "capture without a reachable device returns NO_DEVICE");

    const auto dur_ok =
        invoke_cmdline("capture --out /tmp/x.bin --rate 20M --duration 5us --max-bytes 10M --json");
    atk::test::check(dur_ok.exit_code == atk::cli::ExitCode::no_device &&
                         dur_ok.open_usb_calls == 1U,
                     "5us @ 20M (100 samples) passes validation and reaches open_usb");
}

void test_list_and_reset_cli() {
    assert_rejected_no_device("list --bogus --json", "INVALID_ARGS",
                              "list illegal arg exits 2 without opening anything");

    const auto list_ok = invoke_cmdline("list --json --log-level info");
    atk::test::check(
        list_ok.exit_code == atk::cli::ExitCode::ok && list_ok.list_devices_calls == 1U &&
            list_ok.out_text.contains("\"devices\":[]") && list_ok.err_text.contains("[info]"),
        "list with no devices exits 0 with empty array and stderr info log");
    assert_single_json_line(list_ok.out_text);

    for (const std::string_view bad_reset : {
             "reset --bogus --json",
             "reset --device <empty> --json",
             "reset --usb-reset=1 --json",
             "reset extra --json",
         }) {
        assert_rejected_no_device(bad_reset, "INVALID_ARGS",
                                  "reset illegal arg exits 2 without opening anything");
    }

    const auto reset_ok = invoke_cmdline("reset --device 1-2 --usb-reset --json");
    atk::test::check(reset_ok.exit_code == atk::cli::ExitCode::no_device &&
                         reset_ok.open_usb_calls == 1U,
                     "valid reset reaches open_usb and returns 3 NO_DEVICE");
    assert_single_json_line(reset_ok.out_text);
}

void test_pwm_cli() {
    for (const std::string_view bad_pwm : {
             "pwm --enable --freq 1k --duty 50 --json",
             "pwm --ch 2 --disable --json",
             "pwm --ch 0 --json",
             "pwm --ch 0 --enable --disable --json",
             "pwm --ch 0 --enable --freq 1k --json",
             "pwm --ch 0 --disable --freq 1k --json",
             "pwm --ch 0 --enable --freq 0 --duty 50 --json",
             "pwm --ch 0 --enable --freq 25M --duty 50 --json",
             "pwm --ch 0 --enable --freq 1k --duty 0.5 --json",
             "pwm --ch 0 --enable --freq 1k --duty 99.5 --json",
             "pwm --ch 0 --enable --freq 20M --duty 1 --json",
             "pwm --ch 0 --enable --freq 20M --duty 99 --json",
             "pwm --ch 0 --enable --freq 1.5 --duty 50 --json",
             "pwm --ch 0 --disable --device <empty> --json",
         }) {
        assert_rejected_no_device(bad_pwm, "INVALID_ARGS",
                                  "pwm illegal arg exits 2 without opening anything");
    }

    const auto pwm_en = invoke_cmdline("pwm --ch 0 --freq 100k --duty 30.5 --enable --json");
    atk::test::check(pwm_en.exit_code == atk::cli::ExitCode::no_device &&
                         pwm_en.open_usb_calls == 1U,
                     "valid pwm --enable reaches open_usb and returns 3 NO_DEVICE");

    const auto pwm_dis = invoke_cmdline("pwm --ch 1 --disable --json");
    atk::test::check(pwm_dis.exit_code == atk::cli::ExitCode::no_device &&
                         pwm_dis.open_usb_calls == 1U,
                     "valid pwm --disable reaches open_usb and returns 3 NO_DEVICE");
}

} // namespace

int main() {
    test_error_code_exit_table();
    test_help_version_and_deferred();
    test_hidden_option_not_in_help();
    test_capture_illegal_combinations_criterion8_part1();
    test_capture_illegal_combinations_criterion8_part2();
    test_cli_units_and_duration_rules();
    test_list_and_reset_cli();
    test_pwm_cli();
    static_cast<void>(std::puts("test_cli_app: ok"));
    return 0;
}
