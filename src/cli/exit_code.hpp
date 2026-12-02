#pragma once

#include <cstdint>
#include <string_view>

// ============================================================================
// 进程退出码与错误码契约（SPEC 5.1 标准进程退出码表）
// ============================================================================

namespace atk::cli {

enum class ExitCode : std::uint8_t {
    ok = 0,              // EXIT_OK
    invalid_args = 2,    // EXIT_INVALID_ARGS
    no_device = 3,       // EXIT_NO_DEVICE
    trigger_timeout = 4, // EXIT_TRIGGER_TIMEOUT
    usb_io_error = 5,    // EXIT_USB_IO_ERROR
    internal_error = 6,  // EXIT_INTERNAL_ERROR
    interrupted = 7,     // EXIT_INTERRUPTED
};

[[nodiscard]] constexpr int to_int(ExitCode code) noexcept {
    return static_cast<int>(code);
}

enum class ErrorCode : std::uint8_t {
    invalid_args,
    unsupported_rate,
    unsupported_trigger,
    exceeds_max_bytes,
    ambiguous_device,
    no_device,
    device_busy,
    access_denied,
    unknown_model,
    trigger_timeout,
    usb_io,
    stream_overflow,
    device_nack,
    io_write,
    corrupt_input,
    internal,
    interrupted,
};

[[nodiscard]] constexpr ExitCode exit_code_of(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::invalid_args:
    case ErrorCode::unsupported_rate:
    case ErrorCode::unsupported_trigger:
    case ErrorCode::exceeds_max_bytes:
    case ErrorCode::ambiguous_device:
        return ExitCode::invalid_args;
    case ErrorCode::no_device:
    case ErrorCode::device_busy:
    case ErrorCode::access_denied:
    case ErrorCode::unknown_model:
        return ExitCode::no_device;
    case ErrorCode::trigger_timeout:
        return ExitCode::trigger_timeout;
    case ErrorCode::usb_io:
    case ErrorCode::stream_overflow:
    case ErrorCode::device_nack:
        return ExitCode::usb_io_error;
    case ErrorCode::io_write:
    case ErrorCode::corrupt_input:
    case ErrorCode::internal:
        return ExitCode::internal_error;
    case ErrorCode::interrupted:
        return ExitCode::interrupted;
    }
    return ExitCode::internal_error;
}

[[nodiscard]] constexpr std::string_view error_code_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::invalid_args:
        return "INVALID_ARGS";
    case ErrorCode::unsupported_rate:
        return "UNSUPPORTED_RATE";
    case ErrorCode::unsupported_trigger:
        return "UNSUPPORTED_TRIGGER";
    case ErrorCode::exceeds_max_bytes:
        return "EXCEEDS_MAX_BYTES";
    case ErrorCode::ambiguous_device:
        return "AMBIGUOUS_DEVICE";
    case ErrorCode::no_device:
        return "NO_DEVICE";
    case ErrorCode::device_busy:
        return "DEVICE_BUSY";
    case ErrorCode::access_denied:
        return "ACCESS_DENIED";
    case ErrorCode::unknown_model:
        return "UNKNOWN_MODEL";
    case ErrorCode::trigger_timeout:
        return "TRIGGER_TIMEOUT";
    case ErrorCode::usb_io:
        return "USB_IO";
    case ErrorCode::stream_overflow:
        return "STREAM_OVERFLOW";
    case ErrorCode::device_nack:
        return "DEVICE_NACK";
    case ErrorCode::io_write:
        return "IO_WRITE";
    case ErrorCode::corrupt_input:
        return "CORRUPT_INPUT";
    case ErrorCode::internal:
        return "INTERNAL";
    case ErrorCode::interrupted:
        return "INTERRUPTED";
    }
    return "INTERNAL";
}

[[nodiscard]] constexpr bool error_is_retryable(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::trigger_timeout:
    case ErrorCode::usb_io:
    case ErrorCode::stream_overflow:
    case ErrorCode::device_nack:
        return true;
    case ErrorCode::invalid_args:
    case ErrorCode::unsupported_rate:
    case ErrorCode::unsupported_trigger:
    case ErrorCode::exceeds_max_bytes:
    case ErrorCode::ambiguous_device:
    case ErrorCode::no_device:
    case ErrorCode::device_busy:
    case ErrorCode::access_denied:
    case ErrorCode::unknown_model:
    case ErrorCode::io_write:
    case ErrorCode::corrupt_input:
    case ErrorCode::internal:
    case ErrorCode::interrupted:
        return false;
    }
    return false;
}

[[nodiscard]] constexpr std::string_view default_error_hint(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::invalid_args:
        return "check command arguments and retry";
    case ErrorCode::unsupported_rate:
        return "select a supported sample rate for this mode and channel count";
    case ErrorCode::unsupported_trigger:
        return "use at most one edge condition and only enabled channels";
    case ErrorCode::exceeds_max_bytes:
        return "reduce --samples/--channels or increase --max-bytes";
    case ErrorCode::ambiguous_device:
        return "specify --device <usb-path> from 'atk-cli list'";
    case ErrorCode::no_device:
        return "check USB connection, udev rules, or recover firmware with official GUI";
    case ErrorCode::device_busy:
        return "close ATK-Logic GUI or other processes using the device";
    case ErrorCode::access_denied:
        return "install packaging/70-atk-dl16.rules, then run: sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=1a86";
    case ErrorCode::unknown_model:
        return "verify connected device is an ALIENTEK ATK-DL16";
    case ErrorCode::trigger_timeout:
        return "verify stimulus signal, increase --timeout-ms, or use --trigger none";
    case ErrorCode::usb_io:
        return "run 'atk-cli reset' and retry at most once";
    case ErrorCode::stream_overflow:
        return "lower sample rate or channel count, or use buffer mode";
    case ErrorCode::device_nack:
        return "run 'atk-cli reset' and verify capture parameters";
    case ErrorCode::io_write:
        return "check output directory permissions and free disk space";
    case ErrorCode::corrupt_input:
        return "re-capture or verify both .bin and .meta.json files";
    case ErrorCode::internal:
        return "stop automatic retries and inspect stderr diagnostics";
    case ErrorCode::interrupted:
        return "capture aborted by signal; do not retry automatically";
    }
    return "inspect stderr diagnostics";
}

} // namespace atk::cli
