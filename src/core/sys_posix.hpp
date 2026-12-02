#pragma once

// ============================================================================
// POSIX 平台系统调用收口（SPEC REQ-ARCH-04）
//
// 本头文件仅暴露平台无关的 C++ 接口，不含任何 POSIX 头文件；
// sigaction / fsync 与 <unistd.h> / <signal.h> 仅出现在 sys_posix.cpp 中。
// ============================================================================

#include <cstdio>

namespace atk::core {

// 注册 SIGINT / SIGTERM 信号处理函数；信号到达后仅置位原子标志。
[[nodiscard]] bool install_interrupt_handlers() noexcept;

// 查询是否已收到 SIGINT 或 SIGTERM。
[[nodiscard]] bool interrupt_requested() noexcept;

// 清除中断标志（供测试或重新开始前使用）。
void clear_interrupt_request() noexcept;

// 向当前进程发送 SIGINT（仅用于测试信号处理链路，避免测试直接包含信号头文件）。
[[nodiscard]] bool raise_interrupt_signal() noexcept;

// 向当前进程发送 SIGTERM（仅用于测试信号处理链路，避免测试直接包含信号头文件）。
[[nodiscard]] bool raise_terminate_signal() noexcept;

// 刷新标准库缓冲并对底层文件描述符执行 fsync。
[[nodiscard]] bool sync_file(std::FILE* file) noexcept;

// 对指定路径（常规文件或目录）执行 fsync。
[[nodiscard]] bool sync_path(const char* path) noexcept;

} // namespace atk::core
