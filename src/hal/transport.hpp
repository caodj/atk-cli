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

    [[nodiscard]] virtual std::string_view device_usb_path() const noexcept = 0;
    [[nodiscard]] virtual std::string_view last_error_detail() const noexcept = 0;

protected:
    Transport() = default;
};

} // namespace atk::hal
