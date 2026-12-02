#include "proto/codec.hpp"

#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <string_view>

namespace atk::proto {
namespace {

// DL16_PROTOCOL.md §7.4 采样率离散表（序号 0..13）
constexpr std::array<std::uint64_t, k_sample_rate_count> k_sample_rates_hz = {
    1'000'000ULL,   2'000'000ULL,   4'000'000ULL,   5'000'000ULL,   10'000'000ULL,
    20'000'000ULL,  25'000'000ULL,  40'000'000ULL,  50'000'000ULL,  100'000'000ULL,
    200'000'000ULL, 250'000'000ULL, 500'000'000ULL, 1'000'000'000ULL,
};

constexpr std::uint64_t k_ns_per_second = 1'000'000'000ULL; // 纯单位换算常量（1 s = 10^9 ns），非协议常量

// 条件半字节冻结值 = 使能位 + 3-bit 枚举，编译期校验两者一致（DL16_PROTOCOL.md §7.3 / §12.1）。
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::low)) ==
              k_trigger_nibble_low);
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::rising)) ==
              k_trigger_nibble_rising);
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::falling)) ==
              k_trigger_nibble_falling);
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::either)) ==
              k_trigger_nibble_either);
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::high)) ==
              k_trigger_nibble_high);
static_assert((k_nibble_enable_bit | static_cast<unsigned>(TriggerCondition::dont_care)) ==
              k_trigger_nibble_dont_care);

