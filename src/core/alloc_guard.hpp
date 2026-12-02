#pragma once

// ============================================================================
// 堆分配封印与堆用量统计（SPEC REQ-ARCH-06）
//
// 预分配全部采集缓冲区后，用 RAII SealGuard 包裹采集热路径；
// 封印期间任何 operator new 都会打印诊断并 std::abort()，
// 离开作用域后由 SealGuard 调用 unseal_allocator() 解除封印。
// 全局 operator new / delete 的替换实现位于 alloc_guard.cpp。
// ============================================================================

#include <cstddef>

namespace atk::core {

// 封印堆分配：封印期间调用 operator new 将直接 abort。
void seal_allocator() noexcept;

// 解除堆分配封印（仅在离开采集热路径后调用）。
void unseal_allocator() noexcept;

// 查询是否已封印。
[[nodiscard]] bool allocator_sealed() noexcept;

// RAII 封印守卫：构造时封印，析构时恢复至进入前状态。
class SealGuard {
public:
    SealGuard() noexcept;
    ~SealGuard() noexcept;

    SealGuard(const SealGuard&) = delete;
    SealGuard& operator=(const SealGuard&) = delete;
    SealGuard(SealGuard&&) = delete;
    SealGuard& operator=(SealGuard&&) = delete;

private:
    bool was_sealed_;
};

// 查询当前通过 operator new 分配且尚未释放的字节数。
[[nodiscard]] std::size_t heap_current_bytes() noexcept;

// 查询自上次 reset_heap_peak()（或进程启动）以来的峰值字节数。
[[nodiscard]] std::size_t heap_peak_bytes() noexcept;

// 将峰值字节数重置为当前已分配字节数。
void reset_heap_peak() noexcept;

} // namespace atk::core
