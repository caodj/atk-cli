#pragma once

// ============================================================================
// HAL 抽象传输接口（SPEC REQ-ARCH-07）
//
// capture 层仅依赖本接口，可在 libusb 真实设备与离线 replay 之间无差别切换。
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::hal {

enum class HalError : std::uint8_t {
    timeout,
    io_error,
    replay_mismatch,
    replay_parse_error,
    no_device,
    device_busy,
    access_denied,
    not_open,
    buffer_too_small,
};

// 异步 IN 传输池规格（REQ-HAL-03；每传输 16 KiB，上游为 40 × 16 KiB，
// 见 usb_base.h:L20-L22）：Buffer 模式 ≥ 16 个、Stream 模式 ≥ 32 个。
inline constexpr std::size_t k_pool_transfer_count_buffer = 16U;
inline constexpr std::size_t k_pool_transfer_count_stream = 32U;

class Transport {
public:
    virtual ~Transport() = default;

    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;

    [[nodiscard]] virtual std::expected<void, HalError> open() noexcept = 0;
    [[nodiscard]] virtual std::expected<void, HalError> close() noexcept = 0;

    [[nodiscard]] virtual std::expected<void, HalError>
    write(std::span<const std::uint8_t> data, std::uint32_t timeout_ms) noexcept = 0;

    [[nodiscard]] virtual std::expected<std::size_t, HalError>
    read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept = 0;

    virtual void cancel_all() noexcept = 0;

    [[nodiscard]] virtual std::expected<void, HalError>
    drain(std::uint32_t read_timeout_ms, std::size_t max_reads) noexcept = 0;

    // 进入采集热路径前调用（在 SealGuard 之外）：真机启动异步 IN 传输池与事件线程。
    // 此前的握手阶段 read() 为按调用方缓冲长度的同步读（DL16_PROTOCOL.md §5.3）。
    // transfer_count 为池内 16 KiB 异步传输个数（REQ-HAL-03：Buffer ≥ 16、Stream ≥ 32）。
    [[nodiscard]] virtual std::expected<void, HalError>
    begin_acquisition(std::size_t transfer_count) noexcept {
        static_cast<void>(transfer_count);
        return {};
    }

    // 清除批量端点 STALL（仅 reset 使用；replay 无操作）。
    [[nodiscard]] virtual std::expected<void, HalError> clear_halt() noexcept {
        return {};
    }

    // USB 总线级设备复位（仅 reset --usb-reset 使用；replay 无操作）。
    [[nodiscard]] virtual std::expected<void, HalError> usb_reset() noexcept {
        return {};
    }

    [[nodiscard]] virtual std::string_view device_usb_path() const noexcept = 0;
    [[nodiscard]] virtual std::string_view last_error_detail() const noexcept = 0;

protected:
    Transport() = default;
};

} // namespace atk::hal