[[nodiscard]] std::uint8_t& byte_at(std::span<std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

[[nodiscard]] std::uint8_t byte_at(std::span<const std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

void write_u32_le(std::span<std::uint8_t> dst, std::size_t offset, std::uint32_t value) noexcept {
    byte_at(dst, offset) = static_cast<std::uint8_t>(value & 0xFFU);
    byte_at(dst, offset + 1U) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    byte_at(dst, offset + 2U) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    byte_at(dst, offset + 3U) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

void write_u40_le(std::span<std::uint8_t> dst, std::size_t offset, std::uint64_t value) noexcept {
    for (std::size_t byte_idx = 0U; byte_idx < 5U; ++byte_idx) {
        byte_at(dst, offset + byte_idx) =
            static_cast<std::uint8_t>((value >> (byte_idx * 8U)) & 0xFFULL);
    }
}

[[nodiscard]] std::uint64_t read_u40_le(std::span<const std::uint8_t> src,
                                        std::size_t offset) noexcept {
    std::uint64_t value = 0ULL;
    for (std::size_t byte_idx = 0U; byte_idx < 5U; ++byte_idx) {
        value |= static_cast<std::uint64_t>(byte_at(src, offset + byte_idx)) << (byte_idx * 8U);
    }
    return value;
}

[[nodiscard]] bool is_rate_allowed(std::size_t rate_index, CaptureMode mode,
                                   std::uint8_t enabled_channel_count,
                                   bool allow_oversubscribed_bandwidth) noexcept {
    if (enabled_channel_count == 0U || enabled_channel_count > k_channel_count) {
        return false;
    }
    if (mode == CaptureMode::buffer) {
        return rate_index <= k_buffer_v1_max_rate_index;
    }
    if (allow_oversubscribed_bandwidth) {
        // Gate 3 C2：硬件 Stream 溢出注入路径（SPEC §5.2/§7.2 隐藏选项）——放开
        // Stream 模式的 GUI 档位上限与 320e6 带宽上限，允许以普通版硬件档位
        // 0..11 的任意 rate×channels 组合逼出设备侧 order=6 溢出上报。
        // Plus 专有档位 12/13 仍然拦截（SPEC §4.6）。
        return rate_index <= k_buffer_v1_max_rate_index;
    }
    if (rate_index > k_stream_max_rate_index) {
        return false;
    }
    const std::uint64_t bandwidth =
        k_sample_rates_hz.at(rate_index) * static_cast<std::uint64_t>(enabled_channel_count);
    return bandwidth <= k_stream_max_bandwidth_hz;
}

[[nodiscard]] bool apply_single_trigger_term(const TriggerTerm& term,
                                             std::uint16_t enabled_channel_mask,
                                             std::uint16_t& seen_mask, std::size_t& edge_count,
                                             std::array<TriggerCondition, k_channel_count>& conds) noexcept {
    if (term.channel >= k_channel_count || term.condition == TriggerCondition::dont_care) {
        return false;
    }
    const auto ch_bit = static_cast<std::uint16_t>(1U << term.channel);
    if ((enabled_channel_mask & ch_bit) == 0U || (seen_mask & ch_bit) != 0U) {
        return false;
    }
    seen_mask = static_cast<std::uint16_t>(seen_mask | ch_bit);
    if (is_edge_condition(term.condition)) {
        ++edge_count;
        if (edge_count > k_trigger_max_edge_conditions) {
            return false;
        }
    }
    conds.at(term.channel) = term.condition;
    return true;
}

[[nodiscard]] std::expected<std::array<TriggerCondition, k_channel_count>, ProtoError>
validate_trigger_terms(std::uint16_t enabled_channel_mask, std::span<const TriggerTerm> terms,
                       bool immediate) noexcept {
    if (enabled_channel_mask == 0U) {
        return std::unexpected(ProtoError::unsupported_trigger);
    }
    std::array<TriggerCondition, k_channel_count> conds{};
    conds.fill(TriggerCondition::dont_care);

    if (immediate) {
        if (!terms.empty()) {
            return std::unexpected(ProtoError::unsupported_trigger);
        }
        return conds;
    }
    if (terms.empty()) {
        return std::unexpected(ProtoError::unsupported_trigger);
    }

    std::uint16_t seen_mask = 0U;
    std::size_t edge_count = 0U;
    for (const TriggerTerm& term : terms) {
        if (!apply_single_trigger_term(term, enabled_channel_mask, seen_mask, edge_count, conds)) {
            return std::unexpected(ProtoError::unsupported_trigger);
        }
    }
    return conds;
}

[[nodiscard]] std::array<std::uint64_t, k_channel_count>
compute_overflow_skip_bits(const TriggerOffsetReply& reply,
                           std::uint16_t enabled_channel_mask) noexcept {
    std::array<std::uint64_t, k_channel_count> skip_bits{};
    std::uint64_t min_bytes = std::numeric_limits<std::uint64_t>::max();
    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        const auto ch_bit = static_cast<std::uint16_t>(1U << ch_idx);
        const std::uint64_t ch_bytes = reply.channel_bytes.at(ch_idx);
        if ((enabled_channel_mask & ch_bit) != 0U && ch_bytes != 0ULL) {
            min_bytes = std::min(min_bytes, ch_bytes);
        }
    }
    if (min_bytes == std::numeric_limits<std::uint64_t>::max()) {
        return skip_bits;
    }
    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        const auto ch_bit = static_cast<std::uint16_t>(1U << ch_idx);
        const std::uint64_t ch_bytes = reply.channel_bytes.at(ch_idx);
        if ((enabled_channel_mask & ch_bit) != 0U && ch_bytes != 0ULL) {
            skip_bits.at(ch_idx) = (ch_bytes - min_bytes) * 8ULL;
        }
    }
    return skip_bits;
}

} // namespace

std::expected<EncodedThreshold, ProtoError> encode_threshold(std::int64_t threshold_uv) noexcept {
    if (threshold_uv < k_threshold_min_uv || threshold_uv > k_threshold_max_uv) {
        return std::unexpected(ProtoError::threshold_out_of_range);
    }

    // 统一采用“远离 0 精确十进制取整”（SPEC REQ-PROTO-03）
    const std::uint64_t abs_uv = (threshold_uv < 0) ? static_cast<std::uint64_t>(-threshold_uv)
                                                    : static_cast<std::uint64_t>(threshold_uv);
    // 派生量：非协议新值，出处随 k_threshold_step_uv（DL16_PROTOCOL.md §7.1，0.1 V 步进）。
    constexpr auto k_step_u64 = static_cast<std::uint64_t>(k_threshold_step_uv);
    constexpr std::uint64_t k_half_step_u64 = k_step_u64 / 2ULL; // 远离 0 取整的 +0.5 步（§7.1）
    const auto magnitude = static_cast<std::uint8_t>((abs_uv + k_half_step_u64) / k_step_u64);
    const bool is_negative = (threshold_uv < 0) && (magnitude > 0U);
    const auto wire_byte =
        is_negative ? static_cast<std::uint8_t>(k_threshold_neg_bit | magnitude) : magnitude;
    const std::int64_t signed_tenths =
        is_negative ? -static_cast<std::int64_t>(magnitude) : static_cast<std::int64_t>(magnitude);
    const std::int64_t actual_uv = signed_tenths * k_threshold_step_uv;
    const double actual_v = static_cast<double>(signed_tenths) / 10.0;

    return EncodedThreshold{.wire_byte = wire_byte, .actual_uv = actual_uv, .actual_v = actual_v};
}

