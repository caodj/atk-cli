#pragma once

// ============================================================================
// [HIL-VERIFY] 暂定协议常量集中声明（SPEC REQ-PROTO-02）
//
// 所有未在 Gate 2 真机/抓包中冻结的暂定值仅允许出现在本文件中，
// 每项均标注 SPEC 条款编号与 DL16_PROTOCOL.md 第 11 节编号。
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace atk::proto::provisional {

// SPEC §4.1（DL16_PROTOCOL.md §1 / §5.2 / V11）：
// order=2 型号字符串精确字面量待 S1 抓包冻结，冻结前暂判非空且包含 "DL16"。
// Gate 2 实测（DL16 普通版，FPGA 2.22）型号字段恰为 "DL16"；Plus 版字面量仍未知。
inline constexpr std::string_view k_expected_model_substring = "DL16";

// SPEC §4.5（DL16_PROTOCOL.md §7.3 / V3）：
// 多通道触发 AND/OR 与多边沿语义待 S5 抓包冻结，冻结前最多允许 1 个边沿条件。
inline constexpr std::size_t k_max_edge_trigger_conditions = 1U;

// SPEC §4.4 / §7.2（DL16_PROTOCOL.md §7.1 / §11 V12）：
// Stream 模式 0x11 帧 bytes 8-12 暂定 pre=0，待 S8 抓包验证。
inline constexpr std::uint64_t k_stream_pre_trigger_depth = 0ULL;

// SPEC §4.7（DL16_PROTOCOL.md §9 / V9）：
// PWM 基准时钟由上游公式推出为 200 MHz；Gate 2 实测 10 MHz / 1 kHz / 100 kHz 输出频率与之吻合（DL16_PROTOCOL.md §12）。
inline constexpr std::uint64_t k_pwm_clock_hz = 200'000'000ULL;

// SPEC §5.2 第 4 项（capture 默认阈值 1.6 V = 1600000 uV，待确认对 3.3 V 目标板的兼容性）。
inline constexpr std::int64_t k_default_threshold_uv = 1'600'000;

} // namespace atk::proto::provisional
