#pragma once

// ============================================================================
// 通道打包位流分块转置（SPEC REQ-STOR-01）
//
// 纯函数：将各通道 1-bit LSB-first 打包位流（含 0..7 比特内偏移）
// 按切片转置为 uint16_t 样本数组（bit ch = CHch，未启用通道位恒为 0）。
// ============================================================================

#include "proto/constants.hpp"
#include "proto/error.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::proto {

struct ChannelBitStream {
    std::span<const std::uint8_t> bytes;
    std::uint8_t bit_offset{0U}; // 有效范围 0..7（skip_bits & 7）
    bool enabled{false};
};

// 将 [start_sample, start_sample + out_samples.size()) 区间转置为 u16 采样切片。
[[nodiscard]] std::expected<void, ProtoError>
transpose_chunk(const std::array<ChannelBitStream, k_channel_count>& channels,
                std::uint64_t start_sample, std::span<std::uint16_t> out_samples) noexcept;

} // namespace atk::proto