std::expected<SampleRateInfo, ProtoError>
lookup_sample_rate(std::uint64_t rate_hz, CaptureMode mode, std::uint8_t enabled_channel_count,
                   bool allow_oversubscribed_bandwidth) noexcept {
    for (std::size_t idx = 0U; idx < k_sample_rate_count; ++idx) {
        if (k_sample_rates_hz.at(idx) != rate_hz) {
            continue;
        }
        if (!is_rate_allowed(idx, mode, enabled_channel_count, allow_oversubscribed_bandwidth)) {
            return std::unexpected(ProtoError::unsupported_rate);
        }
        const auto rate_idx = static_cast<std::uint8_t>(idx);
        return SampleRateInfo{
            .index = rate_idx,
            .wire_code = static_cast<std::uint8_t>(rate_idx + 1U),
            .rate_hz = rate_hz,
            .period_ns = k_ns_per_second / rate_hz,
        };
    }
    return std::unexpected(ProtoError::unsupported_rate);
}

AvailableRates available_sample_rates(CaptureMode mode,
                                      std::uint8_t enabled_channel_count) noexcept {
    AvailableRates result{};
    for (std::size_t idx = 0U; idx < k_sample_rate_count; ++idx) {
        if (is_rate_allowed(idx, mode, enabled_channel_count, false)) {
            result.rates_hz.at(result.count) = k_sample_rates_hz.at(idx);
            ++result.count;
        }
    }
    return result;
}

std::expected<EncodedConfig, ProtoError>
encode_config_payload(const CaptureConfigParams& params) noexcept {
    if (params.mode == CaptureMode::stream && params.rle_enabled) {
        return std::unexpected(ProtoError::invalid_argument);
    }
    if (params.depth == 0ULL || params.depth > k_u40_max) {
        return std::unexpected(ProtoError::invalid_argument);
    }
    if (params.mode == CaptureMode::buffer && params.pre_trigger_pct > 100U) {
        return std::unexpected(ProtoError::invalid_argument);
    }

    const auto threshold = encode_threshold(params.threshold_uv);
    if (!threshold.has_value()) {
        return std::unexpected(threshold.error());
    }
    const auto rate =
        lookup_sample_rate(params.sample_rate_hz, params.mode, params.enabled_channel_count,
                           params.allow_oversubscribed_bandwidth);
    if (!rate.has_value()) {
        return std::unexpected(rate.error());
    }

    EncodedConfig encoded{};
    std::uint8_t mode_byte = 0U;
    if (params.mode == CaptureMode::buffer) {
        mode_byte = static_cast<std::uint8_t>(
            k_mode_buffer_bit | (params.rle_enabled ? k_mode_rle_bit : 0U));
    }

    const std::uint64_t pre_depth =
        (params.mode == CaptureMode::buffer)
            ? (params.depth / 100ULL) * static_cast<std::uint64_t>(params.pre_trigger_pct)
            : k_stream_pre_trigger_depth;

    encoded.payload.at(0) = mode_byte;
    encoded.payload.at(1) = threshold->wire_byte;
    encoded.payload.at(2) = rate->wire_code;
    write_u40_le(encoded.payload, 3U, params.depth);
    write_u40_le(encoded.payload, 8U, pre_depth);
    encoded.actual_threshold_uv = threshold->actual_uv;
    encoded.actual_threshold_v = threshold->actual_v;
    encoded.pre_trigger_depth = pre_depth;
    encoded.rate_code = rate->wire_code;
    return encoded;
}

