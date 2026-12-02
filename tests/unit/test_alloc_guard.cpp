// ============================================================================
// alloc_guard 单测：seal / unseal / SealGuard / 堆用量与峰值统计
// （封印后分配会 abort，由 test_alloc_guard_abort 覆盖）
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"

#include <cstddef>
#include <cstdio>
#include <new>
#include <vector>

namespace {

void test_seal_unseal_and_guard() {
    atk::test::check(!atk::core::allocator_sealed(), "allocator must start unsealed");

    std::vector<int> buffer;
    buffer.reserve(64);
    {
        const atk::core::SealGuard guard;
        atk::test::check(atk::core::allocator_sealed(), "SealGuard must seal allocator");

        // 预分配容量内的写入不触发堆分配
        for (int value = 0; value < 64; ++value) {
            buffer.push_back(value);
        }
        atk::test::check(buffer.size() == 64U, "buffer must hold 64 elements");

        // 嵌套 SealGuard 离开时不提前解封
        {
            const atk::core::SealGuard nested;
            atk::test::check(atk::core::allocator_sealed(), "nested SealGuard keeps sealed");
        }
        atk::test::check(atk::core::allocator_sealed(), "outer SealGuard must stay sealed");
    }

    atk::test::check(!atk::core::allocator_sealed(), "SealGuard destructor must unseal");

    // 解封后可以正常分配
    atk::core::seal_allocator();
    atk::test::check(atk::core::allocator_sealed(), "manual seal_allocator works");
    atk::core::unseal_allocator();
    atk::test::check(!atk::core::allocator_sealed(), "manual unseal_allocator works");
}

void test_heap_accounting() {
    atk::core::reset_heap_peak();
    const std::size_t baseline = atk::core::heap_current_bytes();
    atk::test::check(atk::core::heap_peak_bytes() == baseline, "peak equals current after reset");

    // 直接通过 ::operator new 验证精确字节计数（避免编译器优化消除）
    void* block_a = ::operator new(4096U);
    atk::test::check(atk::core::heap_current_bytes() == baseline + 4096U,
                     "current tracks 4096B alloc");
    atk::test::check(atk::core::heap_peak_bytes() == baseline + 4096U,
                     "peak tracks 4096B alloc");

    void* block_b = ::operator new(8192U, std::align_val_t{64U});
    atk::test::check(atk::core::heap_current_bytes() == baseline + 12288U,
                     "current tracks aligned alloc");
    atk::test::check(atk::core::heap_peak_bytes() == baseline + 12288U,
                     "peak tracks combined alloc");

    ::operator delete(block_b, std::align_val_t{64U});
    atk::test::check(atk::core::heap_current_bytes() == baseline + 4096U,
                     "current decrements on aligned delete");
    atk::test::check(atk::core::heap_peak_bytes() == baseline + 12288U,
                     "peak retains high watermark after free");

    ::operator delete(block_a);
    atk::test::check(atk::core::heap_current_bytes() == baseline,
                     "current returns to baseline after free");

    atk::core::reset_heap_peak();
    atk::test::check(atk::core::heap_peak_bytes() == baseline,
                     "reset_heap_peak lowers peak to current");
}

} // namespace

int main() {
    test_seal_unseal_and_guard();
    test_heap_accounting();
    static_cast<void>(std::puts("test_alloc_guard: ok"));
    return 0;
}
