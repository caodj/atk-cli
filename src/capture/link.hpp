#pragma once

// ============================================================================
// 设备链路公共工具（capture 与 device_ops 共用）
//
// - 下行 MCU / FPGA 指令组帧发送、上行块反交织与帧分发；
// - 握手：排空 → 0x81 MCU 版本 → 0x87 0 → 0x87 1（唤醒边沿）→ 0x10 读 order=2 设备信息
//   → 排空重复应答（DL16_PROTOCOL.md §5.3、§8.3、§12）；
// - 全部缓冲由 LinkBuffers 预分配，热路径内零堆分配。
// ============================================================================

#include "capture/capture.hpp"
#include "cli/exit_code.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"
#include "proto/frame_parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

namespace atk::capture::detail {

inline constexpr std::uint32_t k_cmd_timeout_ms = 100U;      // REQ-HAL-04
inline constexpr std::uint32_t k_sync_read_timeout_ms = 50U; // REQ-HAL-04
inline constexpr std::size_t k_max_drain_reads = 1000U;      // REQ-HAL-01
// 唤醒后 order=2 约 100 ms 内到达（2026-12-02 实测，DL16_PROTOCOL.md §12），留 8 × 50 ms。
inline constexpr std::size_t k_max_handshake_reads = 8U;

template <std::size_t Capacity>
std::size_t copy_text(std::array<char, Capacity>& dst, std::string_view src) noexcept {
    const std::size_t count = std::min(src.size(), Capacity);
    std::ranges::copy(src.substr(0U, count), dst.begin());
    return count;
}

[[nodiscard]] CaptureError make_error(cli::ErrorCode code, std::string_view message,
                                      std::string_view hint = {}) noexcept;

[[nodiscard]] CaptureError map_hal_error(hal::HalError err, const hal::Transport& transport,
                                         std::string_view fallback_msg) noexcept;

[[nodiscard]] std::size_t format_dotted_version(std::uint8_t major_ver, std::uint8_t minor_ver,
                                                std::span<char> out) noexcept;

struct LinkBuffers {
    std::vector<std::uint8_t> rx_wire;
    std::vector<std::uint8_t> rx_deinterleaved;
    std::vector<std::uint8_t> parser_work;
    std::array<std::uint8_t, proto::k_mcu_frame_size> tx_mcu{};
    std::array<std::uint8_t, proto::k_fpga_block_size> tx_fpga{};

    void allocate() noexcept;
};

struct LinkIo {
    hal::Transport* transport{nullptr};
    hal::Clock* clock{nullptr};
    LinkBuffers* io_buffers{nullptr};
    proto::FrameParser* parser{nullptr};
};

[[nodiscard]] std::expected<void, CaptureError>
send_mcu_cmd(const LinkIo& ctx, std::uint8_t opcode, std::span<const std::uint8_t> args) noexcept;

[[nodiscard]] std::expected<void, CaptureError>
send_fpga_cmd(const LinkIo& ctx, std::uint8_t opcode,
              std::span<const std::uint8_t> payload) noexcept;

template <typename Callback>
[[nodiscard]] std::expected<void, CaptureError>
feed_in_transfer(const LinkIo& ctx, std::size_t bytes_read, const Callback& on_frame) noexcept {
    // 契约 B6：<=512 字节为 MCU 短包；513..2047 丢弃；>=2048 截断为 2048 倍数并反交织
    if (bytes_read < proto::k_fpga_block_size) {
        return {};
    }
    const std::size_t aligned_len =
        (bytes_read / proto::k_fpga_block_size) * proto::k_fpga_block_size;
    const auto src = std::span<const std::uint8_t>{ctx.io_buffers->rx_wire}.first(aligned_len);
    const auto dst = std::span<std::uint8_t>{ctx.io_buffers->rx_deinterleaved}.first(aligned_len);
    if (!proto::convert_to_pc(src, dst).has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::usb_io, "failed to de-interleave block"));
    }
    const auto parse_res = ctx.parser->feed(dst, on_frame);
    if (!parse_res.has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::usb_io, "corrupt upstream frame stream"));
    }
    return {};
}

template <typename Callback>
[[nodiscard]] std::expected<void, CaptureError>
read_and_dispatch(const LinkIo& ctx, std::uint32_t timeout_ms, std::string_view io_err_msg,
                  const Callback& on_frame,
                  std::size_t max_len = proto::k_async_transfer_size) noexcept {
    // 握手阶段按应答长度同步读（满包应答不会提前结束传输），采集阶段读满一个传输。
    const auto rx = std::span<std::uint8_t>{ctx.io_buffers->rx_wire}.first(
        std::min(max_len, ctx.io_buffers->rx_wire.size()));
    const auto read_res = ctx.transport->read(rx, timeout_ms);
    if (core::interrupt_requested()) {
        return std::unexpected(
            make_error(cli::ErrorCode::interrupted, "capture interrupted by signal"));
    }
    if (!read_res.has_value()) {
        if (read_res.error() == hal::HalError::timeout) {
            return {};
        }
        return std::unexpected(map_hal_error(read_res.error(), *ctx.transport, io_err_msg));
    }
    return feed_in_transfer(ctx, *read_res, on_frame);
}

// 完整握手：MCU 版本校验、0x87 0 → 0x87 1 唤醒并排空、FPGA order=2 设备信息校验。
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
perform_handshake(const LinkIo& ctx) noexcept;

} // namespace atk::capture::detail
