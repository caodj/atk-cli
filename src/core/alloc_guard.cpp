#include "core/alloc_guard.hpp"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace atk::core {
namespace {

// 仅在启动阶段为 false，封印后不可逆转
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_alloc_sealed{false};

[[nodiscard]] void* checked_alloc(std::size_t size, std::size_t alignment) noexcept {
    if (g_alloc_sealed.load(std::memory_order_acquire)) {
        // 严禁在此使用 iostream（其自身可能触发堆分配）
        static_cast<void>(
            std::fputs("FATAL: heap allocation attempted after allocator was sealed\n", stderr));
        std::abort();
    }

    const std::size_t safe_size = (size == 0) ? 1 : size;

    if (alignment <= alignof(std::max_align_t)) {
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
        return std::malloc(safe_size);
    }

    // std::aligned_alloc 要求 size 是 alignment 的整数倍
    const std::size_t aligned_size = (safe_size + alignment - 1) & ~(alignment - 1);
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
    return std::aligned_alloc(alignment, aligned_size);
}

} // namespace

void seal_allocator() noexcept {
    g_alloc_sealed.store(true, std::memory_order_release);
}

bool allocator_sealed() noexcept {
    return g_alloc_sealed.load(std::memory_order_acquire);
}

} // namespace atk::core

// ============================================================================
// 全局 operator new / delete 替换
// ============================================================================

void* operator new(std::size_t size) {
    if (void* ptr = atk::core::checked_alloc(size, alignof(std::max_align_t))) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment) {
    if (void* ptr = atk::core::checked_alloc(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    return atk::core::checked_alloc(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t& /*tag*/) noexcept {
    return atk::core::checked_alloc(size, static_cast<std::size_t>(alignment));
}

// NOLINTBEGIN(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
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
// NOLINTEND(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
