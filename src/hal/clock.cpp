#include "hal/clock.hpp"

#include <chrono>
#include <cstdint>
#include <thread>

namespace atk::hal {

SteadyClock::SteadyClock() noexcept : epoch_(std::chrono::steady_clock::now()) {}

std::uint64_t SteadyClock::now_us() const noexcept {
    const auto elapsed = std::chrono::steady_clock::now() - epoch_;
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    return (micros > 0) ? static_cast<std::uint64_t>(micros) : 0ULL;
}

void SteadyClock::sleep_ms(std::uint32_t duration_ms) noexcept {
    if (duration_ms == 0U) {
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
}

VirtualClock::VirtualClock(std::uint64_t initial_us) noexcept : current_us_(initial_us) {}

std::uint64_t VirtualClock::now_us() const noexcept {
    return current_us_;
}

void VirtualClock::sleep_ms(std::uint32_t duration_ms) noexcept {
    advance_ms(duration_ms);
}

void VirtualClock::advance_us(std::uint64_t delta_us) noexcept {
    current_us_ += delta_us;
}

void VirtualClock::advance_ms(std::uint32_t delta_ms) noexcept {
    current_us_ += static_cast<std::uint64_t>(delta_ms) * 1000ULL;
}

} // namespace atk::hal
