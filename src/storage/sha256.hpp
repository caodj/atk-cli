#pragma once

// ============================================================================
// 自研流式 SHA-256（FIPS 180-4，SPEC REQ-ARCH-03、REQ-STOR-02/03）
//
// 零堆分配，支持任意分块流式更新并输出 32 字节摘要或 64 字符小写十六进制串。
// ============================================================================

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atk::storage {

class Sha256 {
public:
    static constexpr std::size_t k_block_bytes = 64U;
    static constexpr std::size_t k_digest_bytes = 32U;
    static constexpr std::size_t k_hex_len = 64U;

    Sha256() noexcept;

    void reset() noexcept;
    void update(std::span<const std::uint8_t> data) noexcept;
    [[nodiscard]] std::array<std::uint8_t, k_digest_bytes> finalize() noexcept;

private:
    void transform_block(std::span<const std::uint8_t, k_block_bytes> block) noexcept;

    std::array<std::uint32_t, 8U> state_{};
    std::array<std::uint8_t, k_block_bytes> buffer_{};
    std::size_t buffer_len_{0U};
    std::uint64_t total_bytes_{0ULL};
};

// 将 32 字节摘要格式化为 64 字节小写十六进制字符数组。
[[nodiscard]] std::array<char, Sha256::k_hex_len>
digest_to_hex_lower(std::span<const std::uint8_t, Sha256::k_digest_bytes> digest) noexcept;

// 一次性计算输入切片的小写十六进制 SHA-256。
[[nodiscard]] std::array<char, Sha256::k_hex_len>
sha256_hex_lower(std::span<const std::uint8_t> data) noexcept;

} // namespace atk::storage
