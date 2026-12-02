// ============================================================================
// cli/parse 单测（SPEC REQ-CLI-04、§5.2 通道列表解析）
//
// 覆盖全部正例与反例：SI 后缀、二进制后缀、小数余数拒绝、溢出、时间单位、
// 负时间、--duration 整除校验、inspect ceil/floor 换算、通道列表排序与非法拦截。
// ============================================================================

#include "check.hpp"
#include "cli/parse.hpp"
#include "proto/codec.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace {

void test_si_u64_parsing() {
    // 正例
    atk::test::check(atk::cli::parse_si_u64("0").value() == 0ULL, "0");
    atk::test::check(atk::cli::parse_si_u64("100").value() == 100ULL, "100");
    atk::test::check(atk::cli::parse_si_u64("1.000").value() == 1ULL, "1.000 exact");
    atk::test::check(atk::cli::parse_si_u64("10k").value() == 10'000ULL, "10k");
    atk::test::check(atk::cli::parse_si_u64("1.234k").value() == 1234ULL, "1.234k");
    atk::test::check(atk::cli::parse_si_u64("2.5M").value() == 2'500'000ULL, "2.5M");
    atk::test::check(atk::cli::parse_si_u64("2.5000000M").value() == 2'500'000ULL, "trailing zeros");
    atk::test::check(atk::cli::parse_si_u64("1G").value() == 1'000'000'000ULL, "1G");
    atk::test::check(atk::cli::parse_si_u64("0.000000001G").value() == 1ULL, "1e-9 G == 1");

    // 反例：小数余数
    const auto rem1 = atk::cli::parse_si_u64("1.5");
    atk::test::check(!rem1.has_value() && rem1.error() == atk::cli::ParseError::fractional_remainder,
                     "1.5 has fractional remainder");
    const auto rem2 = atk::cli::parse_si_u64("1.2345k");
    atk::test::check(!rem2.has_value() && rem2.error() == atk::cli::ParseError::fractional_remainder,
                     "1.2345k has fractional remainder");
    const auto rem3 = atk::cli::parse_si_u64("0.0000001M");
    atk::test::check(!rem3.has_value() && rem3.error() == atk::cli::ParseError::fractional_remainder,
                     "1e-7 M has fractional remainder");

    // 反例：非法语法/后缀/负数/溢出
    const std::array<std::string_view, 10U> bad_inputs = {
        "", "-10", "+10", ".5M", "5.M", "10K", "10m", "1KiB", "10M ", "99999999999G",
    };
    for (const std::string_view bad : bad_inputs) {
        atk::test::check(!atk::cli::parse_si_u64(bad).has_value(), "bad SI input must fail");
    }
}

void test_capacity_bytes_parsing() {
    // 正例：SI 与 IEC 二进制后缀
    atk::test::check(atk::cli::parse_capacity_bytes("512").value() == 512ULL, "512");
    atk::test::check(atk::cli::parse_capacity_bytes("1k").value() == 1000ULL, "1k");
    atk::test::check(atk::cli::parse_capacity_bytes("2.5M").value() == 2'500'000ULL, "2.5M");
    atk::test::check(atk::cli::parse_capacity_bytes("1Ki").value() == 1024ULL, "1Ki");
    atk::test::check(atk::cli::parse_capacity_bytes("1KiB").value() == 1024ULL, "1KiB");
    atk::test::check(atk::cli::parse_capacity_bytes("256MiB").value() == 256ULL * 1024ULL * 1024ULL,
                     "256MiB");
    atk::test::check(atk::cli::parse_capacity_bytes("256Mi").value() == 256ULL * 1024ULL * 1024ULL,
                     "256Mi");
    atk::test::check(atk::cli::parse_capacity_bytes("2Gi").value() == 2ULL * 1024ULL * 1024ULL * 1024ULL,
                     "2Gi");
    atk::test::check(atk::cli::parse_capacity_bytes("1GiB").value() == 1024ULL * 1024ULL * 1024ULL,
                     "1GiB");
    atk::test::check(atk::cli::parse_capacity_bytes("1.5MiB").value() == 1'572'864ULL,
                     "1.5MiB exact");
    atk::test::check(atk::cli::parse_capacity_bytes("1.25KiB").value() == 1280ULL, "1.25KiB exact");

    // 反例：不能精确折算为整数字节的二进制小数与非法后缀
    const auto bad_bin_frac = atk::cli::parse_capacity_bytes("1.3KiB");
    atk::test::check(!bad_bin_frac.has_value() &&
                         bad_bin_frac.error() == atk::cli::ParseError::fractional_remainder,
                     "1.3KiB must reject fractional remainder");
    atk::test::check(!atk::cli::parse_capacity_bytes("1KB").has_value(), "KB unsupported");
    atk::test::check(!atk::cli::parse_capacity_bytes("1MB").has_value(), "MB unsupported");
    atk::test::check(!atk::cli::parse_capacity_bytes("-1MiB").has_value(), "negative rejected");
    atk::test::check(!atk::cli::parse_capacity_bytes("99999999999GiB").has_value(), "overflow");
}

void test_decimal_micro_parsing() {
    atk::test::check(atk::cli::parse_decimal_micro("1.65", true).value() == 1'650'000, "1.65");
    atk::test::check(atk::cli::parse_decimal_micro("1.15", true).value() == 1'150'000, "1.15");
    atk::test::check(atk::cli::parse_decimal_micro("-0.15", true).value() == -150'000, "-0.15");
    atk::test::check(atk::cli::parse_decimal_micro("0.05", true).value() == 50'000, "0.05");
    atk::test::check(atk::cli::parse_decimal_micro("-0.25", true).value() == -250'000, "-0.25");
    atk::test::check(atk::cli::parse_decimal_micro("30", false).value() == 30'000'000, "30");
    atk::test::check(atk::cli::parse_decimal_micro("1.1500000", true).value() == 1'150'000,
                     "trailing zeros exact");

    // 串联测试：CLI 精确十进制 -> proto 阈值编码
    const auto encoded_115 =
        atk::proto::encode_threshold(atk::cli::parse_decimal_micro("1.15", true).value());
    atk::test::check(encoded_115.has_value() && encoded_115->wire_byte == 12U,
                     "CLI 1.15 -> wire 12");
    const auto encoded_neg015 =
        atk::proto::encode_threshold(atk::cli::parse_decimal_micro("-0.15", true).value());
    constexpr auto k_neg_bit = static_cast<std::uint8_t>(1U << 7U);
    atk::test::check(encoded_neg015.has_value() &&
                         encoded_neg015->wire_byte == static_cast<std::uint8_t>(k_neg_bit | 2U),
                     "CLI -0.15 -> wire neg|2");

    atk::test::check(!atk::cli::parse_decimal_micro("-1.0", false).has_value(),
                     "negative rejected when allow_negative=false");
    const auto too_fine = atk::cli::parse_decimal_micro("1.0000001", true);
    atk::test::check(!too_fine.has_value() &&
                         too_fine.error() == atk::cli::ParseError::fractional_remainder,
                     "more than 6 fractional digits rejected");
    const std::array<std::string_view, 8U> bad_dec = {
        "", "nan", "inf", "1e3", "+1.5", ".5", "1.", "1.5V",
    };
    for (const std::string_view bad : bad_dec) {
        atk::test::check(!atk::cli::parse_decimal_micro(bad, true).has_value(),
                         "invalid decimal rejected");
    }
}

void test_time_duration_and_inspect_window() {
    // 正例
    atk::test::check(atk::cli::parse_time_ns("0ns", true).value() == 0, "0ns");
    atk::test::check(atk::cli::parse_time_ns("50ns", false).value() == 50, "50ns");
    atk::test::check(atk::cli::parse_time_ns("1.5us", false).value() == 1500, "1.5us");
    atk::test::check(atk::cli::parse_time_ns("-2.5ms", true).value() == -2'500'000, "-2.5ms");
    atk::test::check(atk::cli::parse_time_ns("1.25s", false).value() == 1'250'000'000, "1.25s");

    // 反例
    atk::test::check(!atk::cli::parse_time_ns("-1us", false).has_value(),
                     "negative time rejected when disallowed");
    atk::test::check(!atk::cli::parse_time_ns("0.5ns", true).has_value(),
                     "0.5ns fractional remainder rejected");
    atk::test::check(!atk::cli::parse_time_ns("100", true).has_value(), "missing unit rejected");
    atk::test::check(!atk::cli::parse_time_ns("10ps", true).has_value(), "invalid unit rejected");

    // --duration -> samples（以 20 MHz -> period_ns = 50 ns 为例）
    const auto rate_20m =
        atk::proto::lookup_sample_rate(20'000'000ULL, atk::proto::CaptureMode::buffer, 1U);
    atk::test::check(rate_20m.has_value() && rate_20m->period_ns == 50ULL, "20MHz period == 50ns");
    const auto dur_ok = atk::cli::duration_ns_to_samples(50'000'000, rate_20m->period_ns);
    atk::test::check(dur_ok.has_value() && *dur_ok == 1'000'000ULL, "50ms @ 20MHz == 1M samples");

    const auto dur_bad = atk::cli::duration_ns_to_samples(75, rate_20m->period_ns);
    atk::test::check(!dur_bad.has_value() && dur_bad.error() == atk::cli::ParseError::not_divisible,
                     "75ns not divisible by 50ns must fail");
    atk::test::check(!atk::cli::duration_ns_to_samples(-50, rate_20m->period_ns).has_value(),
                     "negative duration rejected");

    // inspect 闭区间 [ceil_div(from_ns, period), floor_div(to_ns, period)]
    // period = 50ns:
    // from = -51ns -> ceil(-51/50) = -1; to = 101ns -> floor(101/50) = 2
    const auto win1 = atk::cli::inspect_window_to_offsets(-51, 101, 50ULL);
    atk::test::check(win1.has_value() && win1->from_offset == -1 && win1->to_offset == 2,
                     "inspect [-51ns, 101ns] @ 50ns -> [-1, 2]");

    // from = -1ns -> ceil(-1/50) = 0; to = -1ns -> floor(-1/50) = -1（空窗口合法）
    const auto win2 = atk::cli::inspect_window_to_offsets(-1, -1, 50ULL);
    atk::test::check(win2.has_value() && win2->from_offset == 0 && win2->to_offset == -1,
                     "inspect [-1ns, -1ns] @ 50ns -> [0, -1]");

    // 精确对齐边界：from = -50 -> -1, to = -50 -> -1
    const auto win3 = atk::cli::inspect_window_to_offsets(-50, -50, 50ULL);
    atk::test::check(win3.has_value() && win3->from_offset == -1 && win3->to_offset == -1,
                     "inspect [-50ns, -50ns] @ 50ns -> [-1, -1]");

    // from = 1 -> ceil(1/50) = 1; to = 49 -> floor(49/50) = 0
    const auto win4 = atk::cli::inspect_window_to_offsets(1, 49, 50ULL);
    atk::test::check(win4.has_value() && win4->from_offset == 1 && win4->to_offset == 0,
                     "inspect [1ns, 49ns] @ 50ns -> [1, 0]");

    // from > to 拒绝
    const auto bad_win = atk::cli::inspect_window_to_offsets(100, 50, 50ULL);
    atk::test::check(!bad_win.has_value() &&
                         bad_win.error() == atk::cli::ParseError::reversed_range,
                     "from > to must fail");
}

void test_channel_list_parsing() {
    // 升序输出（输入乱序时也按升序输出）
    const auto ch_list = atk::cli::parse_channel_list("8,0-2,15");
    atk::test::check(ch_list.has_value() && ch_list->count == 5U, "5 channels parsed");
    atk::test::check(ch_list->channels.at(0) == 0U && ch_list->channels.at(1) == 1U &&
                         ch_list->channels.at(2) == 2U && ch_list->channels.at(3) == 8U &&
                         ch_list->channels.at(4) == 15U,
                     "channels output in ascending order");

    const auto all_ch = atk::cli::parse_channel_list("0-15");
    atk::test::check(all_ch.has_value() && all_ch->count == 16U && all_ch->mask == 0xFFFFU,
                     "0-15 enables all 16 channels");

    // 反例：空、越界、逆序、重复、语法错误
    atk::test::check(!atk::cli::parse_channel_list("").has_value(), "empty rejected");
    atk::test::check(!atk::cli::parse_channel_list("16").has_value(), "16 out of range");
    atk::test::check(!atk::cli::parse_channel_list("0-16").has_value(), "0-16 out of range");
    const auto rev = atk::cli::parse_channel_list("3-1");
    atk::test::check(!rev.has_value() && rev.error() == atk::cli::ParseError::reversed_range,
                     "3-1 reversed rejected");
    const auto dup1 = atk::cli::parse_channel_list("1,1");
    atk::test::check(!dup1.has_value() && dup1.error() == atk::cli::ParseError::duplicate_channel,
                     "1,1 duplicate rejected");
    const auto dup2 = atk::cli::parse_channel_list("0-3,2");
    atk::test::check(!dup2.has_value() && dup2.error() == atk::cli::ParseError::duplicate_channel,
                     "0-3,2 duplicate rejected");
    atk::test::check(!atk::cli::parse_channel_list("0,").has_value(), "trailing comma rejected");
    atk::test::check(!atk::cli::parse_channel_list(",0").has_value(), "leading comma rejected");
    atk::test::check(!atk::cli::parse_channel_list("0-1-2").has_value(), "double dash rejected");
    atk::test::check(!atk::cli::parse_channel_list("-1").has_value(), "negative channel rejected");
}

} // namespace

int main() {
    test_si_u64_parsing();
    test_capacity_bytes_parsing();
    test_decimal_micro_parsing();
    test_time_duration_and_inspect_window();
    test_channel_list_parsing();
    static_cast<void>(std::puts("test_cli_parse: ok"));
    return 0;
}
