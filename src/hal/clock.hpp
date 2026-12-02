#pragma once

// ============================================================================
// 单调时钟抽象（支持真实时钟与确定性虚拟时钟，供 capture 状态机与 replay 使用）
// ============================================================================

#include <chrono>
#include <cstdint>

namespace atk::hal {

class Clock {
public:
    virtual ~Clock() = default;

    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    Clock(Clock&&) = delete;
    Clock& operator=(Clock&&) = delete;

    // 返回单调递增的微秒时间戳。
    [[nodiscard]] virtual std::uint64_t now_us() const noexcept = 0;

    // 等待指定毫秒（真实时钟阻塞，虚拟时钟推进当前时间）。
    virtual void sleep_ms(std::uint32_t duration_ms) noexcept = 0;

protected:
    Clock() = default;
};

class SteadyClock final : public Clock {
public:
    SteadyClock() noexcept;

    [[nodiscard]] std::uint64_t now_us() const noexcept override;
    void sleep_ms(std::uint32_t duration_ms) noexcept override;

private:
    std::chrono::steady_clock::time_point epoch_;
};

class VirtualClock final : public Clock {
public:
    explicit VirtualClock(std::uint64_t initial_us = 0ULL) noexcept;

    [[nodiscard]] std::uint64_t now_us() const noexcept override;
    void sleep_ms(std::uint32_t duration_ms) noexcept override;

    void advance_us(std::uint64_t delta_us) noexcept;
    void advance_ms(std::uint32_t delta_ms) noexcept;

private:
    std::uint64_t current_us_{0ULL};
};

} // namespace atk::hal