std::expected<std::array<std::uint8_t, k_trigger_payload_len>, ProtoError>
encode_trigger_payload(std::uint16_t enabled_channel_mask, std::span<const TriggerTerm> terms,
                       bool immediate) noexcept {
    const auto conds_res = validate_trigger_terms(enabled_channel_mask, terms, immediate);
    if (!conds_res.has_value()) {
        return std::unexpected(conds_res.error());
    }
    const auto& conds = *conds_res;

    std::array<std::uint8_t, k_trigger_payload_len> payload{};
    bool any_enabled_nibble = false;
    for (std::size_t pair_idx = 0U; pair_idx < 8U; ++pair_idx) {
        const std::size_t even_ch = pair_idx * 2U;
        const std::size_t odd_ch = even_ch + 1U;

        unsigned high_nibble = k_trigger_nibble_disabled;
        if ((enabled_channel_mask & static_cast<std::uint16_t>(1U << even_ch)) != 0U) {
            high_nibble = static_cast<unsigned>(k_nibble_enable_bit) |
                          static_cast<unsigned>(conds.at(even_ch));
            any_enabled_nibble = true;
        }

        unsigned low_nibble = k_trigger_nibble_disabled;
        if ((enabled_channel_mask & static_cast<std::uint16_t>(1U << odd_ch)) != 0U) {
            low_nibble = static_cast<unsigned>(k_nibble_enable_bit) |
                         static_cast<unsigned>(conds.at(odd_ch));
            any_enabled_nibble = true;
        }

        payload.at(pair_idx) = static_cast<std::uint8_t>((high_nibble << 4U) | low_nibble);
    }

    // DL16_PROTOCOL.md §12.1（E21..E24）：16 个半字节全部为 0 的载荷会让设备
    // 立即开始采集、progress 爬升但不回传数据也永不完成（退化态），禁止下发。
    if (!any_enabled_nibble) {
        return std::unexpected(ProtoError::unsupported_trigger);
    }

    payload.at(8) = immediate ? k_trigger_immediate_yes : k_trigger_immediate_no;
    payload.at(9) = 0U; // 字节 9 恒为 0（DL16_PROTOCOL.md §7.3 / §12.1 官方样本）
    return payload;
}

std::expected<EncodedPwmEnable, ProtoError>
encode_pwm_enable(std::uint8_t channel, std::uint64_t freq_hz,
                  std::int64_t duty_micro_pct) noexcept {
    if (channel >= k_pwm_channel_count) {
        return std::unexpected(ProtoError::invalid_pwm);
    }
    if (freq_hz < k_pwm_freq_min_hz || freq_hz > k_pwm_freq_max_hz) {
        return std::unexpected(ProtoError::invalid_pwm);
    }
    if (duty_micro_pct < k_pwm_duty_min_micro_pct || duty_micro_pct > k_pwm_duty_max_micro_pct) {
        return std::unexpected(ProtoError::invalid_pwm);
    }

    // period = round_half_away_from_zero(200e6 / freq_hz)，全程精确整数运算
    const std::uint64_t period_quot = k_pwm_clock_hz / freq_hz;
    const std::uint64_t period_rem = k_pwm_clock_hz % freq_hz;
    const std::uint64_t period_u64 =
        period_quot + (((period_rem * 2ULL) >= freq_hz) ? 1ULL : 0ULL);
    if (period_u64 == 0ULL || period_u64 > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(ProtoError::invalid_pwm);
    }
    const auto period = static_cast<std::uint32_t>(period_u64);

    // high = round_half_away_from_zero(period * duty_micro_pct / (100 * 10^6))
    // 派生量：分母 100 × 10^6（high = round(period × duty / 100)，DL16_PROTOCOL.md §9）。
    constexpr std::uint64_t k_duty_den =
        100ULL * static_cast<std::uint64_t>(k_decimal_micro_scale);
    const std::uint64_t high_num = period_u64 * static_cast<std::uint64_t>(duty_micro_pct);
    const std::uint64_t high_u64 = (high_num + (k_duty_den / 2ULL)) / k_duty_den;
    if (high_u64 == 0ULL || high_u64 >= period_u64) {
        return std::unexpected(ProtoError::invalid_pwm);
    }
    const auto high = static_cast<std::uint32_t>(high_u64);

    EncodedPwmEnable result{};
    result.payload.at(0) = (channel == 0U) ? k_pwm0_enable_sel : k_pwm1_enable_sel;
    write_u32_le(result.payload, 1U, period);
    write_u32_le(result.payload, 5U, high);
    result.period = period;
    result.high = high;
    result.actual_freq_hz =
        static_cast<double>(k_pwm_clock_hz) / static_cast<double>(period);
    result.actual_duty_pct =
        (static_cast<double>(high) / static_cast<double>(period)) * 100.0;
    return result;
}

