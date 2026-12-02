#pragma once

// ============================================================================
// DL16 已核实协议常量（SPEC REQ-PROTO-02）
//
// 本文件仅存放可溯源至 docs/DL16_PROTOCOL.md（或 SPEC 明确条款）的常量；
// 严禁出现任何未冻结 [HIL-VERIFY] 值（集中放在 provisional.hpp）或禁用指令码。
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace atk::proto {

// --- USB 设备与端点（DL16_PROTOCOL.md §1）---
inline constexpr std::uint16_t k_usb_vid = 0x1A86U;      // DL16_PROTOCOL.md §1
inline constexpr std::uint16_t k_usb_pid = 0xFFCCU;      // DL16_PROTOCOL.md §1
inline constexpr int k_usb_interface = 0;                // DL16_PROTOCOL.md §1
inline constexpr std::uint8_t k_endpoint_out = 0x02U;    // DL16_PROTOCOL.md §1
inline constexpr std::uint8_t k_endpoint_in = 0x81U;     // DL16_PROTOCOL.md §1

// --- 链路层尺寸与帧界定符（DL16_PROTOCOL.md §2.1, §2.2, §2.4, §3.1, §3.2）---
inline constexpr std::size_t k_mcu_frame_size = 512U;            // DL16_PROTOCOL.md §2.1
inline constexpr std::size_t k_mcu_max_args_len = 510U;          // DL16_PROTOCOL.md §2.1 (512 - 2)
inline constexpr std::size_t k_fpga_block_size = 2048U;          // DL16_PROTOCOL.md §2.2, §2.4
inline constexpr std::size_t k_fpga_plane_bytes = 512U;          // DL16_PROTOCOL.md §2.4
inline constexpr std::size_t k_fpga_plane_u16_count = 256U;      // DL16_PROTOCOL.md §2.4
inline constexpr std::size_t k_fpga_plane_count = 4U;            // DL16_PROTOCOL.md §2.4
inline constexpr std::size_t k_async_transfer_size = 16384U;     // DL16_PROTOCOL.md §3.1
inline constexpr std::size_t k_fpga_preamble_len = 8U;           // DL16_PROTOCOL.md §2.2
inline constexpr std::size_t k_fpga_max_payload_len = 254U;      // DL16_PROTOCOL.md §2.2 (len+1 <= 255)
inline constexpr std::size_t k_fpga_outer_overhead = 16U;        // DL16_PROTOCOL.md §2.2 (8+1+2+1+4)
inline constexpr std::size_t k_upstream_header_len = 4U;         // DL16_PROTOCOL.md §3.2
inline constexpr std::size_t k_upstream_trailer_len = 2U;        // DL16_PROTOCOL.md §3.2
inline constexpr std::size_t k_upstream_frame_overhead = 6U;     // DL16_PROTOCOL.md §3.2 (4+2)
inline constexpr std::uint8_t k_frame_header = 0x0AU;            // DL16_PROTOCOL.md §2.1, §2.2, §3.2
inline constexpr std::uint8_t k_frame_trailer = 0x0BU;           // DL16_PROTOCOL.md §2.2, §3.2
inline constexpr std::uint8_t k_upstream_trailer_zero = 0x00U;   // DL16_PROTOCOL.md §3.2

// --- CRC32 参数（DL16_PROTOCOL.md §2.3）---
inline constexpr std::uint32_t k_crc32_poly = 0xEDB88320U;       // DL16_PROTOCOL.md §2.3
inline constexpr std::uint32_t k_crc32_init = 0x00000000U;       // DL16_PROTOCOL.md §2.3 (初值为 0)
inline constexpr std::uint32_t k_crc32_final_xor = 0xFFFFFFFFU;  // DL16_PROTOCOL.md §2.3

// --- 0x12 条件半字节冻结值（DL16_PROTOCOL.md §7.3 / §12.1；bit3=使能、bit2=高、bit1=下降沿、bit0=上升沿）---
inline constexpr std::uint8_t k_trigger_nibble_low = 0x8U;       // 低电平（DL16_PROTOCOL.md §7.3 / §12.1 E06）
inline constexpr std::uint8_t k_trigger_nibble_rising = 0x9U;    // 上升沿（§7.3 / §12.1 E03）
inline constexpr std::uint8_t k_trigger_nibble_falling = 0xAU;   // 下降沿（§7.3 / §12.1 E04）
inline constexpr std::uint8_t k_trigger_nibble_either = 0xBU;    // 双沿（§7.3 / §12.1 E33 Master 复测）
inline constexpr std::uint8_t k_trigger_nibble_high = 0xCU;      // 高电平（§7.3 / §12.1 E05）
inline constexpr std::uint8_t k_trigger_nibble_dont_care = 0xFU; // 启用但无条件（§7.3 / §12.1 E08、E29）
inline constexpr std::uint8_t k_trigger_nibble_disabled = 0x0U;  // DL16_PROTOCOL.md §7.3 / §12.1（0x0=未启用，不采集不回传）

// --- 允许使用的 MCU 指令码（DL16_PROTOCOL.md §4.1）---
inline constexpr std::uint8_t k_mcu_op_version = 0x81U;          // DL16_PROTOCOL.md §4.1
inline constexpr std::uint8_t k_mcu_op_reset_state = 0x87U;      // DL16_PROTOCOL.md §4.1
inline constexpr std::uint8_t k_mcu_reset_dormant = 0x00U;       // DL16_PROTOCOL.md §4.1
inline constexpr std::uint8_t k_mcu_reset_active = 0x01U;        // DL16_PROTOCOL.md §4.1

// --- MCU 版本应答常量（DL16_PROTOCOL.md §5.1）---
inline constexpr std::size_t k_mcu_reply_min_len = 9U;           // DL16_PROTOCOL.md §5.1
inline constexpr std::uint8_t k_mcu_reply_fixed_byte2 = 0x01U;   // DL16_PROTOCOL.md §5.1
inline constexpr std::uint8_t k_mcu_state_app = 0x61U;           // DL16_PROTOCOL.md §5.1
inline constexpr std::uint8_t k_mcu_state_bootloader = 0x62U;    // DL16_PROTOCOL.md §5.1
inline constexpr std::uint8_t k_mcu_bootloader_heuristic_min = 201U; // DL16_PROTOCOL.md §5.1 (>200)
inline constexpr std::uint8_t k_device_level_normal = 0U;        // DL16_PROTOCOL.md §5.1
inline constexpr std::uint8_t k_device_level_plus = 1U;          // DL16_PROTOCOL.md §5.1

// --- FPGA 下行指令码（DL16_PROTOCOL.md §4.2）---
inline constexpr std::uint8_t k_fpga_op_device_info = 0x10U;     // DL16_PROTOCOL.md §4.2
inline constexpr std::uint8_t k_fpga_op_config = 0x11U;          // DL16_PROTOCOL.md §4.2
inline constexpr std::uint8_t k_fpga_op_trigger = 0x12U;         // DL16_PROTOCOL.md §4.2
inline constexpr std::uint8_t k_fpga_op_stop = 0x15U;            // DL16_PROTOCOL.md §4.2
inline constexpr std::uint8_t k_fpga_op_pwm = 0x17U;             // DL16_PROTOCOL.md §4.2
inline constexpr std::uint8_t k_fpga_op_exit = 0x18U;            // DL16_PROTOCOL.md §4.2 (正常退出不发)

// --- 上行 order 编号（DL16_PROTOCOL.md §3.2, §3.3）---
inline constexpr std::uint8_t k_order_min = 1U;                  // DL16_PROTOCOL.md §3.2
inline constexpr std::uint8_t k_order_max = 6U;                  // DL16_PROTOCOL.md §3.2
inline constexpr std::uint8_t k_order_channel_data = 1U;         // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_order_device_info = 2U;          // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_order_trigger_offset = 3U;       // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_order_ack = 4U;                  // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_order_progress = 5U;             // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_order_complete = 6U;             // DL16_PROTOCOL.md §3.3

// --- FPGA 设备信息与应答常量（DL16_PROTOCOL.md §3.3, §5.2）---
inline constexpr std::uint8_t k_fpga_status_ok = 1U;             // DL16_PROTOCOL.md §5.2
inline constexpr std::uint16_t k_fpga_min_version = 115U;        // DL16_PROTOCOL.md §5.2
inline constexpr std::uint8_t k_usb_speed_2_0 = 2U;              // DL16_PROTOCOL.md §5.2
inline constexpr std::uint8_t k_usb_speed_3_0 = 3U;              // DL16_PROTOCOL.md §5.2
inline constexpr std::uint8_t k_trigger_ack_accepted = 3U;       // DL16_PROTOCOL.md §3.3
inline constexpr std::uint8_t k_stream_complete_overflow = 1U;   // DL16_PROTOCOL.md §3.3

// SPEC §4.1 型号识别（DL16_PROTOCOL.md §5.2 / §11 V11 / §12 Gate 2 实测冻结）：
// order=2 payload[9..len-1] 型号字段实测恰为 4 字节 "DL16"（无 \0 填充，
// 应答长度 13，`… 08 44 4c 31 36 00 0b`）；型号判断 = 非空且包含 "DL16"。
inline constexpr std::string_view k_expected_model_substring = "DL16"; // DL16_PROTOCOL.md §12 V11

// --- 通道、配置、触发、采样率与 PWM 常量（DL16_PROTOCOL.md §6, §7, §9）---
inline constexpr std::size_t k_channel_count = 16U;              // DL16_PROTOCOL.md §7.2, §7.3
inline constexpr std::size_t k_config_payload_len = 13U;         // DL16_PROTOCOL.md §7.1
inline constexpr std::size_t k_trigger_payload_len = 10U;        // DL16_PROTOCOL.md §7.3（Gate 2 §12.1 冻结）
inline constexpr std::size_t k_pwm_enable_payload_len = 9U;      // DL16_PROTOCOL.md §9
inline constexpr std::size_t k_pwm_disable_payload_len = 1U;     // DL16_PROTOCOL.md §9
inline constexpr std::uint8_t k_mode_buffer_bit = static_cast<std::uint8_t>(1U << 7U); // DL16_PROTOCOL.md §7.1 bit7
inline constexpr std::uint8_t k_mode_rle_bit = static_cast<std::uint8_t>(1U << 6U);    // DL16_PROTOCOL.md §7.1 bit6
inline constexpr std::uint8_t k_threshold_neg_bit = static_cast<std::uint8_t>(1U << 7U); // DL16_PROTOCOL.md §7.1 bit7
inline constexpr std::int64_t k_decimal_micro_scale = 1'000'000; // 纯数学/单位换算常量（10^6 微单位定标），非协议常量
inline constexpr std::int64_t k_threshold_step_uv = 100'000;     // DL16_PROTOCOL.md §7.1 (0.1 V 步进)
inline constexpr std::int64_t k_threshold_min_uv = -5'000'000;   // DL16_PROTOCOL.md §7.1 (-5.0 V)
inline constexpr std::int64_t k_threshold_max_uv = 5'000'000;    // DL16_PROTOCOL.md §7.1 (+5.0 V)
// SPEC §5.2 第 4 项 capture 默认阈值（DL16_PROTOCOL.md §12.5 Gate 3 真机冻结）：
// 不带 --threshold 时 0x11 字节 1 = 0x10（+1.6 V），3.3 V CMOS PWM 信号
// 频率/占空比测量误差 0，对 3.3 V 目标板兼容。
inline constexpr std::int64_t k_default_threshold_uv = 1'600'000; // DL16_PROTOCOL.md §12.5
inline constexpr std::uint64_t k_u40_max = (1ULL << 40U) - 1ULL; // DL16_PROTOCOL.md §7.1
inline constexpr std::uint8_t k_nibble_enable_bit = 0x08U;       // DL16_PROTOCOL.md §7.3 bit3
inline constexpr std::uint8_t k_trigger_immediate_yes = 1U;      // DL16_PROTOCOL.md §7.3 byte8=1（--trigger none，立即采集）
inline constexpr std::uint8_t k_trigger_immediate_no = 0U;       // DL16_PROTOCOL.md §7.3 byte8=0（等待触发，AND 语义，§12.1）
// SPEC §4.4/§7.2 Stream 触发前深度（DL16_PROTOCOL.md §7.1 / §11 V12 / §12.3 Gate 3
// 真机冻结）：Stream 模式 0x11 帧字节 8–12 恒为 0（pre=0），流采集完整且逐采样无损。
inline constexpr std::uint64_t k_stream_pre_trigger_depth = 0ULL; // DL16_PROTOCOL.md §12.3 V12

// [CLI] 策略：最多 1 个边沿条件 + 任意个电平条件（其余组合在下发前拦截，退出码 2）。
// 依据 DL16_PROTOCOL.md §12.1（2026-12-02 冻结）：多条件为 AND（E26/E27），而边沿∧边沿
// 要求两个边沿在同一采样同时出现，实际信号上几乎不可能满足（E28 永不触发），故保留拦截。
inline constexpr std::size_t k_trigger_max_edge_conditions = 1U;

inline constexpr std::size_t k_sample_rate_count = 14U;          // DL16_PROTOCOL.md §7.4
inline constexpr std::uint8_t k_buffer_v1_max_rate_index = 11U;  // DL16_PROTOCOL.md §7.4 (普通版 0..11)
inline constexpr std::uint8_t k_stream_max_rate_index = 9U;      // DL16_PROTOCOL.md §7.4 (Stream 0..9)
inline constexpr std::uint64_t k_stream_max_bandwidth_hz = 320'000'000ULL; // DL16_PROTOCOL.md §7.4
inline constexpr std::uint64_t k_buffer_max_depth_no_rle = 1'000'000'000ULL; // DL16_PROTOCOL.md §7.5
inline constexpr std::uint64_t k_buffer_max_depth_rle = 10'000'000'000ULL;   // DL16_PROTOCOL.md §7.5
inline constexpr std::uint64_t k_buffer_max_samples_no_rle = 62'500'000ULL;  // DL16_PROTOCOL.md §12（缓存按 16 通道均分：1e9 / 16）

inline constexpr std::uint8_t k_pwm_channel_count = 2U;          // DL16_PROTOCOL.md §9
// SPEC §4.7 PWM 时钟（DL16_PROTOCOL.md §9 / §11 V9 / §12 Gate 2 实测冻结）：
// period = round(200e6 / f)；实测 100 kHz/30% 在 20 MHz 采样下高 3000 / 低 7000 ns
// 误差 0，1 MHz=200、500 kHz=400 counts 整分频亦吻合（§12.3）。
inline constexpr std::uint64_t k_pwm_clock_hz = 200'000'000ULL;  // DL16_PROTOCOL.md §12 V9
inline constexpr std::uint8_t k_pwm0_enable_sel = 0x11U;         // DL16_PROTOCOL.md §9
inline constexpr std::uint8_t k_pwm1_enable_sel = 0x21U;         // DL16_PROTOCOL.md §9
inline constexpr std::uint8_t k_pwm0_disable_sel = 0x10U;        // DL16_PROTOCOL.md §9
inline constexpr std::uint8_t k_pwm1_disable_sel = 0x20U;        // DL16_PROTOCOL.md §9
inline constexpr std::uint64_t k_pwm_freq_min_hz = 1ULL;         // DL16_PROTOCOL.md §9
inline constexpr std::uint64_t k_pwm_freq_max_hz = 20'000'000ULL; // DL16_PROTOCOL.md §9
inline constexpr std::int64_t k_pwm_duty_min_micro_pct = 1'000'000;  // DL16_PROTOCOL.md §9 / SPEC §4.7 (1.0%)
inline constexpr std::int64_t k_pwm_duty_max_micro_pct = 99'000'000; // DL16_PROTOCOL.md §9 / SPEC §4.7 (99.0%)

// --- 上行数据与超时常量（DL16_PROTOCOL.md §3.1, §6, §7.2, §7.6; SPEC REQ-PROTO-04）---
inline constexpr std::size_t k_order1_header_len = 2U;           // DL16_PROTOCOL.md §3.3
inline constexpr std::size_t k_order2_min_payload_len = 9U;      // DL16_PROTOCOL.md §5.2
inline constexpr std::size_t k_order3_stream_min_len = 7U;       // DL16_PROTOCOL.md §7.2 (2 + 5)
inline constexpr std::size_t k_order3_buffer_min_len = 87U;      // DL16_PROTOCOL.md §7.2 (2 + 5 + 16*5)
inline constexpr std::size_t k_order3_rle_min_len = 88U;         // DL16_PROTOCOL.md §7.2 (87 + 1)
inline constexpr std::uint8_t k_order3_flag_capacity_overflow = 0x01U;  // DL16_PROTOCOL.md §7.2 bit0
inline constexpr std::uint8_t k_order3_flag_bandwidth_overflow = 0x02U; // DL16_PROTOCOL.md §7.2 bit1
inline constexpr std::size_t k_order4_min_payload_len = 3U;      // DL16_PROTOCOL.md §3.3
inline constexpr std::size_t k_order5_min_payload_len = 7U;      // DL16_PROTOCOL.md §3.3 (2 + 5)
inline constexpr std::size_t k_order6_min_payload_len = 2U;      // DL16_PROTOCOL.md §3.3
inline constexpr std::uint64_t k_rle_max_bytes_before_order3 = 128ULL * 1024ULL * 1024ULL; // DL16_PROTOCOL.md §6 ([CLI]), SPEC REQ-PROTO-04
inline constexpr std::uint32_t k_config_settle_ms = 30U;         // DL16_PROTOCOL.md §7.6
inline constexpr double k_readout_rows_per_s = 20'000'000.0;     // DL16_PROTOCOL.md §12（实测读出约 20.5e6 行/s，与通道数无关）
inline constexpr double k_readout_min_timeout_s = 2.0;           // DL16_PROTOCOL.md §7.6 ([CLI] READOUT 超时), SPEC §7.1

} // namespace atk::proto
