#include "core/sys_posix.hpp"

#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace atk::core {
namespace {

// 信号处理函数只能写 volatile sig_atomic_t（POSIX async-signal-safe）
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
volatile std::sig_atomic_t g_interrupt_requested = 0;

void handle_interrupt_signal(int /*signum*/) noexcept {
    g_interrupt_requested = 1;
}

} // namespace

bool install_interrupt_handlers() noexcept {
    struct sigaction action {};
    action.sa_handler = &handle_interrupt_signal;
    if (::sigemptyset(&action.sa_mask) != 0) {
        return false;
    }
    action.sa_flags = 0;

    if (::sigaction(SIGINT, &action, nullptr) != 0) {
        return false;
    }
    if (::sigaction(SIGTERM, &action, nullptr) != 0) {
        return false;
    }
    return true;
}

bool interrupt_requested() noexcept {
    return g_interrupt_requested != 0;
}

void clear_interrupt_request() noexcept {
    g_interrupt_requested = 0;
}

bool raise_interrupt_signal() noexcept {
    return std::raise(SIGINT) == 0;
}

bool raise_terminate_signal() noexcept {
    return std::raise(SIGTERM) == 0;
}

bool sync_file(std::FILE* file) noexcept {
    if (file == nullptr) {
        return false;
    }
    if (std::fflush(file) != 0) {
        return false;
    }
    const int file_desc = ::fileno(file);
    if (file_desc < 0) {
        return false;
    }
    return ::fsync(file_desc) == 0;
}

bool sync_path(const char* path) noexcept {
    if (path == nullptr || *path == '\0') {
        return false;
    }
    // O_RDONLY 在 Linux 上对常规文件与目录均适用，可用于 fsync
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int file_desc = ::open(path, O_RDONLY | O_CLOEXEC);
    if (file_desc < 0) {
        return false;
    }
    const int sync_rc = ::fsync(file_desc);
    const int close_rc = ::close(file_desc);
    return sync_rc == 0 && close_rc == 0;
}

} // namespace atk::core
