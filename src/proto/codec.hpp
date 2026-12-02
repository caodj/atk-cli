#pragma once

// ============================================================================
// 协议参数编码器、校验器与上行帧解码器（DL16_PROTOCOL.md §3.3, §5, §7, §9）
//
// 纯内存实现：零堆分配，不依赖 libusb / 文件系统 / 时钟。
// ============================================================================

#include "proto/constants.hpp"
#include "proto/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::proto {

enum class CaptureMode : std::uint8_t {
    buffer = 0U,
    stream = 1U,
};

// --- 阈值编码（SPEC REQ-PROTO-03、DL16_PROTOCOL.md §7.1）---

struct EncodedThreshold {
    std::uint8_t wire_byte{0U};
    std::int64_t actual_uv{0};
    double actual_v{0.0};
};

// 参数 threshold_uv 为精确十进制微伏（1.0 V == 1'000'000），按远离 0 精确取整。
[[nodiscard]] std::expected<EncodedThreshold, ProtoError>
encode_threshold(std::int64_t threshold_uv) noexcept;

// --- 采样率码表与可用性校验（SPEC §4.6、DL16_PROTOCOL.md §7.4）---

struct SampleRateInfo {
    std::uint8_t index{0U};     // 表 7.4 序号 0..13
    std::uint8_t wire_code{0U}; // 下发码 = index + 1
    std::uint64_t rate_hz{0ULL};
    std::uint64_t period_ns{0ULL}; // 10^9 / rate_hz（精确整数）
};

struct AvailableRates {
    std::array<std::uint64_t, k_sample_rate_count> rates_hz{};
    std::size_t count{0U};
};

// 查询并校验采样率在 v1 对应模式与启用通道数下是否可用（拒绝 Plus 专有档位 12/13）。
// allow_oversubscribed_bandwidth 仅用于 capture 隐藏选项（Gate 3 C2 硬件 Stream 溢出
// 注入，SPEC §5.2/§7.2）：跳过 Stream 模式 rate×channels ≤ 320e6 的产物带宽校验，
// 其余校验（档位仍限 Stream 0..9、通道数 1..16）不变；默认 false，行为与原契约一致。
[[nodiscard]] std::expected<SampleRateInfo, ProtoError>
lookup_sample_rate(std::uint64_t rate_hz, CaptureMode mode, std::uint8_t enabled_channel_count,
                   bool allow_oversubscribed_bandwidth = false) noexcept;

// 列出 v1 当前模式与启用通道数下的全部可用档位（供错误 hint 展示）。
[[nodiscard]] AvailableRates available_sample_rates(CaptureMode mode,
                                                    std::uint8_t enabled_channel_count) noexcept;

// --- 0x11 采集参数载荷（13 字节，DL16_PROTOCOL.md §7.1）---

struct CaptureConfigParams {
    CaptureMode mode{CaptureMode::buffer};
    bool rle_enabled{false};
    std::int64_t threshold_uv{0};
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t depth{0ULL};
    std::uint8_t pre_trigger_pct{10U};
    std::uint8_t enabled_channel_count{1U};
    // 仅 capture 隐藏选项（硬件 Stream 溢出注入）置 true：Stream 采样率校验跳过
    // 320e6 带宽上限（SPEC §5.2/§7.2）。
    bool allow_oversubscribed_bandwidth{false};
};

struct EncodedConfig {
    std::array<std::uint8_t, k_config_payload_len> payload{};
    std::int64_t actual_threshold_uv{0};
    double actual_threshold_v{0.0};
    std::uint64_t pre_trigger_depth{0ULL};
    std::uint8_t rate_code{0U};
};

[[nodiscard]] std::expected<EncodedConfig, ProtoError>
encode_config_payload(const CaptureConfigParams& params) noexcept;

// --- 0x12 简单触发载荷（10 字节，SPEC §4.5、DL16_PROTOCOL.md §7.3；
// 10 字节长度、AND 语义与条件半字节值已由 Gate 2 §12.1 冻结）---

// 枚举值与 DL16_PROTOCOL.md §7.3 3-bit 编码 [high, falling, rising] 一致；
// 加上使能位 bit3 后得到半字节冻结值：low=0x8、rising=0x9、falling=0xA、
// either=0xB（双沿，§12.1 复测有效）、high=0xC、dont_care=0xF。
enum class TriggerCondition : std::uint8_t {
    low = 0U,       // 000
    rising = 1U,    // 001
    falling = 2U,   // 010
    either = 3U,    // 011
    high = 4U,      // 100
    dont_care = 7U, // 111
};

struct TriggerTerm {
    std::uint8_t channel{0U};
    TriggerCondition condition{TriggerCondition::dont_care};
};

[[nodiscard]] constexpr bool is_edge_condition(TriggerCondition cond) noexcept {
    return cond == TriggerCondition::rising || cond == TriggerCondition::falling ||
           cond == TriggerCondition::either;
}

// 载荷布局：字节 0..7 每字节编码两个通道（偶数高半字节、奇数低半字节），
// 未启用通道半字节为 0x0；字节 8：immediate ? 1 : 0；字节 9 恒为 0。
// 拒绝 16 个半字节全部为 0 的载荷（DL16_PROTOCOL.md §12.1 E21..E24：设备进入
// 不回传数据也永不完成的退化态）。
[[nodiscard]] std::expected<std::array<std::uint8_t, k_trigger_payload_len>, ProtoError>
encode_trigger_payload(std::uint16_t enabled_channel_mask, std::span<const TriggerTerm> terms,
                       bool immediate) noexcept;

