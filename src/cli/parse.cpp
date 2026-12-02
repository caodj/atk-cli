#include "cli/parse.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <limits>
#include <string_view>
#include <system_error>

namespace atk::cli {
namespace {

constexpr std::uint64_t k_u64_max = std::numeric_limits<std::uint64_t>::max();
constexpr std::int64_t k_i64_max = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t k_i64_min = std::numeric_limits<std::int64_t>::min();
constexpr std::size_t k_max_decimal_text_len = 63U;

struct DecimalParts {
    std::string_view int_digits;
    std::string_view frac_digits;
};

[[nodiscard]] bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] std::expected<std::uint64_t, ParseError>
checked_mul_u64(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    if (lhs != 0ULL && rhs > k_u64_max / lhs) {
        return std::unexpected(ParseError::overflow);
    }
    return lhs * rhs;
}

[[nodiscard]] std::expected<std::uint64_t, ParseError>
checked_add_u64(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    if (rhs > k_u64_max - lhs) {
        return std::unexpected(ParseError::overflow);
    }
    return lhs + rhs;
}

[[nodiscard]] std::expected<std::uint64_t, ParseError>
parse_raw_digits_u64(std::string_view digits) noexcept {
    if (digits.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    std::uint64_t acc = 0ULL;
    for (const char ch : digits) {
        if (!is_ascii_digit(ch)) {
            return std::unexpected(ParseError::invalid_syntax);
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (acc > (k_u64_max - digit) / 10ULL) {
            return std::unexpected(ParseError::overflow);
        }
        acc = (acc * 10ULL) + digit;
    }
    return acc;
}

// 拆分无符号十进制数 [0-9]+(\.[0-9]+)?，返回整数位与小数位视图。
[[nodiscard]] std::expected<DecimalParts, ParseError>
split_unsigned_decimal(std::string_view body) noexcept {
    if (body.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    const std::size_t dot_pos = body.find('.');
    if (dot_pos == std::string_view::npos) {
        for (const char ch : body) {
            if (!is_ascii_digit(ch)) {
                return std::unexpected(ParseError::invalid_syntax);
            }
        }
        return DecimalParts{.int_digits = body, .frac_digits = {}};
    }

    const std::string_view int_part = body.substr(0U, dot_pos);
    const std::string_view frac_part = body.substr(dot_pos + 1U);
    if (int_part.empty() || frac_part.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    for (const char ch : int_part) {
        if (!is_ascii_digit(ch)) {
            return std::unexpected(ParseError::invalid_syntax);
        }
    }
    for (const char ch : frac_part) {
        if (!is_ascii_digit(ch)) {
            return std::unexpected(ParseError::invalid_syntax);
        }
    }
    return DecimalParts{.int_digits = int_part, .frac_digits = frac_part};
}

[[nodiscard]] std::string_view trim_trailing_zeros(std::string_view digits) noexcept {
    std::size_t len = digits.size();
    while (len > 0U && digits.at(len - 1U) == '0') {
        --len;
    }
    return digits.substr(0U, len);
}

[[nodiscard]] std::uint64_t pow10_u64(unsigned exp) noexcept {
    std::uint64_t result = 1ULL;
    for (unsigned step = 0U; step < exp; ++step) {
        result *= 10ULL;
    }
    return result;
}

// 将十进制数精确乘以 10^pow10；若存在非零小数余数则返回 fractional_remainder。
[[nodiscard]] std::expected<std::uint64_t, ParseError>
scale_decimal_pow10(std::string_view body, unsigned pow10) noexcept {
    const auto parts = split_unsigned_decimal(body);
    if (!parts.has_value()) {
        return std::unexpected(parts.error());
    }
    const auto int_val = parse_raw_digits_u64(parts->int_digits);
    if (!int_val.has_value()) {
        return std::unexpected(int_val.error());
    }
    const auto scaled_int = checked_mul_u64(*int_val, pow10_u64(pow10));
    if (!scaled_int.has_value()) {
        return std::unexpected(scaled_int.error());
    }

    const std::string_view sig_frac = trim_trailing_zeros(parts->frac_digits);
    if (sig_frac.empty()) {
        return *scaled_int;
    }
    if (sig_frac.size() > pow10) {
        return std::unexpected(ParseError::fractional_remainder);
    }
    const auto frac_val = parse_raw_digits_u64(sig_frac);
    if (!frac_val.has_value()) {
        return std::unexpected(frac_val.error());
    }
    const unsigned extra_pow = pow10 - static_cast<unsigned>(sig_frac.size());
    const auto scaled_frac = checked_mul_u64(*frac_val, pow10_u64(extra_pow));
    if (!scaled_frac.has_value()) {
        return std::unexpected(scaled_frac.error());
    }
    return checked_add_u64(*scaled_int, *scaled_frac);
}

// 将十进制数精确乘以 2^pow2；小数部分需满足 5^d | frac 且 d <= pow2。
[[nodiscard]] std::expected<std::uint64_t, ParseError>
scale_decimal_pow2(std::string_view body, unsigned pow2) noexcept {
    const auto parts = split_unsigned_decimal(body);
    if (!parts.has_value()) {
        return std::unexpected(parts.error());
    }
    const auto int_val = parse_raw_digits_u64(parts->int_digits);
    if (!int_val.has_value()) {
        return std::unexpected(int_val.error());
    }
    if (*int_val > (k_u64_max >> pow2)) {
        return std::unexpected(ParseError::overflow);
    }
    const std::uint64_t scaled_int = *int_val << pow2;

    const std::string_view sig_frac = trim_trailing_zeros(parts->frac_digits);
    if (sig_frac.empty()) {
        return scaled_int;
    }
    if (sig_frac.size() > pow2) {
        return std::unexpected(ParseError::fractional_remainder);
    }
    const auto frac_raw = parse_raw_digits_u64(sig_frac);
    if (!frac_raw.has_value()) {
        return std::unexpected(frac_raw.error());
    }
    std::uint64_t quotient = *frac_raw;
    for (std::size_t step = 0U; step < sig_frac.size(); ++step) {
        if ((quotient % 5ULL) != 0ULL) {
            return std::unexpected(ParseError::fractional_remainder);
        }
        quotient /= 5ULL;
    }
    const unsigned shift = pow2 - static_cast<unsigned>(sig_frac.size());
    if (quotient > (k_u64_max >> shift)) {
        return std::unexpected(ParseError::overflow);
    }
    return checked_add_u64(scaled_int, quotient << shift);
}

// 分离前导数字/小数点主体与末尾单位后缀。
[[nodiscard]] std::size_t find_unit_start(std::string_view text) noexcept {
    std::size_t pos = 0U;
    while (pos < text.size() && (is_ascii_digit(text.at(pos)) || text.at(pos) == '.')) {
        ++pos;
    }
    return pos;
}

[[nodiscard]] std::expected<unsigned, ParseError> parse_si_suffix_pow10(
    std::string_view suffix) noexcept {
    if (suffix.empty()) {
        return 0U;
    }
    if (suffix == "k") {
        return 3U;
    }
    if (suffix == "M") {
        return 6U;
    }
    if (suffix == "G") {
        return 9U;
    }
    return std::unexpected(ParseError::invalid_unit);
}

[[nodiscard]] std::expected<unsigned, ParseError> parse_time_suffix_pow10(
    std::string_view suffix) noexcept {
    if (suffix == "ns") {
        return 0U;
    }
    if (suffix == "us") {
        return 3U;
    }
    if (suffix == "ms") {
        return 6U;
    }
    if (suffix == "s") {
        return 9U;
    }
    return std::unexpected(ParseError::invalid_unit);
}

[[nodiscard]] std::expected<std::uint8_t, ParseError>
parse_channel_number(std::string_view token) noexcept {
    const auto parsed = parse_raw_digits_u64(token);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (*parsed >= ChannelList::k_max_channels) {
        return std::unexpected(ParseError::out_of_range);
    }
    return static_cast<std::uint8_t>(*parsed);
}

[[nodiscard]] std::expected<void, ParseError>
apply_channel_token(std::string_view token, std::uint16_t& mask) noexcept {
    if (token.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    const std::size_t dash_pos = token.find('-');
    std::uint8_t start_ch = 0U;
    std::uint8_t end_ch = 0U;

    if (dash_pos == std::string_view::npos) {
        const auto single = parse_channel_number(token);
        if (!single.has_value()) {
            return std::unexpected(single.error());
        }
        start_ch = *single;
        end_ch = *single;
    } else {
        const auto lhs = parse_channel_number(token.substr(0U, dash_pos));
        if (!lhs.has_value()) {
            return std::unexpected(lhs.error());
        }
        const auto rhs = parse_channel_number(token.substr(dash_pos + 1U));
        if (!rhs.has_value()) {
            return std::unexpected(rhs.error());
        }
        if (*lhs > *rhs) {
            return std::unexpected(ParseError::reversed_range);
        }
        start_ch = *lhs;
        end_ch = *rhs;
    }

    for (std::uint8_t ch_idx = start_ch; ch_idx <= end_ch; ++ch_idx) {
        const auto bit = static_cast<std::uint16_t>(1U << ch_idx);
        if ((mask & bit) != 0U) {
            return std::unexpected(ParseError::duplicate_channel);
        }
        mask = static_cast<std::uint16_t>(mask | bit);
    }
    return {};
}

} // namespace

std::expected<std::uint64_t, ParseError> parse_si_u64(std::string_view text) noexcept {
    if (text.empty()) {
        return std::unexpected(ParseError::empty);
    }
    if (text.front() == '-') {
        return std::unexpected(ParseError::negative_not_allowed);
    }
    const std::size_t unit_pos = find_unit_start(text);
    const std::string_view body = text.substr(0U, unit_pos);
    const std::string_view suffix = text.substr(unit_pos);
    if (body.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    const auto pow10 = parse_si_suffix_pow10(suffix);
    if (!pow10.has_value()) {
        return std::unexpected(pow10.error());
    }
    return scale_decimal_pow10(body, *pow10);
}

std::expected<std::uint64_t, ParseError> parse_capacity_bytes(std::string_view text) noexcept {
    if (text.empty()) {
        return std::unexpected(ParseError::empty);
    }
    if (text.front() == '-') {
        return std::unexpected(ParseError::negative_not_allowed);
    }
    const std::size_t unit_pos = find_unit_start(text);
    const std::string_view body = text.substr(0U, unit_pos);
    const std::string_view suffix = text.substr(unit_pos);
    if (body.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }

    if (suffix == "Ki" || suffix == "KiB") {
        return scale_decimal_pow2(body, 10U);
    }
    if (suffix == "Mi" || suffix == "MiB") {
        return scale_decimal_pow2(body, 20U);
    }
    if (suffix == "Gi" || suffix == "GiB") {
        return scale_decimal_pow2(body, 30U);
    }
    const auto pow10 = parse_si_suffix_pow10(suffix);
    if (!pow10.has_value()) {
        return std::unexpected(pow10.error());
    }
    return scale_decimal_pow10(body, *pow10);
}

std::expected<double, ParseError> parse_decimal_double(std::string_view text,
                                                       bool allow_negative) noexcept {
    if (text.empty()) {
        return std::unexpected(ParseError::empty);
    }
    if (text.size() > k_max_decimal_text_len) {
        return std::unexpected(ParseError::overflow);
    }
    std::string_view body = text;
    if (body.front() == '-') {
        if (!allow_negative) {
            return std::unexpected(ParseError::negative_not_allowed);
        }
        body.remove_prefix(1U);
    }
    const auto parts = split_unsigned_decimal(body);
    if (!parts.has_value()) {
        return std::unexpected(parts.error());
    }

    std::array<char, k_max_decimal_text_len + 1U> local_buf{};
    std::ranges::copy(text, local_buf.begin());
    double value = 0.0;
    const auto res = std::from_chars(&local_buf.front(), &local_buf.at(text.size()), value,
                                     std::chars_format::fixed);
    if (res.ec == std::errc::result_out_of_range) {
        return std::unexpected(ParseError::overflow);
    }
    if (res.ec != std::errc{} || res.ptr != &local_buf.at(text.size()) || !std::isfinite(value)) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    return value;
}

std::expected<std::int64_t, ParseError> parse_time_ns(std::string_view text,
                                                      bool allow_negative) noexcept {
    if (text.empty()) {
        return std::unexpected(ParseError::empty);
    }
    bool negative = false;
    std::string_view rest = text;
    if (rest.front() == '-') {
        if (!allow_negative) {
            return std::unexpected(ParseError::negative_not_allowed);
        }
        negative = true;
        rest.remove_prefix(1U);
    }

    const std::size_t unit_pos = find_unit_start(rest);
    const std::string_view body = rest.substr(0U, unit_pos);
    const std::string_view suffix = rest.substr(unit_pos);
    if (body.empty()) {
        return std::unexpected(ParseError::invalid_syntax);
    }
    const auto pow10 = parse_time_suffix_pow10(suffix);
    if (!pow10.has_value()) {
        return std::unexpected(pow10.error());
    }
    const auto mag = scale_decimal_pow10(body, *pow10);
    if (!mag.has_value()) {
        return std::unexpected(mag.error());
    }

    if (!negative) {
        if (*mag > static_cast<std::uint64_t>(k_i64_max)) {
            return std::unexpected(ParseError::overflow);
        }
        return static_cast<std::int64_t>(*mag);
    }

    constexpr std::uint64_t k_i64_min_mag = static_cast<std::uint64_t>(k_i64_max) + 1ULL;
    if (*mag > k_i64_min_mag) {
        return std::unexpected(ParseError::overflow);
    }
    if (*mag == k_i64_min_mag) {
        return k_i64_min;
    }
    return -static_cast<std::int64_t>(*mag);
}

std::expected<std::uint64_t, ParseError>
duration_ns_to_samples(std::int64_t duration_ns, std::uint64_t period_ns) noexcept {
    if (duration_ns < 0) {
        return std::unexpected(ParseError::negative_not_allowed);
    }
    if (period_ns == 0ULL) {
        return std::unexpected(ParseError::out_of_range);
    }
    const auto duration_u64 = static_cast<std::uint64_t>(duration_ns);
    if ((duration_u64 % period_ns) != 0ULL) {
        return std::unexpected(ParseError::not_divisible);
    }
    return duration_u64 / period_ns;
}

std::int64_t ceil_div_i64(std::int64_t numerator, std::int64_t denominator) noexcept {
    if (denominator <= 0) {
        std::abort();
    }
    const std::int64_t quotient = numerator / denominator;
    const std::int64_t remainder = numerator % denominator;
    if (remainder > 0) {
        return quotient + 1;
    }
    return quotient;
}

std::int64_t floor_div_i64(std::int64_t numerator, std::int64_t denominator) noexcept {
    if (denominator <= 0) {
        std::abort();
    }
    const std::int64_t quotient = numerator / denominator;
    const std::int64_t remainder = numerator % denominator;
    if (remainder < 0) {
        return quotient - 1;
    }
    return quotient;
}

std::expected<InspectSampleWindow, ParseError>
inspect_window_to_offsets(std::int64_t from_ns, std::int64_t to_ns,
                          std::uint64_t period_ns) noexcept {
    if (period_ns == 0ULL || period_ns > static_cast<std::uint64_t>(k_i64_max)) {
        return std::unexpected(ParseError::out_of_range);
    }
    if (from_ns > to_ns) {
        return std::unexpected(ParseError::reversed_range);
    }
    const auto den = static_cast<std::int64_t>(period_ns);
    return InspectSampleWindow{
        .from_offset = ceil_div_i64(from_ns, den),
        .to_offset = floor_div_i64(to_ns, den),
    };
}

std::expected<ChannelList, ParseError> parse_channel_list(std::string_view text) noexcept {
    if (text.empty()) {
        return std::unexpected(ParseError::empty);
    }

    std::uint16_t mask = 0U;
    std::size_t pos = 0U;
    for (std::size_t iter = 0U; iter <= text.size(); ++iter) {
        const std::size_t comma_pos = text.find(',', pos);
        const std::string_view token = (comma_pos == std::string_view::npos)
                                           ? text.substr(pos)
                                           : text.substr(pos, comma_pos - pos);
        const auto token_res = apply_channel_token(token, mask);
        if (!token_res.has_value()) {
            return std::unexpected(token_res.error());
        }
        if (comma_pos == std::string_view::npos) {
            break;
        }
        pos = comma_pos + 1U;
    }

    ChannelList list{};
    list.mask = mask;
    for (std::uint8_t ch_idx = 0U; ch_idx < ChannelList::k_max_channels; ++ch_idx) {
        if ((mask & static_cast<std::uint16_t>(1U << ch_idx)) != 0U) {
            list.channels.at(list.count) = ch_idx;
            ++list.count;
        }
    }
    return list;
}

} // namespace atk::cli