std::expected<std::array<std::uint8_t, k_pwm_disable_payload_len>, ProtoError>
encode_pwm_disable(std::uint8_t channel) noexcept {
    if (channel >= k_pwm_channel_count) {
        return std::unexpected(ProtoError::invalid_pwm);
    }
    return std::array<std::uint8_t, k_pwm_disable_payload_len>{
        (channel == 0U) ? k_pwm0_disable_sel : k_pwm1_disable_sel,
    };
}

std::expected<McuVersionReply, ProtoError>
decode_mcu_version_reply(std::span<const std::uint8_t> data) noexcept {
    if (data.size() < k_mcu_reply_min_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    if (byte_at(data, 0U) != k_frame_header || byte_at(data, 1U) != k_mcu_op_version ||
        byte_at(data, 2U) != k_mcu_reply_fixed_byte2) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    return McuVersionReply{
        .app_state = byte_at(data, 3U),
        .ver_hi = byte_at(data, 4U),
        .ver_lo = byte_at(data, 5U),
        .device_version = byte_at(data, 6U),
        .reserved = byte_at(data, 7U),
        .level = byte_at(data, 8U),
    };
}

bool is_mcu_bootloader_heuristic_packet(std::span<const std::uint8_t> data) noexcept {
    if (data.size() < k_mcu_frame_size) {
        return false;
    }
    return byte_at(data, 0U) >= k_mcu_bootloader_heuristic_min &&
           byte_at(data, k_mcu_frame_size - 1U) >= k_mcu_bootloader_heuristic_min;
}

bool DeviceInfoReply::is_supported_dl16() const noexcept {
    if (fpga_status != k_fpga_status_ok || fpga_version < k_fpga_min_version) {
        return false;
    }
    const std::string_view name = model_view();
    return !name.empty() && name.contains(k_expected_model_substring);
}

std::expected<DeviceInfoReply, ProtoError>
decode_order2_device_info(std::span<const std::uint8_t> payload) noexcept {
    if (payload.size() < k_order2_min_payload_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }

    DeviceInfoReply info{};
    info.fpga_status = byte_at(payload, 2U);
    info.usb_speed_code = byte_at(payload, 3U);
    info.reserved = byte_at(payload, 4U);
    info.fpga_ver_hi = byte_at(payload, 5U);
    info.fpga_ver_lo = byte_at(payload, 6U);
    info.fpga_version = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(info.fpga_ver_hi) * 100U) + info.fpga_ver_lo);
    info.min_app_version = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(byte_at(payload, 7U)) * 100U) + byte_at(payload, 8U));

    std::size_t raw_len = payload.size() - k_order2_min_payload_len;
    while (raw_len > 0U && byte_at(payload, k_order2_min_payload_len + raw_len - 1U) == 0U) {
        --raw_len;
    }
    const std::size_t copy_len = std::min(raw_len, DeviceInfoReply::k_max_model_len);
    for (std::size_t idx = 0U; idx < copy_len; ++idx) {
        info.model_name.at(idx) = static_cast<char>(byte_at(payload, k_order2_min_payload_len + idx));
    }
    info.model_name_len = copy_len;
    return info;
}

