#pragma once

// ============================================================================
// 非采集类设备操作：识别（list）、PWM（pwm）、复位（reset）（SPEC §5.2 第 1–3 条）
//
// 每个操作都是 open → 握手（0x87 0 → 0x87 1）→ 操作 → close 的完整会话：
// - identify_device / apply_pwm 结束时不发 0x87 0、不发 0x18，FPGA 保持唤醒、PWM 持续输出
//   （REQ-HAL-01、DL16_PROTOCOL.md §8.3）；
// - 只有 reset_device 才关闭两路 PWM 并发 0x87 0 让 FPGA 休眠。
// ============================================================================

#include "capture/capture.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"

#include <cstdint>
#include <expected>
#include <span>

namespace atk::capture {

// 打开设备并握手，返回识别信息后关闭。
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
identify_device(hal::Transport& transport, hal::Clock& clock) noexcept;

// 握手后下发一条 0x17 PWM 载荷（由 proto::encode_pwm_enable / encode_pwm_disable 生成）。
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
apply_pwm(hal::Transport& transport, hal::Clock& clock,
          std::span<const std::uint8_t> pwm_payload) noexcept;

// 握手后执行 0x15 停止 → 关闭 PWM1、PWM0 → 0x87 0 休眠 → 有界排空 → clear_halt，
// usb_reset 为 true 时最后再做 USB 总线级复位。
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
reset_device(hal::Transport& transport, hal::Clock& clock, bool usb_reset) noexcept;

} // namespace atk::capture
