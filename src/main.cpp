#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

namespace vulcan_cpp {

// 仅在启动阶段为 false，封印后不可逆转
std::atomic<bool> g_alloc_sealed{false};

void seal_allocator() noexcept {
    g_alloc_sealed.store(true, std::memory_order_release);
}

[[nodiscard]] void* checked_alloc(std::size_t size, std::size_t alignment) noexcept {
    if (g_alloc_sealed.load(std::memory_order_acquire)) {
        // 严禁在此使用 std::cerr / std::cout（它们自身可能触发堆分配）
        std::fputs("FATAL: Heap allocation attempted after allocator was sealed!\n", stderr);
        std::abort();
    }

    const std::size_t safe_size = (size == 0) ? 1 : size;

    if (alignment <= alignof(std::max_align_t)) {
        return std::malloc(safe_size);
    }

    // C++17 std::aligned_alloc 要求 size 必须是 alignment 的整数倍
    const std::size_t aligned_size = (safe_size + alignment - 1) & ~(alignment - 1);
    return std::aligned_alloc(alignment, aligned_size);
}

} // namespace vulcan_cpp

// === 全局重载 operator new / delete ===

void* operator new(std::size_t size) {
    if (void* ptr = vulcan_cpp::checked_alloc(size, alignof(std::max_align_t))) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment) {
    if (void* ptr = vulcan_cpp::checked_alloc(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    return vulcan_cpp::checked_alloc(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t& /*tag*/) noexcept {
    return vulcan_cpp::checked_alloc(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t /*size*/) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t /*size*/, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr);
}

// === 使用示例 ===

int main() {
    // 1. 启动阶段：预分配所有需要的容量
    std::vector<int> order_book;
    order_book.reserve(1024);

    // 2. 封印分配器，进入热路径
    vulcan_cpp::seal_allocator();

    // 3. 热路径安全操作：在预分配容量内写入，零堆分配
    for (int index = 0; index < 1024; ++index) {
        order_book.push_back(index);
    }
    std::puts("Hot path completed with zero allocations.");

    // 4. 触发违规：第 1025 个元素导致 vector 扩容 -> 立即 abort
    order_book.push_back(9999);

    return 0;
}
