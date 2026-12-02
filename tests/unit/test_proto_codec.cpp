// ============================================================================
// proto/codec 单测：REQ-PROTO-03 阈值、4.5 触发、4.6 采样率、4.7 PWM、
// 0x11 配置、MCU 0x81 与上行 order 2/3/4/5/6 解码、READOUT 超时公式
// ============================================================================

#include "check.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace {

[[nodiscard]] bool approx_equal(double lhs, double rhs, double eps = 1e-9) noexcept {
    return std::fabs(lhs - rhs) <= eps;
}

void test_threshold_encoding() {
    struct ThresholdCase {
        std::int64_t input_uv;
        std::uint8_t expected_byte;
        double expected_actual_v;
    };

    // REQ-PROTO-03 全部用例 + 精确十进制中点舍入用例（远离 0 取整，使用移位表示负号位 bit7）
    constexpr auto k_neg = static_cast<std::uint8_t>(1U << 7U);
    const std::array<ThresholdCase, 12U> cases = {{
        {
            .input_uv = -5'000'000,
            .expected_byte = static_cast<std::uint8_t>(k_neg | 50U),
            .expected_actual_v = -5.0,
        },
        {
            .input_uv = -250'000,
            .expected_byte = static_cast<std::uint8_t>(k_neg | 3U),
            .expected_actual_v = -0.3,
        },
        {
            .input_uv = -150'000,
            .expected_byte = static_cast<std::uint8_t>(k_neg | 2U),
            .expected_actual_v = -0.2,
        },
        {
            .input_uv = -100'000,
            .expected_byte = static_cast<std::uint8_t>(k_neg | 1U),
            .expected_actual_v = -0.1,
        },
        {
            .input_uv = -49'999,
            .expected_byte = 0U,
            .expected_actual_v = 0.0,
        },
        {.input_uv = 0, .expected_byte = 0U, .expected_actual_v = 0.0},
        {.input_uv = 50'000, .expected_byte = 1U, .expected_actual_v = 0.1},
        {.input_uv = 1'150'000, .expected_byte = 12U, .expected_actual_v = 1.2},
        {.input_uv = 1'650'000, .expected_byte = 17U, .expected_actual_v = 1.7},
        {.input_uv = 1'800'000, .expected_byte = 18U, .expected_actual_v = 1.8},
        {.input_uv = 3'300'000, .expected_byte = 33U, .expected_actual_v = 3.3},
        {.input_uv = 5'000'000, .expected_byte = 50U, .expected_actual_v = 5.0},
    },};

    for (const ThresholdCase& item : cases) {
        const auto res = atk::proto::encode_threshold(item.input_uv);
        atk::test::check(res.has_value(), "valid threshold must encode");
        atk::test::check(res->wire_byte == item.expected_byte, "threshold wire byte mismatch");
        atk::test::check(approx_equal(res->actual_v, item.expected_actual_v),
                         "threshold actual_v mismatch");
    }

    // 越界值拒绝（±5.1 V 与边界 ±5.000001 V）
    const std::array<std::int64_t, 4U> bad_values = {
        -5'100'000,
        5'100'000,
        -5'000'001,
        5'000'001,
    };
    for (const std::int64_t bad : bad_values) {
        const auto res = atk::proto::encode_threshold(bad);
        atk::test::check(!res.has_value() &&
                             res.error() == atk::proto::ProtoError::threshold_out_of_range,
                         "out-of-range threshold must be rejected");
    }
}

void test_sample_rate_table() {
    // Buffer 模式支持 0..11（1M..250M），拒绝 Plus 专有 12/13（500M / 1G）
    const auto r_1m =
        atk::proto::lookup_sample_rate(1'000'000ULL, atk::proto::CaptureMode::buffer, 16U);
    atk::test::check(r_1m.has_value() && r_1m->index == 0U && r_1m->wire_code == 1U &&
                         r_1m->period_ns == 1000ULL,
                     "1M buffer rate info");

    const auto r_250m =
        atk::proto::lookup_sample_rate(250'000'000ULL, atk::proto::CaptureMode::buffer, 16U);
    atk::test::check(r_250m.has_value() && r_250m->index == 11U && r_250m->wire_code == 12U &&
                         r_250m->period_ns == 4ULL,
                     "250M buffer rate info");

    atk::test::check(
        !atk::proto::lookup_sample_rate(500'000'000ULL, atk::proto::CaptureMode::buffer, 1U)
             .has_value(),
        "500M Plus-only rate rejected in v1");
    atk::test::check(
        !atk::proto::lookup_sample_rate(1'000'000'000ULL, atk::proto::CaptureMode::buffer, 1U)
             .has_value(),
        "1G Plus-only rate rejected in v1");
    atk::test::check(
        !atk::proto::lookup_sample_rate(500'000ULL, atk::proto::CaptureMode::buffer, 1U)
             .has_value(),
        "below 1M rejected");
    atk::test::check(
        !atk::proto::lookup_sample_rate(300'000'000ULL, atk::proto::CaptureMode::buffer, 1U)
             .has_value(),
        "non-table rate rejected");

    // Stream 模式：最高 100M，且 rate * nch <= 320M
    atk::test::check(
        atk::proto::lookup_sample_rate(100'000'000ULL, atk::proto::CaptureMode::stream, 3U)
            .has_value(),
        "Stream 100M x 3 = 300M <= 320M allowed");
    atk::test::check(
        !atk::proto::lookup_sample_rate(100'000'000ULL, atk::proto::CaptureMode::stream, 4U)
             .has_value(),
        "Stream 100M x 4 = 400M > 320M rejected");
    atk::test::check(
        atk::proto::lookup_sample_rate(20'000'000ULL, atk::proto::CaptureMode::stream, 16U)
            .has_value(),
        "Stream 20M x 16 = 320M == 320M allowed");
    atk::test::check(
        !atk::proto::lookup_sample_rate(25'000'000ULL, atk::proto::CaptureMode::stream, 16U)
             .has_value(),
        "Stream 25M x 16 = 400M > 320M rejected");
    atk::test::check(
        !atk::proto::lookup_sample_rate(200'000'000ULL, atk::proto::CaptureMode::stream, 1U)
             .has_value(),
        "Stream > 100M rejected even for 1 channel");

    const auto stream_16ch =
        atk::proto::available_sample_rates(atk::proto::CaptureMode::stream, 16U);
    atk::test::check(stream_16ch.count == 6U && stream_16ch.rates_hz.at(5) == 20'000'000ULL,
                     "Stream 16ch available rates end at 20M");
}

void test_config_0x11_payload() {
    // Buffer HIL-02 向量：1.65V -> 1.7V (17), 20MHz (code 6), depth 1M, pre 10% (100k)
    const atk::proto::CaptureConfigParams buf_params{
        .mode = atk::proto::CaptureMode::buffer,
        .rle_enabled = false,
        .threshold_uv = 1'650'000,
        .sample_rate_hz = 20'000'000ULL,
        .depth = 1'000'000ULL,
        .pre_trigger_pct = 10U,
        .enabled_channel_count = 1U,
    };
    const auto buf_cfg = atk::proto::encode_config_payload(buf_params);
    atk::test::check(buf_cfg.has_value(), "buffer 0x11 must succeed");
    atk::test::check(buf_cfg->payload.at(0) == static_cast<std::uint8_t>(1U << 7U),
                     "buffer mode byte");
    atk::test::check(buf_cfg->payload.at(1) == 17U, "1.65V -> 17");
    atk::test::check(buf_cfg->payload.at(2) == 6U, "20MHz -> code 6");
    atk::test::check(buf_cfg->pre_trigger_depth == 100'000ULL, "pre == 100000");

    // 整数除法优先：(150 / 100) * 10 = 10，而非 15
    atk::proto::CaptureConfigParams int_div_params = buf_params;
    int_div_params.depth = 150ULL;
    const auto int_div_cfg = atk::proto::encode_config_payload(int_div_params);
    atk::test::check(int_div_cfg.has_value() && int_div_cfg->pre_trigger_depth == 10ULL,
                     "pre uses integer division (depth / 100) * pct");

    // Stream 模式：byte0 == 0，bytes 8..12 恒为 0（契约 A2 / D2）
    const atk::proto::CaptureConfigParams stream_params{
        .mode = atk::proto::CaptureMode::stream,
        .rle_enabled = false,
        .threshold_uv = 1'600'000,
        .sample_rate_hz = 20'000'000ULL,
        .depth = 1'000'000ULL,
        .pre_trigger_pct = 50U,
        .enabled_channel_count = 16U,
    };
    const auto stream_cfg = atk::proto::encode_config_payload(stream_params);
    atk::test::check(stream_cfg.has_value(), "stream 0x11 must succeed");
    atk::test::check(stream_cfg->payload.at(0) == 0U, "stream byte0 == 0");
    atk::test::check(stream_cfg->pre_trigger_depth == 0ULL, "stream pre == 0");
    for (std::size_t idx = 8U; idx <= 12U; ++idx) {
        atk::test::check(stream_cfg->payload.at(idx) == 0U, "stream bytes 8..12 must be 0");
    }

    // Stream + RLE 拒绝
    atk::proto::CaptureConfigParams bad_stream = stream_params;
    bad_stream.rle_enabled = true;
    atk::test::check(!atk::proto::encode_config_payload(bad_stream).has_value(),
                     "stream with RLE must be rejected");
}

void test_trigger_0x12_encoding() {
    // 冻结载荷长度（DL16_PROTOCOL.md §7.3 / §12.1）：恰为 10 字节
    atk::test::check(atk::proto::k_trigger_payload_len == 10U, "0x12 payload must be 10 bytes");

    // HIL-02：仅 CH0 启用且上升沿，等待触发（字节 8=0、字节 9=0）
    const std::array<atk::proto::TriggerTerm, 1U> hil02 = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::rising},
    },};
    const auto res_hil02 = atk::proto::encode_trigger_payload(0x0001U, hil02, false);
    atk::test::check(res_hil02.has_value(), "HIL-02 trigger must encode");
    atk::test::check(res_hil02->size() == 10U, "HIL-02 payload length == 10");
    atk::test::check(res_hil02->at(0) == 0x90U && res_hil02->at(8) == 0U, "HIL-02 bytes match");
    atk::test::check(res_hil02->at(9) == 0U, "byte 9 is always 0");

    // 多通道合法组合：1 个边沿 + 2 个电平 + 1 个启用但无条件（don't care = 1111）
    const std::array<atk::proto::TriggerTerm, 3U> combo = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::falling},
        {.channel = 1U, .condition = atk::proto::TriggerCondition::high},
        {.channel = 2U, .condition = atk::proto::TriggerCondition::low},
    },};
    const auto res_combo = atk::proto::encode_trigger_payload(0x000FU, combo, false);
    atk::test::check(res_combo.has_value(), "1 edge + 2 levels must succeed");
    atk::test::check(res_combo->at(0) == 0xACU, "ch0 falling + ch1 high");
    atk::test::check(res_combo->at(1) == static_cast<std::uint8_t>((8U << 4U) | 0x0FU),
                     "ch2 low + ch3 dont_care");
    bool disabled_nibbles_zero = true;
    for (std::size_t byte_idx = 2U; byte_idx <= 7U; ++byte_idx) {
        disabled_nibbles_zero = disabled_nibbles_zero && res_combo->at(byte_idx) == 0U;
    }
    atk::test::check(disabled_nibbles_zero, "disabled channels encode to nibble 0x0");

    // 立即采集（--trigger none）：字节 8=1、字节 9=0，启用通道半字节全为 0xF
    const auto res_imm = atk::proto::encode_trigger_payload(0x0003U, {}, true);
    atk::test::check(res_imm.has_value() && res_imm->at(0) == 0xFFU && res_imm->at(8) == 1U,
                     "immediate mode sets byte8=1 and enabled nibbles to 0xF");

    // 拦截：两个边沿条件
    const std::array<atk::proto::TriggerTerm, 2U> two_edges = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::rising},
        {.channel = 1U, .condition = atk::proto::TriggerCondition::either},
    },};
    const auto err_two = atk::proto::encode_trigger_payload(0x0003U, two_edges, false);
    atk::test::check(!err_two.has_value() &&
                         err_two.error() == atk::proto::ProtoError::unsupported_trigger,
                     "two edge conditions must be rejected");

    // 拦截：同一通道重复
    const std::array<atk::proto::TriggerTerm, 2U> dup_ch = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::high},
        {.channel = 0U, .condition = atk::proto::TriggerCondition::low},
    },};
    atk::test::check(!atk::proto::encode_trigger_payload(0x0001U, dup_ch, false).has_value(),
                     "duplicate trigger channel must be rejected");

    // 拦截：触发通道未启用
    const std::array<atk::proto::TriggerTerm, 1U> disabled_ch = {{
        {.channel = 1U, .condition = atk::proto::TriggerCondition::rising},
    },};
    atk::test::check(!atk::proto::encode_trigger_payload(0x0001U, disabled_ch, false).has_value(),
                     "trigger on disabled channel must be rejected");
}