std::expected<TriggerOffsetReply, ProtoError>
decode_order3_trigger_offset(std::span<const std::uint8_t> payload, CaptureMode mode,
                             bool rle_enabled) noexcept {
    std::size_t min_len = k_order3_stream_min_len;
    if (mode == CaptureMode::buffer) {
        min_len = rle_enabled ? k_order3_rle_min_len : k_order3_buffer_min_len;
    }
    if (payload.size() < min_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }

    TriggerOffsetReply reply{};
    reply.trigger_offset = read_u40_le(payload, 2U);

    if (mode == CaptureMode::buffer) {
        reply.has_channel_bytes = true;
        for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
            reply.channel_bytes.at(ch_idx) = read_u40_le(payload, 7U + (ch_idx * 5U));
        }
        if (rle_enabled) {
            reply.has_rle_flags = true;
            const std::uint8_t flags = byte_at(payload, k_order3_buffer_min_len);
            reply.capacity_overflow = (flags & k_order3_flag_capacity_overflow) != 0U;
            reply.bandwidth_overflow = (flags & k_order3_flag_bandwidth_overflow) != 0U;
        }
    }
    return reply;
}

std::expected<std::array<std::uint64_t, k_channel_count>, ProtoError>
compute_buffer_skip_bits(const TriggerOffsetReply& reply, std::uint16_t enabled_channel_mask,
                         std::uint64_t depth, std::uint64_t pre_trigger_depth) noexcept {
    if (!reply.has_channel_bytes) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    if (reply.capacity_overflow) {
        return compute_overflow_skip_bits(reply, enabled_channel_mask);
    }

    std::array<std::uint64_t, k_channel_count> skip_bits{};
    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        const auto ch_bit = static_cast<std::uint16_t>(1U << ch_idx);
        if ((enabled_channel_mask & ch_bit) == 0U) {
            continue;
        }
        const std::uint64_t ch_bytes = reply.channel_bytes.at(ch_idx);
        const std::uint64_t total_bits = ch_bytes * 8ULL;
        if (ch_bytes == 0ULL || total_bits <= depth) {
            skip_bits.at(ch_idx) = 0ULL;
            continue;
        }
        if (total_bits < pre_trigger_depth ||
            (total_bits - pre_trigger_depth) < reply.trigger_offset) {
            return std::unexpected(ProtoError::invalid_skip_bits);
        }
        skip_bits.at(ch_idx) = total_bits - pre_trigger_depth - reply.trigger_offset;
    }
    return skip_bits;
}

std::expected<AckReply, ProtoError> decode_order4_ack(std::span<const std::uint8_t> payload) noexcept {
    if (payload.size() < k_order4_min_payload_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    AckReply reply{};
    reply.opcode = byte_at(payload, 2U);
    if (payload.size() >= 4U) {
        reply.status = byte_at(payload, 3U);
        reply.has_status = true;
    }
    return reply;
}

std::expected<ProgressReply, ProtoError>
decode_order5_progress(std::span<const std::uint8_t> payload) noexcept {
    if (payload.size() < k_order5_min_payload_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    return ProgressReply{.samples_progress = read_u40_le(payload, 2U)};
}

std::expected<CompleteReply, ProtoError>
decode_order6_complete(std::span<const std::uint8_t> payload) noexcept {
    if (payload.size() < k_order6_min_payload_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    CompleteReply reply{};
    if (payload.size() >= 3U) {
        reply.status_byte = byte_at(payload, 2U);
        reply.has_status = true;
    }
    return reply;
}

double compute_readout_timeout_s(std::uint64_t samples, std::uint64_t pre_trigger_depth,
                                 std::uint64_t rate_hz) noexcept {
    if (rate_hz == 0ULL) {
        return k_readout_min_timeout_s;
    }
    const std::uint64_t post_samples =
        (samples > pre_trigger_depth) ? (samples - pre_trigger_depth) : 0ULL;
    const double post_time_s =
        static_cast<double>(post_samples) / static_cast<double>(rate_hz);
    const double transfer_time_s = (3.0 * static_cast<double>(samples)) / k_readout_rows_per_s;
    return std::max(k_readout_min_timeout_s, post_time_s + transfer_time_s);
}

} // namespace atk::proto
