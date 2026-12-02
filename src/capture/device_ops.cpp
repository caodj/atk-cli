#include "capture/device_ops.hpp"

#include "capture/capture.hpp"
#include "capture/link.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame_parser.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::capture {
namespace {

using detail::k_max_drain_reads;
using detail::k_sync_read_timeout_ms;
using detail::LinkIo;
using detail::make_error;
using detail::map_hal_error;

constexpr std::uint32_t k_pwm_settle_ms = 30U; // DL16_PROTOCOL.md §5.3 第 6 步（关 PWM 后等 30 ms）
constexpr std::uint64_t k_reset_drain_max_us =
    3'000'000ULL; // SPEC §5.2 第 2 条（reset 总时长 ≤ 3 s）

// 打开传输层、握手、执行 op，最后无论成败都关闭传输层。
template <typename Operation>
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
run_session(hal::Transport& transport, hal::Clock& clock, const Operation& operation) noexcept {
    detail::LinkBuffers buffers{};
    buffers.allocate();
    proto::FrameParser parser{buffers.parser_work};
    const LinkIo link{
        .transport = &transport,
        .clock = &clock,
        .io_buffers = &buffers,
        .parser = &parser,
    };

    const auto open_res = transport.open();
    if (!open_res.has_value()) {
        return std::unexpected(
            map_hal_error(open_res.error(), transport, "failed to open transport"));
    }
    auto identity = detail::perform_handshake(link);
    if (identity.has_value()) {
        const auto op_res = operation(link);
        if (!op_res.has_value()) {
            identity = std::unexpected(op_res.error());
        }
    }
    const bool closed_ok = transport.close().has_value();
    static_cast<void>(closed_ok);
    return identity;
}

[[nodiscard]] std::expected<void, CaptureError> send_pwm_off(const LinkIo& link,
                                                             std::uint8_t channel) noexcept {
    const auto payload = proto::encode_pwm_disable(channel);
    if (!payload.has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::internal, "invalid PWM channel"));
    }
    return detail::send_fpga_cmd(link, proto::k_fpga_op_pwm, *payload);
}

// 有界排空：每次同步读 50 ms，遇空包或超时即停，最多 1000 次且总时长 ≤ 3 s。
void bounded_drain(const LinkIo& link) noexcept {
    const std::uint64_t start_us = link.clock->now_us();
    for (std::size_t iter = 0U; iter < k_max_drain_reads; ++iter) {
        if (link.clock->now_us() - start_us >= k_reset_drain_max_us) {
            return;
        }
        const auto read_res =
            link.transport->read(link.io_buffers->rx_wire, k_sync_read_timeout_ms);
        if (!read_res.has_value() || *read_res == 0U) {
            return;
        }
    }
}

[[nodiscard]] std::expected<void, CaptureError> run_reset_sequence(const LinkIo& link) noexcept {
    // 握手已发过 0x87 1；以下顺序见 SPEC §5.2 第 2 条，上游 CloseAllPWM 先关 PWM1 再关 PWM0。
    if (auto res = detail::send_fpga_cmd(link, proto::k_fpga_op_stop, {}); !res.has_value()) {
        return res;
    }
    if (auto res = send_pwm_off(link, 1U); !res.has_value()) {
        return res;
    }
    if (auto res = send_pwm_off(link, 0U); !res.has_value()) {
        return res;
    }
    link.clock->sleep_ms(k_pwm_settle_ms);
    const std::array<std::uint8_t, 1U> dormant_arg = {proto::k_mcu_reset_dormant};
    if (auto res = detail::send_mcu_cmd(link, proto::k_mcu_op_reset_state, dormant_arg);
        !res.has_value()) {
        return res;
    }
    link.transport->cancel_all();
    bounded_drain(link);
    const auto halt_res = link.transport->clear_halt();
    if (!halt_res.has_value()) {
        return std::unexpected(
            map_hal_error(halt_res.error(), *link.transport, "failed to clear endpoint halt"));
    }
    return {};
}

} // namespace

std::expected<DeviceIdentity, CaptureError> identify_device(hal::Transport& transport,
                                                            hal::Clock& clock) noexcept {
    return run_session(
        transport, clock,
        [](const LinkIo&) noexcept -> std::expected<void, CaptureError> { return {}; });
}

std::expected<DeviceIdentity, CaptureError>
apply_pwm(hal::Transport& transport, hal::Clock& clock,
          std::span<const std::uint8_t> pwm_payload) noexcept {
    return run_session(transport, clock, [pwm_payload](const LinkIo& link) noexcept {
        return detail::send_fpga_cmd(link, proto::k_fpga_op_pwm, pwm_payload);
    });
}

std::expected<DeviceIdentity, CaptureError>
reset_device(hal::Transport& transport, hal::Clock& clock, bool usb_reset) noexcept {
    return run_session(
        transport, clock,
        [usb_reset](const LinkIo& link) noexcept -> std::expected<void, CaptureError> {
            auto res = run_reset_sequence(link);
            if (!res.has_value() || !usb_reset) {
                return res;
            }
            const auto reset_res = link.transport->usb_reset();
            if (!reset_res.has_value()) {
                return std::unexpected(
                    map_hal_error(reset_res.error(), *link.transport, "USB device reset failed"));
            }
            return {};
        });
}

} // namespace atk::capture
