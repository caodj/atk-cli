#pragma once

// ============================================================================
// CLI 数值、单位与通道列表解析（SPEC REQ-CLI-04、§5.2）
//
// 全程整数精确换算，禁止用浮点换算采样序号；零堆分配，失败返回 std::expected。
// ============================================================================

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::cli {

enum class ParseError : std::uint8_t {
    empty,
    invalid_syntax,
    invalid_unit,
    negative_not_allowed,
    fractional_remainder,
    overflow,
    not_divisible,
    out_of_range,
    reversed_range,
    duplicate_channel,
};

[[nodiscard]] constexpr std::string_view to_string(ParseError err) noexcept {
    switch (err) {
    case ParseError::empty:
        return "empty";
    case ParseError::invalid_syntax:
        return "invalid_syntax";
    case ParseError::invalid_unit:
        return "invalid_unit";
    case ParseError::negative_not_allowed:
        return "negative_not_allowed";
    case ParseError::fractional_remainder:
        return "fractional_remainder";
    case ParseError::overflow:
        return "overflow";
    case ParseError::not_divisible:
        return "not_divisible";
    case ParseError::out_of_range:
        return "out_of_range";
    case ParseError::reversed_range:
        return "reversed_range";
    case ParseError::duplicate_channel:
        return "duplicate_channel";
    }
    return "unknown_parse_error";
}

// REQ-CLI-04 ①：解析计数值与频率（--rate / --samples / --freq / --limit / --glitch-max-samples）。
// 接受十进制 SI 后缀 k (10^3) / M (10^6) / G (10^9) 及可精确折算为整数的有限小数。
[[nodiscard]] std::expected<std::uint64_t, ParseError>
parse_si_u64(std::string_view text) noexcept;

// REQ-CLI-04 ②：解析容量参数（--max-bytes）。
// 同时接受十进制 k/M/G 与二进制 Ki/Mi/Gi（或 KiB/MiB/GiB），允许精确折算为整数的小数。
[[nodiscard]] std::expected<std::uint64_t, ParseError>
parse_capacity_bytes(std::string_view text) noexcept;

// REQ-CLI-04 ③：解析阈值与占空比（--threshold / --duty）的严格十进制小数为精确微单位定点整数
// （scale = 10^6，即 1.0 -> 1'000'000，避免二进制浮点舍入误差）。
inline constexpr unsigned k_decimal_micro_pow10 = 6U;
inline constexpr std::int64_t k_decimal_micro_scale = 1'000'000;

[[nodiscard]] std::expected<std::int64_t, ParseError>
parse_decimal_micro(std::string_view text, bool allow_negative = true) noexcept;

// REQ-CLI-04 ④：解析带单位 ns / us / ms / s 的时间为精确整数纳秒。
[[nodiscard]] std::expected<std::int64_t, ParseError>
parse_time_ns(std::string_view text, bool allow_negative = true) noexcept;

// REQ-CLI-04 ④：将 --duration 的纳秒数按 period_ns 精确整除换算为采样数；不能整除则拒绝。
[[nodiscard]] std::expected<std::uint64_t, ParseError>
duration_ns_to_samples(std::int64_t duration_ns, std::uint64_t period_ns) noexcept;

// 有符号整数向 +∞ / -∞ 取整除法（要求 denominator > 0，无溢出）。
[[nodiscard]] std::int64_t ceil_div_i64(std::int64_t numerator,
                                        std::int64_t denominator) noexcept;
[[nodiscard]] std::int64_t floor_div_i64(std::int64_t numerator,
                                         std::int64_t denominator) noexcept;

struct InspectSampleWindow {
    std::int64_t from_offset{0}; // ceil_div(from_ns, period_ns)
    std::int64_t to_offset{0};   // floor_div(to_ns, period_ns)
};

// REQ-CLI-04 ④：inspect 闭区间 [from_ns, to_ns] 换算为采样偏移闭区间。
[[nodiscard]] std::expected<InspectSampleWindow, ParseError>
inspect_window_to_offsets(std::int64_t from_ns, std::int64_t to_ns,
                          std::uint64_t period_ns) noexcept;

// SPEC §5.2：通道列表解析（范围 0..15，输出按升序排列；拒绝空列表/越界/逆序/重复）。
struct ChannelList {
    static constexpr std::size_t k_max_channels = 16U;

    std::uint16_t mask{0U};
    std::array<std::uint8_t, k_max_channels> channels{};
    std::uint8_t count{0U};

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return std::span<const std::uint8_t>{channels}.first(count);
    }
};

[[nodiscard]] std::expected<ChannelList, ParseError>
parse_channel_list(std::string_view text) noexcept;

} // namespace atk::cli
