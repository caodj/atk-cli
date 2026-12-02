// ============================================================================
// USB 端口路径格式化（SPEC §5.2 第 0 条）：与 sysfs 设备名一致的 "bus-port.port" 形式
// ============================================================================

#include "check.hpp"
#include "hal/usb_path.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <span>

namespace {

void check_path(std::uint8_t bus, std::span<const std::uint8_t> ports, std::string_view expected,
                const char* message) {
    const auto path = atk::hal::format_usb_path(bus, ports);
    atk::test::check(path.has_value() && path->view() == expected, message);
}

} // namespace

int main() {
    const std::array<std::uint8_t, 1U> single = {2U};
    check_path(1U, single, "1-2", "root-port device formats as bus-port");

    const std::array<std::uint8_t, 2U> hub = {1U, 4U};
    check_path(3U, hub, "3-1.4", "device behind a hub joins ports with '.'");

    const std::array<std::uint8_t, 7U> deepest = {255U, 255U, 255U, 255U, 255U, 255U, 255U};
    check_path(255U, deepest, "255-255.255.255.255.255.255.255",
               "maximum depth and values fit in capacity");

    atk::test::check(!atk::hal::format_usb_path(1U, {}).has_value(),
                     "empty port chain is rejected (root hub)");
    const std::array<std::uint8_t, 8U> too_deep{};
    atk::test::check(!atk::hal::format_usb_path(1U, too_deep).has_value(),
                     "port chain deeper than 7 is rejected");

    static_cast<void>(std::puts("test_hal_usb_path: ok"));
    return 0;
}
