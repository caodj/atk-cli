#pragma once

// ============================================================================
// 上行通道数据接收与 RLE 流式展开器（DL16_PROTOCOL.md §6、SPEC REQ-PROTO-04）
//
// - 使用调用方预分配的单通道位缓冲，热路径零堆分配；
// - 每通道位缓冲容量为 ceil((depth + 7) / 8) 字节（+7 容纳 skip_bits & 7 位偏移）；
// - 支持 RLE 流式展开、前导整字节 skip_bits / 8 丢弃、写满后尾部静默截断，
//   以及未收到 order=3 时单通道展开量 > 128 MiB 的严格守卫。
// ============================================================================

#include "proto/constants.hpp"
#include "proto/error.hpp"
#include "proto/transpose.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::proto {

// 计算单通道位缓冲所需字节数：ceil((depth + 7) / 8)。
// +7 用于容纳收尾移位对齐前的 0..7 比特内偏移（skip_bits & 7）。
[[nodiscard]] constexpr std::size_t channel_buffer_capacity(std::uint64_t depth) noexcept {
    if (depth == 0ULL) {
        return 0U;
    }
    return static_cast<std::size_t>((depth + 14ULL) / 8ULL);
}

class ChannelDataSink {
public:
    ChannelDataSink() noexcept = default;

    // 绑定启用通道的预分配位缓冲（每次新采集前重置后配置）。
    [[nodiscard]] std::expected<void, ProtoError>
    configure_channel(std::uint8_t channel, std::span<std::uint8_t> storage) noexcept;

    // 重置所有状态（不释放外部缓冲，仅清空计数与配置）。
    void reset() noexcept;

    // 应用 Buffer 模式 order=3 计算出的各通道 skip_bits（只允许调用一次）。
    [[nodiscard]] std::expected<void, ProtoError>
    apply_order3_skip_bits(const std::array<std::uint64_t, k_channel_count>& skip_bits) noexcept;

    // 喂入一帧 order=1 的完整 payload（payload[0]=ch, payload[1]=unused, payload[2..]=data）。
    [[nodiscard]] std::expected<void, ProtoError>
    feed_order1(std::span<const std::uint8_t> payload, bool is_rle) noexcept;

    // 直接按通道号喂入数据体（已剥离 2 字节前缀）。
    [[nodiscard]] std::expected<void, ProtoError>
    feed_channel_data(std::uint8_t channel, std::span<const std::uint8_t> data,
                      bool is_rle) noexcept;

    [[nodiscard]] bool channel_enabled(std::uint8_t channel) const noexcept;
    [[nodiscard]] std::size_t written_bytes(std::uint8_t channel) const noexcept;
    [[nodiscard]] std::uint8_t bit_offset(std::uint8_t channel) const noexcept;
    [[nodiscard]] std::uint64_t available_samples(std::uint8_t channel) const noexcept;
    [[nodiscard]] std::uint64_t captured_samples(std::uint64_t depth) const noexcept;
    [[nodiscard]] bool all_enabled_have_samples(std::uint64_t target_samples) const noexcept;
    [[nodiscard]] ChannelBitStream channel_stream(std::uint8_t channel) const noexcept;
    [[nodiscard]] std::array<ChannelBitStream, k_channel_count> all_channel_streams() const noexcept;

private:
    struct ChannelState {
        std::span<std::uint8_t> storage;
        std::size_t written{0U};
        std::uint64_t remaining_skip_bytes{0ULL};
        std::uint64_t expanded_before_order3{0ULL};
        std::uint8_t bit_offset{0U};
        bool enabled{false};
    };

    static void append_raw_bytes(ChannelState& state,
                                 std::span<const std::uint8_t> data) noexcept;
    static void append_repeated_byte(ChannelState& state, std::uint8_t value,
                                     std::size_t repeat_count) noexcept;
    [[nodiscard]] std::expected<void, ProtoError>
    feed_rle_bytes(ChannelState& state, std::span<const std::uint8_t> data) const noexcept;

    std::array<ChannelState, k_channel_count> channels_{};
    bool order3_applied_{false};
};

} // namespace atk::proto
