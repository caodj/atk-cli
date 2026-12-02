#pragma once

#include <cstdint>

// ============================================================================
// 进程退出码契约（SPEC 5.1 标准进程退出码表）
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

} // namespace atk::cli