// §12.1 冻结语义的补充覆盖：条件半字节冻结值、字节 9、退化态拦截。
void test_trigger_0x12_frozen_semantics() {
    // 条件半字节冻结值（§12.1）：either=0xB（双沿，复测有效）、falling=0xA
    const std::array<atk::proto::TriggerTerm, 1U> either_ch0 = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::either},
    },};
    const auto res_either = atk::proto::encode_trigger_payload(0x0001U, either_ch0, false);
    atk::test::check(res_either.has_value() && res_either->at(0) == 0xB0U,
                     "either nibble is frozen to 0xB");
    const std::array<atk::proto::TriggerTerm, 1U> falling_ch0 = {{
        {.channel = 0U, .condition = atk::proto::TriggerCondition::falling},
    },};
    const auto res_falling = atk::proto::encode_trigger_payload(0x0001U, falling_ch0, false);
    atk::test::check(res_falling.has_value() && res_falling->at(0) == 0xA0U,
                     "falling nibble is frozen to 0xA");

    // 立即采集：恰为 10 字节，字节 8=1、字节 9=0
    const auto res_imm = atk::proto::encode_trigger_payload(0x0003U, {}, true);
    atk::test::check(res_imm.has_value() && res_imm->size() == 10U,
                     "immediate mode payload length == 10");
    atk::test::check(res_imm.has_value() && res_imm->at(9) == 0U, "byte 9 is always 0 (immediate)");

    // 拦截：16 个半字节全部为 0 的载荷（§12.1 E21..E24 退化态，不下发）
    atk::test::check(!atk::proto::encode_trigger_payload(0x0000U, {}, true).has_value(),
                     "all-zero nibble payload (immediate) must be rejected");
    atk::test::check(!atk::proto::encode_trigger_payload(0x0000U, {}, false).has_value(),
                     "all-zero nibble payload (waiting) must be rejected");
}

