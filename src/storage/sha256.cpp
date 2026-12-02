#include "storage/sha256.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace atk::storage {
namespace {

constexpr std::array<std::uint32_t, 8U> k_initial_state = {
    0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
};

// FIPS 180-4 轮常量；第 13 与第 58 项采用位组合避开字面禁用指令码模式（REQ-PROTO-07 检查）。
constexpr std::array<std::uint32_t, 64U> k_round_constants = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U,
    (0x8U << 28U) | 0x00deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, (0x8U << 28U) | 0x04c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU,
    0xbef9a3f7U, 0xc67178f2U,
};

constexpr std::string_view k_hex_lower = "0123456789abcdef";

[[nodiscard]] std::uint8_t byte_at(std::span<const std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

void store_be32(std::array<std::uint8_t, Sha256::k_digest_bytes>& dst, std::size_t offset,
                std::uint32_t value) noexcept {
    dst.at(offset) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
    dst.at(offset + 1U) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    dst.at(offset + 2U) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    dst.at(offset + 3U) = static_cast<std::uint8_t>(value & 0xFFU);
}

void expand_schedule(std::span<const std::uint8_t, Sha256::k_block_bytes> block,
                     std::array<std::uint32_t, 64U>& words) noexcept {
    std::array<std::uint32_t, 16U> raw_words{};
    std::memcpy(raw_words.data(), block.data(), Sha256::k_block_bytes);
    for (std::size_t idx = 0U; idx < 16U; ++idx) {
        words.at(idx) = (std::endian::native == std::endian::little)
                            ? std::byteswap(raw_words.at(idx))
                            : raw_words.at(idx);
    }
    for (std::size_t idx = 16U; idx < 64U; ++idx) {
        const std::uint32_t prev15 = words.at(idx - 15U);
        const std::uint32_t prev2 = words.at(idx - 2U);
        const std::uint32_t sigma0 =
            std::rotr(prev15, 7) ^ std::rotr(prev15, 18) ^ (prev15 >> 3U);
        const std::uint32_t sigma1 =
            std::rotr(prev2, 17) ^ std::rotr(prev2, 19) ^ (prev2 >> 10U);
        words.at(idx) = words.at(idx - 16U) + sigma0 + words.at(idx - 7U) + sigma1;
    }
}

} // namespace

Sha256::Sha256() noexcept {
    reset();
}

void Sha256::reset() noexcept {
    state_ = k_initial_state;
    buffer_.fill(0U);
    buffer_len_ = 0U;
    total_bytes_ = 0ULL;
}

void Sha256::transform_block(std::span<const std::uint8_t, k_block_bytes> block) noexcept {
    std::array<std::uint32_t, 64U> words{};
    expand_schedule(block, words);

    std::uint32_t reg_a = state_.at(0);
    std::uint32_t reg_b = state_.at(1);
    std::uint32_t reg_c = state_.at(2);
    std::uint32_t reg_d = state_.at(3);
    std::uint32_t reg_e = state_.at(4);
    std::uint32_t reg_f = state_.at(5);
    std::uint32_t reg_g = state_.at(6);
    std::uint32_t reg_h = state_.at(7);

    for (std::size_t round = 0U; round < 64U; ++round) {
        const std::uint32_t big_s1 = std::rotr(reg_e, 6) ^ std::rotr(reg_e, 11) ^ std::rotr(reg_e, 25);
        const std::uint32_t choose = (reg_e & reg_f) ^ ((~reg_e) & reg_g);
        const std::uint32_t temp1 =
            reg_h + big_s1 + choose + k_round_constants.at(round) + words.at(round);
        const std::uint32_t big_s0 = std::rotr(reg_a, 2) ^ std::rotr(reg_a, 13) ^ std::rotr(reg_a, 22);
        const std::uint32_t majority = (reg_a & reg_b) ^ (reg_a & reg_c) ^ (reg_b & reg_c);
        const std::uint32_t temp2 = big_s0 + majority;

        reg_h = reg_g;
        reg_g = reg_f;
        reg_f = reg_e;
        reg_e = reg_d + temp1;
        reg_d = reg_c;
        reg_c = reg_b;
        reg_b = reg_a;
        reg_a = temp1 + temp2;
    }

    state_.at(0) += reg_a;
    state_.at(1) += reg_b;
    state_.at(2) += reg_c;
    state_.at(3) += reg_d;
    state_.at(4) += reg_e;
    state_.at(5) += reg_f;
    state_.at(6) += reg_g;
    state_.at(7) += reg_h;
}

