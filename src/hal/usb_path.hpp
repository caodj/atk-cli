#pragma once

// ============================================================================
// USB 端口路径格式化（SPEC §5.2 第 0 条）
//
// 路径形如 "1-2"、"3-1.4"，由总线号与端口链生成，与 sysfs 设备名一致；
// 纯函数，不依赖 libusb，可离线单测。
// ============================================================================

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace atk::hal {

// USB 3.0 规范允许的最大端口链深度（libusb_get_port_numbers 上限）。
inline constexpr std::size_t k_max_usb_port_depth = 7U;

struct UsbPath {
    // "255-" + 7 × "255." 去掉末尾 '.'，最长 31 字节。
    static constexpr std::size_t k_capacity = 32U;

    std::array<char, k_capacity> text{};
    std::size_t length{0U};

    [[nodiscard]] std::string_view view() const noexcept {
        return std::string_view{text.data(), length};
    }
};

// 端口链为空或深度超过 k_max_usb_port_depth 时返回 nullopt。
[[nodiscard]] std::optional<UsbPath> format_usb_path(std::uint8_t bus,
                                                     std::span<const std::uint8_t> ports) noexcept;

} // namespace atk::hal
