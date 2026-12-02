#pragma once

// ============================================================================
// VCD 与 sigrok .sr 离线导出（SPEC §5.2 第 7 项、REQ-ARCH-03）
//
// - 输入为已按 REQ-STOR-04 校验的 CaptureInput（--no-verify 由调用方决定）；
// - 通道命名一律用原始通道号 D<n>，非连续子集（如 0,3,9）保留原编号；
// - .sr 为自研最小 ZIP STORE（method=0，标准 IEEE CRC-32，初值 0xFFFFFFFF）：
//   probe 映射保留原始位位置（probe k 对应采样字 bit k-1，未选中通道位恒 0），
//   total probes = 最大选中通道号 + 1，unitsize = 最大选中通道号 >= 8 ? 2 : 1，
//   数据按 logic-1-1、logic-1-2 … 分片，每片 <= 4 MiB 且为 unitsize 整数倍；
// - VCD 使用 $timescale <period_ns> ns（表 4.6 全部档位的 period_ns 均为精确整数纳秒；
//   非 1/10/100 的倍率超出 IEEE 1364，但这是 sigrok 的 VCD 输入恢复精确采样率所需的
//   写法），时间戳以采样序号为单位、相对窗口起点（窗口采样 0 位于 #0，#0 处写全部
//   通道初值，收尾时间戳 #<导出采样数> 落在最后一个采样之后，sigrok 由此恢复采样数）；
// - 预检输出体积（.sr 为精确值，VCD 为真实下界：头 + #0 初值行 + 收尾时间戳行），
//   写出的实际字节数随写随校验，超限即中止；
// - 经 <out>.tmp + fsync + rename 原子落盘，任何失败清理 .tmp，不残留半成品。
// ============================================================================

#include "storage/capture_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::storage {

enum class ExportFormat : std::uint8_t {
    vcd,
    sr,
};

[[nodiscard]] constexpr std::string_view export_format_name(ExportFormat format) noexcept {
    return (format == ExportFormat::vcd) ? "vcd" : "sr";
}

enum class ExportError : std::uint8_t {
    invalid_argument,
    exceeds_max_bytes,
    open_failed,
    write_failed,
    sync_failed,
    rename_failed,
    read_failed,
    interrupted,
};

[[nodiscard]] constexpr std::string_view describe_export_error(ExportError err) noexcept {
    switch (err) {
    case ExportError::invalid_argument:
        return "invalid export arguments";
    case ExportError::exceeds_max_bytes:
        return "export output exceeds --max-bytes";
    case ExportError::open_failed:
        return "failed to open export output file";
    case ExportError::write_failed:
        return "failed to write export output file";
    case ExportError::sync_failed:
        return "failed to fsync export output file";
    case ExportError::rename_failed:
        return "failed to rename export temp file to output path";
    case ExportError::read_failed:
        return "failed while streaming samples from input .bin";
    case ExportError::interrupted:
        return "export aborted by signal";
    }
    return "unexpected export error";
}

struct ExportOptions {
    ExportFormat format{ExportFormat::vcd};
    std::string_view out_path;
    // 选中的原始通道号（升序、无重复、1..16 个；调用方保证均属于 enabled_channels）。
    std::span<const std::uint8_t> channels;
    std::uint64_t from_sample{0ULL};  // 窗口起点（绝对采样号，闭区间）
    std::uint64_t sample_count{0ULL}; // 窗口采样数（>= 1）
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t period_ns{0ULL};
    std::string_view tool_version; // 写入 .sr [global] 与 VCD $version 的版本标识
    std::uint64_t max_bytes{0ULL};
};

struct ExportResult {
    std::uint64_t bytes_written{0ULL};
    std::uint64_t samples_exported{0ULL};
};

// 流式导出窗口采样为 VCD 或 .sr（经 <out>.tmp 原子落盘）。
[[nodiscard]] std::expected<ExportResult, ExportError>
write_export_file(CaptureInput& input, const ExportOptions& options) noexcept;

} // namespace atk::storage