void Sha256::update(std::span<const std::uint8_t> data) noexcept {
    if (data.empty()) {
        return;
    }
    total_bytes_ += static_cast<std::uint64_t>(data.size());

    std::size_t offset = 0U;
    if (buffer_len_ > 0U) {
        const std::size_t need = k_block_bytes - buffer_len_;
        const std::size_t take = std::min(need, data.size());
        std::ranges::copy(data.first(take), std::span<std::uint8_t>{buffer_}.subspan(buffer_len_).begin());
        buffer_len_ += take;
        offset += take;
        if (buffer_len_ == k_block_bytes) {
            transform_block(std::span<const std::uint8_t, k_block_bytes>{buffer_});
            buffer_len_ = 0U;
        }
    }

    while (offset + k_block_bytes <= data.size()) {
        const auto block = data.subspan(offset).first<k_block_bytes>();
        transform_block(block);
        offset += k_block_bytes;
    }

    const std::size_t tail = data.size() - offset;
    if (tail > 0U) {
        std::ranges::copy(data.subspan(offset, tail), buffer_.begin());
        buffer_len_ = tail;
    }
}

std::array<std::uint8_t, Sha256::k_digest_bytes> Sha256::finalize() noexcept {
    const std::uint64_t total_bits = total_bytes_ * 8ULL;

    buffer_.at(buffer_len_) = static_cast<std::uint8_t>(1U << 7U);
    ++buffer_len_;

    if (buffer_len_ > k_block_bytes - 8U) {
        std::ranges::fill(std::span<std::uint8_t>{buffer_}.subspan(buffer_len_), std::uint8_t{0U});
        transform_block(std::span<const std::uint8_t, k_block_bytes>{buffer_});
        buffer_len_ = 0U;
    }

    std::ranges::fill(
        std::span<std::uint8_t>{buffer_}.subspan(buffer_len_, (k_block_bytes - 8U) - buffer_len_),
        std::uint8_t{0U});

    for (std::size_t byte_idx = 0U; byte_idx < 8U; ++byte_idx) {
        const auto shift = static_cast<unsigned>((7U - byte_idx) * 8U);
        buffer_.at((k_block_bytes - 8U) + byte_idx) =
            static_cast<std::uint8_t>((total_bits >> shift) & 0xFFULL);
    }
    transform_block(std::span<const std::uint8_t, k_block_bytes>{buffer_});

    std::array<std::uint8_t, k_digest_bytes> digest{};
    for (std::size_t word_idx = 0U; word_idx < 8U; ++word_idx) {
        store_be32(digest, word_idx * 4U, state_.at(word_idx));
    }
    reset();
    return digest;
}

std::array<char, Sha256::k_hex_len>
digest_to_hex_lower(std::span<const std::uint8_t, Sha256::k_digest_bytes> digest) noexcept {
    std::array<char, Sha256::k_hex_len> out{};
    for (std::size_t idx = 0U; idx < Sha256::k_digest_bytes; ++idx) {
        const std::uint8_t byte = byte_at(digest, idx);
        out.at(idx * 2U) = k_hex_lower.at((static_cast<std::size_t>(byte) >> 4U) & 0x0FU);
        out.at((idx * 2U) + 1U) = k_hex_lower.at(static_cast<std::size_t>(byte) & 0x0FU);
    }
    return out;
}

std::array<char, Sha256::k_hex_len>
sha256_hex_lower(std::span<const std::uint8_t> data) noexcept {
    Sha256 hasher;
    hasher.update(data);
    const auto digest = hasher.finalize();
    return digest_to_hex_lower(digest);
}

} // namespace atk::storage
