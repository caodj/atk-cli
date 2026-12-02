#include "hal/usb_path.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <system_error>

namespace atk::hal {
namespace {

[[nodiscard]] bool append_number(UsbPath& path, std::uint8_t value) noexcept {
    const std::span<char> rest = std::span<char>{path.text}.subspan(path.length);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(rest.data(), rest.data() + rest.size(), value);
    if (res.ec != std::errc{}) {
        return false;
    }
    path.length += static_cast<std::size_t>(res.ptr - rest.data());
    return true;
}

[[nodiscard]] bool append_char(UsbPath& path, char value) noexcept {
    if (path.length >= path.text.size()) {
        return false;
    }
    path.text.at(path.length) = value;
    ++path.length;
    return true;
}

} // namespace

std::optional<UsbPath> format_usb_path(std::uint8_t bus,
                                       std::span<const std::uint8_t> ports) noexcept {
    if (ports.empty() || ports.size() > k_max_usb_port_depth) {
        return std::nullopt;
    }
    UsbPath path{};
    if (!append_number(path, bus) || !append_char(path, '-')) {
        return std::nullopt;
    }
    bool first = true;
    for (const std::uint8_t port : ports) {
        if (!first && !append_char(path, '.')) {
            return std::nullopt;
        }
        first = false;
        if (!append_number(path, port)) {
            return std::nullopt;
        }
    }
    return path;
}

} // namespace atk::hal
