#pragma once

// ============================================================================
// 上行自同步帧解析器（DL16_PROTOCOL.md §3.2、SPEC REQ-PROTO-05）
//
// 帧格式：0x0A | order(1..6) | len16(LE) | payload[len] | 0x00 | 0x0B
// 工作在调用方提供的固定缓冲上，解析过程零堆分配；残片容量固定为单次传输大小
// （默认 16384 字节），超限返回 ProtoError::corrupt_stream。
// ============================================================================

#include "proto/constants.hpp"
#include "proto/error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <type_traits>

namespace atk::proto {

struct UpstreamFrame {
    std::uint8_t order{0U};
    std::span<const std::uint8_t> payload;
};

struct ParsedFrameMatch {
    UpstreamFrame frame;
    std::size_t frame_len{0U};
};

class FrameParser {
public:
    static constexpr std::size_t k_default_residual_capacity = k_async_transfer_size;
    static constexpr std::size_t k_required_buffer_size = k_default_residual_capacity * 2U;

    // work_buffer.size() 必须 >= residual_capacity * 2，否则视为契约破坏并 abort。
    explicit FrameParser(std::span<std::uint8_t> work_buffer,
                         std::size_t residual_capacity = k_default_residual_capacity) noexcept;

    void reset() noexcept;

    [[nodiscard]] std::size_t residual_size() const noexcept {
        return residual_len_;
    }

    [[nodiscard]] std::size_t residual_capacity() const noexcept {
        return residual_capacity_;
    }

    // 逐块喂入反交织后的上行字节流，每解析出一帧即回调 on_frame(UpstreamFrame)。
    // 回调可返回 void，或返回 bool（返回 false 表示立即停止本轮解析）。
    template <typename Callback>
    [[nodiscard]] std::expected<void, ProtoError> feed(std::span<const std::uint8_t> chunk,
                                                       const Callback& on_frame) noexcept {
        if (chunk.empty()) {
            return {};
        }

        bool stopped = false;
        for (std::size_t offset = 0U; offset < chunk.size() && !stopped;
             offset += residual_capacity_) {
            const std::size_t slice_len = std::min(residual_capacity_, chunk.size() - offset);
            const auto slice_res =
                feed_slice(chunk.subspan(offset, slice_len), on_frame, stopped);
            if (!slice_res.has_value()) {
                return std::unexpected(slice_res.error());
            }
        }
        return {};
    }

private:
    [[nodiscard]] static std::optional<ParsedFrameMatch>
    try_parse_at(std::span<const std::uint8_t> data, std::size_t offset) noexcept;

    [[nodiscard]] std::size_t append_slice(std::span<const std::uint8_t> slice) noexcept;

    [[nodiscard]] std::expected<void, ProtoError>
    commit_residual(std::size_t total_len, std::size_t last_consumed) noexcept;

    template <typename Callback>
    [[nodiscard]] std::expected<void, ProtoError> feed_slice(std::span<const std::uint8_t> slice,
                                                             const Callback& on_frame,
                                                             bool& stopped) noexcept {
        const std::size_t total_len = append_slice(slice);
        const std::span<const std::uint8_t> view = work_buffer_.first(total_len);

        std::size_t pos = 0U;
        std::size_t last_consumed = 0U;
        while (pos < total_len) {
            const auto match = try_parse_at(view, pos);
            if (!match.has_value()) {
                pos += 1U;
                continue;
            }
            pos += match->frame_len;
            last_consumed = pos;
            if constexpr (std::is_same_v<std::invoke_result_t<const Callback&, UpstreamFrame>,
                                         bool>) {
                if (!on_frame(match->frame)) {
                    stopped = true;
                    residual_len_ = 0U;
                    return {};
                }
            } else {
                on_frame(match->frame);
            }
        }
        return commit_residual(total_len, last_consumed);
    }

    std::span<std::uint8_t> work_buffer_;
    std::size_t residual_capacity_{0U};
    std::size_t residual_len_{0U};
};

} // namespace atk::proto