void test_pwm_0x17_encoding() {
    // 100 kHz / 30%：period = 2000, high = 600
    const auto pwm0 = atk::proto::encode_pwm_enable(0U, 100'000ULL, 30'000'000);
    atk::test::check(pwm0.has_value(), "PWM0 100kHz/30% must succeed");
    atk::test::check(pwm0->payload.at(0) == 0x11U && pwm0->period == 2000U && pwm0->high == 600U,
                     "PWM0 quantized period/high match");
    atk::test::check(approx_equal(pwm0->actual_freq_hz, 100'000.0) &&
                         approx_equal(pwm0->actual_duty_pct, 30.0),
                     "PWM0 actual freq/duty match");

    // 精确十进制中点舍入：200 kHz -> period=1000，duty=1.15% -> 1000*1.15/100 = 11.5 -> 12
    const auto pwm_mid = atk::proto::encode_pwm_enable(0U, 200'000ULL, 1'150'000);
    atk::test::check(pwm_mid.has_value() && pwm_mid->period == 1000U && pwm_mid->high == 12U,
                     "200kHz 1.15% exact midpoint rounds half away from zero to 12");

    // PWM1 1 Hz / 50%：period = 200000000, high = 100000000
    const auto pwm1 = atk::proto::encode_pwm_enable(1U, 1ULL, 50'000'000);
    atk::test::check(pwm1.has_value() && pwm1->payload.at(0) == 0x21U &&
                         pwm1->period == 200'000'000U && pwm1->high == 100'000'000U,
                     "PWM1 1Hz boundary");

    // 20 MHz 量化边界：period = 10
    const auto pwm_5pct = atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 5'000'000);
    atk::test::check(pwm_5pct.has_value() && pwm_5pct->high == 1U,
                     "20MHz 5.0% -> 0.5 rounds to high=1");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 4'999'999).has_value(),
                     "20MHz 4.999999% -> high==0 must be rejected");
    atk::test::check(atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 10'000'000).has_value(),
                     "20MHz 10% -> high=1 ok");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 1'000'000).has_value(),
                     "20MHz 1% -> high==0 must be rejected");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 95'000'000).has_value(),
                     "20MHz 95.0% -> 9.5 rounds to high==10==period must be rejected");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 20'000'000ULL, 99'000'000).has_value(),
                     "20MHz 99% -> high>=period must be rejected");

    // 通道 / 频率 / 占空比越界拦截
    atk::test::check(!atk::proto::encode_pwm_enable(2U, 1000ULL, 50'000'000).has_value(),
                     "ch 2 rejected");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 0ULL, 50'000'000).has_value(),
                     "freq 0 rejected");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 20'000'001ULL, 50'000'000).has_value(),
                     "freq > 20M rejected");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 1000ULL, 500'000).has_value(), "duty < 1%");
    atk::test::check(!atk::proto::encode_pwm_enable(0U, 1000ULL, 99'500'000).has_value(),
                     "duty > 99%");

    // 关闭载荷
    const auto dis0 = atk::proto::encode_pwm_disable(0U);
    const auto dis1 = atk::proto::encode_pwm_disable(1U);
    atk::test::check(dis0.has_value() && dis0->at(0) == 0x10U, "PWM0 disable == 0x10");
    atk::test::check(dis1.has_value() && dis1->at(0) == 0x20U, "PWM1 disable == 0x20");
    atk::test::check(!atk::proto::encode_pwm_disable(2U).has_value(), "PWM2 disable rejected");
}

