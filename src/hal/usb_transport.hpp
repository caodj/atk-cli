#pragma once

// ============================================================================
// libusb-1.0 真机 Transport（SPEC REQ-ARCH-07、REQ-HAL-01..06）
//
// - 设备以 USB 端口路径选择（SPEC §5.2 第 0 条），不用 bus:addr 与序列号；
// - 握手阶段 read() 为同步批量读，长度取调用方缓冲长度：DL16 的应答是满包
//   （MCU 512 字节、FPGA 2048 字节），缓冲大于应答时要等到超时才返回；
// - begin_acquisition(transfer_count) 预分配异步 IN 传输池（REQ-HAL-03：Buffer ≥ 16、
//   Stream ≥ 32 个 16 KiB）并启动独立事件线程，
//   此后 read() 按提交顺序取回已完成的传输并立即重新提交（REQ-HAL-03）；
// - cancel_all() 取消全部在途传输并在 1 s 内等待回调完成，此后 read() 退化为
//   同步批量读，供 ABORT_AND_FLUSH 有界排空（REQ-HAL-01）；
// - 所有 USB 调用均带显式非零超时（REQ-HAL-04）。
// - libusb 类型只出现在 .cpp 中（pimpl），上层无需链接 libusb 头文件。
// ============================================================================

#include "hal/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace atk::hal {

struct UsbDeviceEntry {
    std::string usb_path;
    std::uint8_t bus{0U};
    std::uint8_t address{0U};
};

// 枚举所有 VID/PID 匹配的设备（只读描述符，不打开设备、不发任何指令）。
[[nodiscard]] std::expected<std::vector<UsbDeviceEntry>, HalError> enumerate_usb_devices() noexcept;

class UsbTransport final : public Transport {
  public:
    explicit UsbTransport(std::string_view usb_path) noexcept;
    ~UsbTransport() override;

    UsbTransport(const UsbTransport&) = delete;
    UsbTransport& operator=(const UsbTransport&) = delete;
    UsbTransport(UsbTransport&&) = delete;
    UsbTransport& operator=(UsbTransport&&) = delete;

    [[nodiscard]] std::expected<void, HalError> open() noexcept override;
    [[nodiscard]] std::expected<void, HalError> close() noexcept override;

    [[nodiscard]] std::expected<void, HalError> write(std::span<const std::uint8_t> data,
                                                      std::uint32_t timeout_ms) noexcept override;

    [[nodiscard]] std::expected<std::size_t, HalError>
    read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept override;

    void cancel_all() noexcept override;

    [[nodiscard]] std::expected<void, HalError> drain(std::uint32_t read_timeout_ms,
                                                      std::size_t max_reads) noexcept override;

    [[nodiscard]] std::expected<void, HalError>
    begin_acquisition(std::size_t transfer_count) noexcept override;
    [[nodiscard]] std::expected<void, HalError> clear_halt() noexcept override;
    [[nodiscard]] std::expected<void, HalError> usb_reset() noexcept override;

    [[nodiscard]] std::string_view device_usb_path() const noexcept override;
    [[nodiscard]] std::string_view last_error_detail() const noexcept override;

    // open() 成功后读取的 iSerialNumber 字符串（读取失败时为空）；close() 后仍保留。
    [[nodiscard]] std::string_view usb_serial() const noexcept;

    struct Impl;

  private:
    std::unique_ptr<Impl> impl_;
};

} // namespace atk::hal
