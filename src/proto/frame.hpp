#pragma once

// ============================================================================
// 链路层帧构建、CRC32 与 2048 字节交织（DL16_PROTOCOL.md §2）
//
// 纯内存实现：零堆分配，不依赖 libusb / 文件系统 / 时钟。
// ============================================================================

#include "proto/error.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::proto {

// DL16 CRC32（DL16_PROTOCOL.md §2.3：多项式 0xEDB88320，初值 0，末异或 0xFFFFFFFF）。
// 空输入返回 0xFFFFFFFF（与上游 gCRC32 一致）。
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept;

// 2048 字节块交织（主机 → 设备，DL16_PROTOCOL.md §2.4）。
// src 与 dst 长度必须相等且为 2048 的整数倍，且不可重叠。
[[nodiscard]] std::expected<void, ProtoError>
convert_to_device(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst) noexcept;

// 2048 字节块反交织（设备 → 主机，DL16_PROTOCOL.md §2.4，为 convert_to_device 的逆运算）。
// src 与 dst 长度必须相等且为 2048 的整数倍，且不可重叠。
[[nodiscard]] std::expected<void, ProtoError>
convert_to_pc(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst) noexcept;

// 构造交织前的 FPGA 外层帧（DL16_PROTOCOL.md §2.2）：
// 00*8 | 0x0A | opcode | (payload_len + 1) | payload | 0x0B | CRC32_LE(4B)
// 成功返回写入 out 的字节数（payload.size() + 16）。
[[nodiscard]] std::expected<std::size_t, ProtoError>
build_fpga_outer_frame(std::uint8_t opcode, std::span<const std::uint8_t> payload,
                       std::span<std::uint8_t> out) noexcept;

// 构造线上发送的 FPGA 指令帧（补零至 2048 字节并经 convert_to_device 交织，DL16_PROTOCOL.md §2.2）。
// out 长度至少 2048 字节；成功返回 2048。
[[nodiscard]] std::expected<std::size_t, ProtoError>
build_fpga_wire_frame(std::uint8_t opcode, std::span<const std::uint8_t> payload,
                      std::span<std::uint8_t> out) noexcept;

// 构造 512 字节 MCU 原始帧（不加 CRC、不交织、尾部填 0，DL16_PROTOCOL.md §2.1）。
// out 长度至少 512 字节；args 长度最多 510 字节；成功返回 512。
[[nodiscard]] std::expected<std::size_t, ProtoError>
build_mcu_frame(std::uint8_t opcode, std::span<const std::uint8_t> args,
                std::span<std::uint8_t> out) noexcept;

} // namespace atk::proto