void test_mcu_and_order2_4_5_6_decoders() {
    // MCU 0x81 正常应答与 Bootloader 应答
    const std::array<std::uint8_t, 9U> mcu_ok = {0x0AU, 0x81U, 0x01U, 0x61U, 2U, 3U, 1U, 0U, 0U};
    const auto mcu_res = atk::proto::decode_mcu_version_reply(mcu_ok);
    atk::test::check(mcu_res.has_value() && mcu_res->is_normal_app() &&
                         mcu_res->version_number() == 23U && mcu_res->level == 0U,
                     "MCU 0x81 normal reply");

    std::array<std::uint8_t, 9U> mcu_boot = mcu_ok;
    mcu_boot.at(3) = 0x62U;
    const auto boot_res = atk::proto::decode_mcu_version_reply(mcu_boot);
    atk::test::check(boot_res.has_value() && boot_res->is_bootloader(), "MCU 0x62 bootloader");

    // order=2 设备信息（去除尾部 NUL，验证版本号与型号）
    const std::array<std::uint8_t, 19U> ord2 = {
        0U, 0U, 1U, 2U, 0U, 1U, 20U, 10U, 66U, 'A', 'T', 'K', '-', 'D', 'L', '1', '6', 0U, 0U,
    };
    const auto info = atk::proto::decode_order2_device_info(ord2);
    atk::test::check(info.has_value() && info->fpga_version == 120U &&
                         info->min_app_version == 1066U && info->model_view() == "ATK-DL16" &&
                         info->is_supported_dl16(),
                     "order=2 valid DL16 info");

    std::array<std::uint8_t, 19U> bad_ver = ord2;
    bad_ver.at(6) = 14U; // 114 < 115
    const auto bad_info = atk::proto::decode_order2_device_info(bad_ver);
    atk::test::check(bad_info.has_value() && !bad_info->is_supported_dl16(),
                     "FPGA version < 115 rejected");

    // order=4 / 5 / 6
    const std::array<std::uint8_t, 4U> ord4 = {0U, 0U, 0x12U, 3U};
    const auto ack = atk::proto::decode_order4_ack(ord4);
    atk::test::check(ack.has_value() && ack->opcode == 0x12U && ack->has_status && ack->status == 3U,
                     "order=4 ack");

    const std::array<std::uint8_t, 7U> ord5 = {0U, 0U, 0x40U, 0x42U, 0x0FU, 0U, 0U};
    const auto prog = atk::proto::decode_order5_progress(ord5);
    atk::test::check(prog.has_value() && prog->samples_progress == 1'000'000ULL, "order=5 progress");

    const std::array<std::uint8_t, 3U> ord6 = {0U, 0U, 1U};
    const auto done = atk::proto::decode_order6_complete(ord6);
    atk::test::check(done.has_value() && done->is_stream_overflow(), "order=6 stream overflow");
}

