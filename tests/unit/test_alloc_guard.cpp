// ============================================================================
// alloc_guard：封印前可分配，封印后状态可查询
// （封印后分配会 abort，由 test_alloc_guard_abort 以 WILL_FAIL 覆盖）
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"

#include <cstdio>
#include <vector>

int main() {
    atk::test::check(!atk::core::allocator_sealed(), "allocator must start unsealed");

    std::vector<int> buffer;
    buffer.reserve(64);
    atk::core::seal_allocator();
    atk::test::check(atk::core::allocator_sealed(), "allocator must report sealed");

    // 预分配容量内的写入不触发堆分配
    for (int value = 0; value < 64; ++value) {
        buffer.push_back(value);
    }
    atk::test::check(buffer.size() == 64, "buffer must hold 64 elements");

    static_cast<void>(std::puts("test_alloc_guard: ok"));
    return 0;
}
