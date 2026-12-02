// ============================================================================
// proto/transpose 单测（SPEC REQ-STOR-01）
//
// 覆盖：16 通道全开、单通道、非连续通道、非零位偏移（0..7）、跨分块边界、错误守卫。
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace {

[[nodiscard]] std::uint32_t next_prng(std::uint32_t& state) noexcept {
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

// 按 LSB-first 将期望的 u16 样本序列打包到各通道位流中（可带非零前导位偏移）
void pack_channel_bitstream(std::span<const std::uint16_t> samples, std::uint8_t channel,
                            std::uint8_t bit_offset, std::vector<std::uint8_t>& out_bytes) {
    const std::size_t total_bits = samples.size() + bit_offset;
    out_bytes.assign((total_bits + 7U) / 8U, 0U);

    // 填充前导偏移位为杂波 1，验证转置不会误读前导垃圾位
    for (std::size_t pad = 0U; pad < bit_offset; ++pad) {
        std::uint8_t& byte = out_bytes.at(pad >> 3U);
        byte = static_cast<std::uint8_t>(byte | (1U << (pad & 7U)));
    }

    const auto mask = static_cast<std::uint16_t>(1U << channel);
    for (std::size_t sample_idx = 0U; sample_idx < samples.size(); ++sample_idx) {
        if ((samples.subspan(sample_idx, 1U).front() & mask) != 0U) {
            const std::size_t abs_bit = sample_idx + bit_offset;
            std::uint8_t& byte = out_bytes.at(abs_bit >> 3U);
            byte = static_cast<std::uint8_t>(byte | (1U << (abs_bit & 7U)));
        }
    }
}

void verify_transpose_scenario(std::uint16_t enabled_mask,
                               const std::array<std::uint8_t, atk::proto::k_channel_count>& offsets,
                               std::size_t total_samples, std::size_t chunk_size,
                               std::uint32_t seed) {
    std::uint32_t prng_state = seed;
    std::vector<std::uint16_t> expected(total_samples);
    for (std::uint16_t& sample : expected) {
        sample = static_cast<std::uint16_t>(next_prng(prng_state) & enabled_mask);
    }

    std::array<std::vector<std::uint8_t>, atk::proto::k_channel_count> storage{};
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    for (std::uint8_t ch_idx = 0U; ch_idx < atk::proto::k_channel_count; ++ch_idx) {
        if ((enabled_mask & static_cast<std::uint16_t>(1U << ch_idx)) == 0U) {
            continue;
        }
        pack_channel_bitstream(expected, ch_idx, offsets.at(ch_idx), storage.at(ch_idx));
        streams.at(ch_idx) = atk::proto::ChannelBitStream{
            .bytes = storage.at(ch_idx),
            .bit_offset = offsets.at(ch_idx),
            .enabled = true,
        };
    }

    std::vector<std::uint16_t> chunk_out(chunk_size, 0xFFFFU);
    {
        const atk::core::SealGuard guard;
        for (std::size_t start = 0U; start < total_samples; start += chunk_size) {
            const std::size_t len = std::min(chunk_size, total_samples - start);
            const std::span<std::uint16_t> out_slice{chunk_out.data(), len};
            const auto res = atk::proto::transpose_chunk(streams, start, out_slice);
            atk::test::check(res.has_value(), "transpose_chunk must succeed");
            for (std::size_t idx = 0U; idx < len; ++idx) {
                atk::test::check(out_slice.subspan(idx, 1U).front() == expected.at(start + idx),
                                 "transposed sample must match expected bitmask");
            }
        }
    }
}

void test_all_scenarios() {
    const std::array<std::uint8_t, atk::proto::k_channel_count> zero_offsets{};
    std::array<std::uint8_t, atk::proto::k_channel_count> varied_offsets{};
    for (std::size_t idx = 0U; idx < varied_offsets.size(); ++idx) {
        varied_offsets.at(idx) = static_cast<std::uint8_t>(idx % 8U);
    }

    // 1. 16 通道全开，0 偏移，整块转置
    verify_transpose_scenario(0xFFFFU, zero_offsets, 257U, 257U, 101U);

    // 2. 单通道（CH7），非零偏移（7），跨非对齐分块边界（chunk_size=13）
    verify_transpose_scenario(static_cast<std::uint16_t>(1U << 7U), varied_offsets, 199U, 13U,
                              202U);

    // 3. 非连续通道（CH0, CH5, CH11, CH15），各自不同非零位偏移，跨分块边界（chunk_size=17）
    const auto sparse_mask =
        static_cast<std::uint16_t>((1U << 0U) | (1U << 5U) | (1U << 11U) | (1U << 15U));
    verify_transpose_scenario(sparse_mask, varied_offsets, 300U, 17U, 303U);

    // 4. 16 通道全开 + 混合 0..7 位偏移 + 极小分块（3、1）
    verify_transpose_scenario(0xFFFFU, varied_offsets, 131U, 3U, 404U);
    verify_transpose_scenario(0xFFFFU, varied_offsets, 131U, 1U, 505U);
}

void test_error_guards() {
    const std::array<std::uint8_t, 2U> raw = {0xAAU, 0x55U};
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    streams.at(0) = atk::proto::ChannelBitStream{.bytes = raw, .bit_offset = 8U, .enabled = true};

    std::array<std::uint16_t, 4U> out{};
    const auto bad_off = atk::proto::transpose_chunk(streams, 0ULL, out);
    atk::test::check(!bad_off.has_value() &&
                         bad_off.error() == atk::proto::ProtoError::invalid_argument,
                     "bit_offset > 7 must fail");

    // 2 bytes = 16 bits; offset 5 -> 最多 11 采样，请求 12 采样必须报 buffer_too_small
    streams.at(0).bit_offset = 5U;
    std::array<std::uint16_t, 12U> out12{};
    const auto short_res = atk::proto::transpose_chunk(streams, 0ULL, out12);
    atk::test::check(!short_res.has_value() &&
                         short_res.error() == atk::proto::ProtoError::buffer_too_small,
                     "insufficient channel bits must fail with buffer_too_small");

    // 请求 11 采样正好成功
    std::array<std::uint16_t, 11U> out11{};
    atk::test::check(atk::proto::transpose_chunk(streams, 0ULL, out11).has_value(),
                     "exact bit boundary 11 samples must succeed");
}

} // namespace

int main() {
    test_all_scenarios();
    test_error_guards();
    static_cast<void>(std::puts("test_proto_transpose: ok"));
    return 0;
}
