#include "core/alloc_guard.hpp"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

namespace atk::core {
namespace {

struct AllocHeader {
    void* base_ptr;
    std::size_t requested_size;
};

constexpr int k_peak_cas_limit = 1024;

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::atomic<bool> g_alloc_sealed{false};
constinit std::atomic<std::size_t> g_heap_current_bytes{0};
constinit std::atomic<std::size_t> g_heap_peak_bytes{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void record_alloc(std::size_t bytes) noexcept {
    const std::size_t current =
        g_heap_current_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    std::size_t peak = g_heap_peak_bytes.load(std::memory_order_relaxed);
    for (int attempt = 0; attempt < k_peak_cas_limit && current > peak; ++attempt) {
        if (g_heap_peak_bytes.compare_exchange_weak(peak, current, std::memory_order_relaxed)) {
            break;
        }
    }
}

void record_free(std::size_t bytes) noexcept {
    g_heap_current_bytes.fetch_sub(bytes, std::memory_order_relaxed);
}

[[nodiscard]] void* alloc_raw_block(std::size_t total_size, std::size_t eff_align) noexcept {
    if (eff_align <= alignof(std::max_align_t)) {
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
        return std::malloc(total_size);
    }
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    if (total_size > max_size - (eff_align - 1U)) {
        return nullptr;
    }
    const std::size_t aligned_size = (total_size + eff_align - 1U) & ~(eff_align - 1U);
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
    return std::aligned_alloc(eff_align, aligned_size);
}

[[nodiscard]] void* checked_alloc(std::size_t size, std::size_t alignment) noexcept {
    if (g_alloc_sealed.load(std::memory_order_acquire)) {
        // 严禁在此使用 C++ 流式输出（其自身可能触发堆分配）
        static_cast<void>(
            std::fputs("FATAL: heap allocation attempted after allocator was sealed\n", stderr));
        std::abort();
    }

    const std::size_t eff_align =
        (alignment > alignof(std::max_align_t)) ? alignment : alignof(std::max_align_t);
    const std::size_t header_bytes =
        ((sizeof(AllocHeader) + eff_align - 1U) / eff_align) * eff_align;
    const std::size_t safe_size = (size == 0U) ? 1U : size;

    if (safe_size > std::numeric_limits<std::size_t>::max() - header_bytes) {
        return nullptr;
    }

    void* base_ptr = alloc_raw_block(header_bytes + safe_size, eff_align);
    if (base_ptr == nullptr) {
        return nullptr;
    }

    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto* user_bytes = static_cast<std::byte*>(base_ptr) + header_bytes;
    const AllocHeader header{.base_ptr = base_ptr, .requested_size = size};
    std::memcpy(user_bytes - sizeof(AllocHeader), &header, sizeof(AllocHeader));
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

    record_alloc(size);
    return user_bytes;
}

// NOLINTNEXTLINE(misc-const-correctness)
void checked_free(void* ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }
    AllocHeader header{.base_ptr = nullptr, .requested_size = 0};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    std::memcpy(&header, static_cast<const std::byte*>(ptr) - sizeof(AllocHeader),
                sizeof(AllocHeader));
    record_free(header.requested_size);
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
    std::free(header.base_ptr);
}

} // namespace

void seal_allocator() noexcept {
    g_alloc_sealed.store(true, std::memory_order_release);
}

void unseal_allocator() noexcept {
    g_alloc_sealed.store(false, std::memory_order_release);
}

bool allocator_sealed() noexcept {
    return g_alloc_sealed.load(std::memory_order_acquire);
}

SealGuard::SealGuard() noexcept : was_sealed_(allocator_sealed()) {
    seal_allocator();
}

SealGuard::~SealGuard() noexcept {
    if (!was_sealed_) {
        unseal_allocator();
    }
}

std::size_t heap_current_bytes() noexcept {
    return g_heap_current_bytes.load(std::memory_order_acquire);
}

std::size_t heap_peak_bytes() noexcept {
    return g_heap_peak_bytes.load(std::memory_order_acquire);
}

void reset_heap_peak() noexcept {
    g_heap_peak_bytes.store(g_heap_current_bytes.load(std::memory_order_acquire),
                            std::memory_order_release);
}

} // namespace atk::core

// ============================================================================
// 全局 operator new / delete 替换（含数组版本，确保 Debug/Release 行为一致）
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

void* operator new[](std::size_t size) {
    if (void* ptr = atk::core::checked_alloc(size, alignof(std::max_align_t))) {
        return ptr;
    }
    std::abort();
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    if (void* ptr = atk::core::checked_alloc(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    std::abort();
}

void* operator new[](std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    return atk::core::checked_alloc(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t& /*tag*/) noexcept {
    return atk::core::checked_alloc(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* ptr) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete(void* ptr, std::size_t /*size*/) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete(void* ptr, std::align_val_t /*alignment*/) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete(void* ptr, std::size_t /*size*/, std::align_val_t /*alignment*/) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete[](void* ptr) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete[](void* ptr, std::size_t /*size*/) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete[](void* ptr, std::align_val_t /*alignment*/) noexcept {
    atk::core::checked_free(ptr);
}

void operator delete[](void* ptr, std::size_t /*size*/, std::align_val_t /*alignment*/) noexcept {
    atk::core::checked_free(ptr);
}