void test_order3_and_readout_timeout() {
    // order=3 正常裁剪、负裁剪报错、RLE 超容/超带宽
    std::array<std::uint8_t, 88U> ord3{};
    ord3.at(2) = 5U; // trig_off = 5
    // CH0 bytes = 200 (1600 bits > depth 1000); CH1 bytes = 100 (800 bits <= depth 1000)
    ord3.at(7) = 200U;
    ord3.at(12) = 100U;
    ord3.at(87) = 0U;
    const auto off_res =
        atk::proto::decode_order3_trigger_offset(ord3, atk::proto::CaptureMode::buffer, true);
    atk::test::check(off_res.has_value() && off_res->trigger_offset == 5ULL, "order=3 decoded");
    const auto skips = atk::proto::compute_buffer_skip_bits(*off_res, 0x0003U, 1000ULL, 100ULL);
    atk::test::check(skips.has_value() && skips->at(0) == 1495ULL && skips->at(1) == 0ULL,
                     "normal buffer skip_bits computed");

    // 负结果报错（pre + trig_off > bytes*8）
    const auto neg_skip =
        atk::proto::compute_buffer_skip_bits(*off_res, 0x0003U, 1000ULL, 2000ULL);
    atk::test::check(!neg_skip.has_value() &&
                         neg_skip.error() == atk::proto::ProtoError::invalid_skip_bits,
                     "negative skip_bits must error");

    // RLE 超容（flags.bit0）按最小非零 bytes 对齐
    ord3.at(87) = 1U;
    const auto cap_ovf =
        atk::proto::decode_order3_trigger_offset(ord3, atk::proto::CaptureMode::buffer, true);
    atk::test::check(cap_ovf.has_value() && cap_ovf->capacity_overflow &&
                         !cap_ovf->bandwidth_overflow,
                     "order=3 capacity overflow flag");
    const auto ovf_skips =
        atk::proto::compute_buffer_skip_bits(*cap_ovf, 0x0003U, 1000ULL, 100ULL);
    atk::test::check(ovf_skips.has_value() && ovf_skips->at(0) == 800ULL && ovf_skips->at(1) == 0ULL,
                     "capacity overflow skip_bits == (bytes - min) * 8");

    // READOUT 超时公式（契约 A1）
    atk::test::check(
        approx_equal(atk::proto::compute_readout_timeout_s(1'000'000ULL, 100'000ULL, 20'000'000ULL),
                     2.0),
        "short capture clamped to 2.0s");
    atk::test::check(
        approx_equal(atk::proto::compute_readout_timeout_s(50'000'000ULL, 5'000'000ULL,
                                                           10'000'000ULL),
                     4.5 + ((3.0 * 50'000'000.0) / 20'000'000.0)),
        "long capture timeout matches formula");
}

} // namespace

int main() {
    test_threshold_encoding();
    test_sample_rate_table();
    test_config_0x11_payload();
    test_trigger_0x12_encoding();
    test_trigger_0x12_frozen_semantics();
    test_pwm_0x17_encoding();
    test_mcu_and_order2_4_5_6_decoders();
    test_order3_and_readout_timeout();
    static_cast<void>(std::puts("test_proto_codec: ok"));
    return 0;
}