// --- 0x17 PWM 载荷（SPEC §4.7、DL16_PROTOCOL.md §9）---

struct EncodedPwmEnable {
    std::array<std::uint8_t, k_pwm_enable_payload_len> payload{};
    std::uint32_t period{0U};
    std::uint32_t high{0U};
    double actual_freq_hz{0.0};
    double actual_duty_pct{0.0};
};

// 参数 duty_micro_pct 为精确十进制百万分比占空比（1.0% == 1'000'000）。
[[nodiscard]] std::expected<EncodedPwmEnable, ProtoError>
encode_pwm_enable(std::uint8_t channel, std::uint64_t freq_hz,
                  std::int64_t duty_micro_pct) noexcept;

[[nodiscard]] std::expected<std::array<std::uint8_t, k_pwm_disable_payload_len>, ProtoError>
encode_pwm_disable(std::uint8_t channel) noexcept;

// --- MCU 0x81 应答解码（DL16_PROTOCOL.md §5.1）---

struct McuVersionReply {
    std::uint8_t app_state{0U};
    std::uint8_t ver_hi{0U};
    std::uint8_t ver_lo{0U};
    std::uint8_t device_version{0U};
    std::uint8_t reserved{0U};
    std::uint8_t level{0U};

    [[nodiscard]] constexpr bool is_normal_app() const noexcept {
        return app_state == k_mcu_state_app;
    }

    [[nodiscard]] constexpr bool is_bootloader() const noexcept {
        return app_state == k_mcu_state_bootloader;
    }

    [[nodiscard]] constexpr std::uint16_t version_number() const noexcept {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(ver_hi) * 10U) + ver_lo);
    }
};

[[nodiscard]] std::expected<McuVersionReply, ProtoError>
decode_mcu_version_reply(std::span<const std::uint8_t> data) noexcept;

// 识别上游启发式升级态包（buf[0] > 200 && buf[511] > 200，DL16_PROTOCOL.md §5.1）。
[[nodiscard]] bool is_mcu_bootloader_heuristic_packet(std::span<const std::uint8_t> data) noexcept;

// --- 上行 order 2 / 3 / 4 / 5 / 6 解码（DL16_PROTOCOL.md §3.3, §5.2, §7.2）---

struct DeviceInfoReply {
    static constexpr std::size_t k_max_model_len = 64U; // DL16_PROTOCOL.md §5.2 ([CLI])

    std::uint8_t fpga_status{0U};
    std::uint8_t usb_speed_code{0U};
    std::uint8_t reserved{0U};
    std::uint8_t fpga_ver_hi{0U};
    std::uint8_t fpga_ver_lo{0U};
    std::uint16_t fpga_version{0U};
    std::uint16_t min_app_version{0U};
    std::array<char, k_max_model_len> model_name{};
    std::size_t model_name_len{0U};

    [[nodiscard]] std::string_view model_view() const noexcept {
        return std::string_view{model_name.data(), model_name_len};
    }

    [[nodiscard]] bool is_supported_dl16() const noexcept;
};

[[nodiscard]] std::expected<DeviceInfoReply, ProtoError>
decode_order2_device_info(std::span<const std::uint8_t> payload) noexcept;

struct TriggerOffsetReply {
    std::uint64_t trigger_offset{0ULL};
    std::array<std::uint64_t, k_channel_count> channel_bytes{};
    bool has_channel_bytes{false};
    bool has_rle_flags{false};
    bool capacity_overflow{false};
    bool bandwidth_overflow{false};
};

[[nodiscard]] std::expected<TriggerOffsetReply, ProtoError>
decode_order3_trigger_offset(std::span<const std::uint8_t> payload, CaptureMode mode,
                             bool rle_enabled) noexcept;

// 按 DL16_PROTOCOL.md §7.2 与契约 E3 计算 Buffer 模式各通道 skip_bits。
[[nodiscard]] std::expected<std::array<std::uint64_t, k_channel_count>, ProtoError>
compute_buffer_skip_bits(const TriggerOffsetReply& reply, std::uint16_t enabled_channel_mask,
                         std::uint64_t depth, std::uint64_t pre_trigger_depth) noexcept;

struct AckReply {
    std::uint8_t opcode{0U};
    std::uint8_t status{0U};
    bool has_status{false};
};

[[nodiscard]] std::expected<AckReply, ProtoError>
decode_order4_ack(std::span<const std::uint8_t> payload) noexcept;

struct ProgressReply {
    std::uint64_t samples_progress{0ULL};
};

[[nodiscard]] std::expected<ProgressReply, ProtoError>
decode_order5_progress(std::span<const std::uint8_t> payload) noexcept;

struct CompleteReply {
    std::uint8_t status_byte{0U};
    bool has_status{false};

    [[nodiscard]] constexpr bool is_stream_overflow() const noexcept {
        return has_status && status_byte == k_stream_complete_overflow;
    }
};

[[nodiscard]] std::expected<CompleteReply, ProtoError>
decode_order6_complete(std::span<const std::uint8_t> payload) noexcept;

// Buffer [READOUT] 总超时（秒）：max(2 s, (samples - pre) / rate + 3 * samples / 20e6 s)。
// 读出按"行"进行，速率约 20.5e6 行/s 且与启用通道数无关（DL16_PROTOCOL.md §12），留 3 倍余量。
[[nodiscard]] double compute_readout_timeout_s(std::uint64_t samples,
                                               std::uint64_t pre_trigger_depth,
                                               std::uint64_t rate_hz) noexcept;

} // namespace atk::proto
