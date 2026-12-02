// ============================================================================
// alloc_guard：封印后发生堆分配必须 abort（由 expect_result.cmake 断言）
//
// 直接调用 ::operator new 而非 new 表达式 / 容器扩容：后者在 -O2 下可被
// 编译器省略（C++14 起允许 new/delete 成对消除），会使本测试失效。
// ============================================================================

#include "core/alloc_guard.hpp"

#include <new>

int main() {
    atk::core::seal_allocator();

    void* raw = ::operator new(16); // 封印后分配 → abort
    ::operator delete(raw);
    return 0;
}
