#include "proto/frame_parser.hpp"

#include "proto/constants.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <optional>
#include <span>

namespace atk::proto {

FrameParser::FrameParser(std::span<std::uint8_t> work_buffer,
                         std::size_t residual_capacity) noexcept
    : work_buffer_(work_buffer), residual_capacity_(residual_capacity) {
    if (residual_capacity_ == 0U || work_buffer_.size() < residual_capacity_ * 2U) {
        std::abort();
    }
}

void FrameParser::reset() noexcept {
    residual_len_ = 0U;
}

// 热路径：Stream 采集时每 16 KiB 传输都会进入本函数扫描帧头；
// 用 data() 直接索引而不是逐字节 subspan，避免 ASan 构建下的额外开销。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
std::optional<ParsedFrameMatch> FrameParser::try_parse_at(std::span<const std::uint8_t> data,
                                                          std::size_t offset) noexcept {
    const std::size_t remaining = data.size() - offset;
    if (remaining <= k_upstream_frame_overhead) {
        return std::nullopt;
    }
    const auto* base = data.data();
    if (base[offset] != k_frame_header) {
        return std::nullopt;
    }

    const std::uint8_t order = base[offset + 1U];
    if (order < k_order_min || order > k_order_max) {
        return std::nullopt;
    }

    const std::size_t payload_len = static_cast<std::size_t>(base[offset + 2U]) |
                                    (static_cast<std::size_t>(base[offset + 3U]) << 8U);
    if (payload_len == 0U) {
        return std::nullopt;
    }

    const std::size_t frame_len = payload_len + k_upstream_frame_overhead;
    if (frame_len > remaining) {
        return std::nullopt;
    }

    const std::size_t trailer_pos = offset + k_upstream_header_len + payload_len;
    if (base[trailer_pos] != k_upstream_trailer_zero || base[trailer_pos + 1U] != k_frame_trailer) {
        return std::nullopt;
    }

    return ParsedFrameMatch{
        .frame = UpstreamFrame{
            .order = order,
            .payload = data.subspan(offset + k_upstream_header_len, payload_len),
        },
        .frame_len = frame_len,
    };
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

std::size_t FrameParser::append_slice(std::span<const std::uint8_t> slice) noexcept {
    std::ranges::copy(slice, work_buffer_.subspan(residual_len_).begin());
    return residual_len_ + slice.size();
}

std::expected<void, ProtoError> FrameParser::commit_residual(std::size_t total_len,
                                                             std::size_t last_consumed) noexcept {
    const std::size_t remaining = total_len - last_consumed;
    if (remaining > residual_capacity_) {
        residual_len_ = 0U;
        return std::unexpected(ProtoError::corrupt_stream);
    }
    if (remaining > 0U && last_consumed > 0U) {
        std::memmove(work_buffer_.data(), work_buffer_.subspan(last_consumed).data(), remaining);
    }
    residual_len_ = remaining;
    return {};
}

} // namespace atk::proto
