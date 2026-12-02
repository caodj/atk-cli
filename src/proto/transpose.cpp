#include "proto/transpose.hpp"

#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::proto {
namespace {

constexpr std::uint8_t k_max_bit_offset = 7U; // DL16_PROTOCOL.md §6, §7.2（skip_bits & 7 位偏移上限）
constexpr std::size_t k_bits_per_byte = 8U;   // 纯数学/单位常量（每字节 8 比特），非协议常量

[[nodiscard]] std::uint8_t byte_at(std::span<const std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

[[nodiscard]] std::uint16_t& sample_at(std::span<std::uint16_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

[[nodiscard]] std::expected<void, ProtoError>
validate_channel_streams(const std::array<ChannelBitStream, k_channel_count>& channels,
                         std::uint64_t start_sample, std::size_t sample_count) noexcept {
    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        const ChannelBitStream& stream = channels.at(ch_idx);
        if (!stream.enabled) {
            continue;
        }
        if (stream.bit_offset > k_max_bit_offset) {
            return std::unexpected(ProtoError::invalid_argument);
        }
        const std::uint64_t available_bits =
            static_cast<std::uint64_t>(stream.bytes.size()) * k_bits_per_byte;
        const std::uint64_t required_bits =
            static_cast<std::uint64_t>(stream.bit_offset) + start_sample + sample_count;
        if (required_bits > available_bits) {
            return std::unexpected(ProtoError::buffer_too_small);
        }
    }
    return {};
}

[[nodiscard]] std::uint8_t load_aligned_octet(std::span<const std::uint8_t> bytes,
                                              std::size_t byte_idx,
                                              std::uint8_t bit_shift) noexcept {
    if (bit_shift == 0U) {
        return byte_at(bytes, byte_idx);
    }
    const std::uint32_t low_byte = byte_at(bytes, byte_idx);
    const std::uint32_t high_byte = byte_at(bytes, byte_idx + 1U);
    const std::uint32_t combined = low_byte | (high_byte << k_bits_per_byte);
    return static_cast<std::uint8_t>((combined >> bit_shift) & 0xFFU);
}

void scatter_channel_bits(const ChannelBitStream& stream, std::uint16_t channel_mask,
                          std::uint64_t start_sample,
                          std::span<std::uint16_t> out_samples) noexcept {
    const std::uint64_t base_bit = start_sample + stream.bit_offset;
    const std::size_t total = out_samples.size();
    const auto bit_shift = static_cast<std::uint8_t>(base_bit & 7U);

    std::size_t sample_idx = 0U;
    auto byte_idx = static_cast<std::size_t>(base_bit >> 3U);

    for (; sample_idx + k_bits_per_byte <= total; sample_idx += k_bits_per_byte, ++byte_idx) {
        const std::uint8_t octet = load_aligned_octet(stream.bytes, byte_idx, bit_shift);
        if (octet == 0U) {
            continue;
        }
        for (std::size_t bit_idx = 0U; bit_idx < k_bits_per_byte; ++bit_idx) {
            if ((octet & (1U << bit_idx)) != 0U) {
                std::uint16_t& target = sample_at(out_samples, sample_idx + bit_idx);
                target = static_cast<std::uint16_t>(target | channel_mask);
            }
        }
    }

    for (; sample_idx < total; ++sample_idx) {
        const std::uint64_t abs_bit = base_bit + sample_idx;
        const auto tail_byte = static_cast<std::size_t>(abs_bit >> 3U);
        const auto tail_shift = static_cast<std::uint8_t>(abs_bit & 7U);
        if ((byte_at(stream.bytes, tail_byte) & (1U << tail_shift)) != 0U) {
            std::uint16_t& target = sample_at(out_samples, sample_idx);
            target = static_cast<std::uint16_t>(target | channel_mask);
        }
    }
}

} // namespace

std::expected<void, ProtoError>
transpose_chunk(const std::array<ChannelBitStream, k_channel_count>& channels,
                std::uint64_t start_sample, std::span<std::uint16_t> out_samples) noexcept {
    const auto valid = validate_channel_streams(channels, start_sample, out_samples.size());
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }

    std::ranges::fill(out_samples, std::uint16_t{0U});
    if (out_samples.empty()) {
        return {};
    }

    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        if (!channels.at(ch_idx).enabled) {
            continue;
        }
        const auto mask = static_cast<std::uint16_t>(1U << ch_idx);
        scatter_channel_bits(channels.at(ch_idx), mask, start_sample, out_samples);
    }
    return {};
}

} // namespace atk::proto
