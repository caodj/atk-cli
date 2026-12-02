#pragma once

// ============================================================================
// 堆分配封印（SPEC REQ-ARCH-06）
//
// 启动阶段完成参数校验并预分配全部缓冲后调用 seal_allocator()；
// 此后任何 operator new 都会打印诊断并 std::abort()。
// 全局 operator new / delete 的替换实现位于 alloc_guard.cpp。
// ============================================================================

namespace atk::core {

// 封印堆分配，不可逆。
void seal_allocator() noexcept;

// 查询是否已封印。
[[nodiscard]] bool allocator_sealed() noexcept;

} // namespace atk::core
