#include "proto/frame.hpp"

#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace atk::proto {
namespace {

// 编译期生成标准反射 CRC32 码表（多项式 0xEDB88320，与 DL16_PROTOCOL.md §2.3 逐项一致）
consteval std::array<std::uint32_t, 256U> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256U> table{};
    for (std::uint32_t entry = 0U; entry < 256U; ++entry) {
        std::uint32_t value = entry;
        for (int bit = 0; bit < 8; ++bit) {
            if ((value & 1U) != 0U) {
                value = (value >> 1U) ^ k_crc32_poly;
            } else {
                value >>= 1U;
            }
        }
        table.at(entry) = value;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256U> k_crc32_table =
    make_crc32_table(); // DL16_PROTOCOL.md §2.3（与 0xEDB88320 码表逐项一致，初值 0）

[[nodiscard]] std::uint8_t& byte_at(std::span<std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

void write_u32_le(std::span<std::uint8_t> dst, std::size_t offset, std::uint32_t value) noexcept {
    byte_at(dst, offset) = static_cast<std::uint8_t>(value & 0xFFU);
    byte_at(dst, offset + 1U) = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    byte_at(dst, offset + 2U) = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    byte_at(dst, offset + 3U) = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

// 交织/反交织是采集热路径（[READOUT]/[STREAMING]）逐块操作：经 raw 指针按字节访问
// （uint8_t 存储只经 uint8_t 左值读写，无别名 UB；REQ-PROTO-06 往返属性测试覆盖字节
// 语义），避免 ASan 构建下逐字节 subspan 构造的开销（Gate 3 实测 subspan 版本仅约
// 7 MB/s，16 通道 @ 20 MHz Stream 会超过总超时；见 DL16_PROTOCOL.md §12.3）。
// 前置条件（convert_to_device/convert_to_pc 已校验）：两缓冲等长且为 2048 字节倍数，
// 块内偏移均 < 2048。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,
// cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
void interleave_one_block_to_device(std::span<const std::uint8_t> src_block,
                                    std::span<std::uint8_t> dst_block) noexcept {
    const auto* src = src_block.data();
    auto* dst = dst_block.data();
    for (std::size_t slot = 0U; slot < k_fpga_plane_u16_count; ++slot) {
        const std::size_t src_group = slot * k_fpga_plane_count * 2U;
        for (std::size_t plane = 0U; plane < k_fpga_plane_count; ++plane) {
            const std::size_t src_pos = src_group + (plane * 2U);
            const std::size_t dst_pos = (plane * k_fpga_plane_bytes) + (slot * 2U);
            dst[dst_pos] = src[src_pos];
            dst[dst_pos + 1U] = src[src_pos + 1U];
        }
    }
}

void interleave_one_block_to_pc(std::span<const std::uint8_t> src_block,
                                std::span<std::uint8_t> dst_block) noexcept {
    const auto* src = src_block.data();
    auto* dst = dst_block.data();
    for (std::size_t slot = 0U; slot < k_fpga_plane_u16_count; ++slot) {
        const std::size_t dst_group = slot * k_fpga_plane_count * 2U;
        for (std::size_t plane = 0U; plane < k_fpga_plane_count; ++plane) {
            const std::size_t src_pos = (plane * k_fpga_plane_bytes) + (slot * 2U);
            const std::size_t dst_pos = dst_group + (plane * 2U);
            dst[dst_pos] = src[src_pos];
            dst[dst_pos + 1U] = src[src_pos + 1U];
        }
    }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,
// cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

} // namespace

std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept {
    if (data.empty()) {
        return k_crc32_final_xor;
    }
    std::uint32_t crc = k_crc32_init;
    for (const std::uint8_t byte : data) {
        const auto lookup = static_cast<std::size_t>((crc ^ byte) & 0xFFU);
        crc = k_crc32_table.at(lookup) ^ (crc >> 8U);
    }
    return crc ^ k_crc32_final_xor;
}

std::expected<void, ProtoError> convert_to_device(std::span<const std::uint8_t> src,
                                                  std::span<std::uint8_t> dst) noexcept {
    if (src.size() != dst.size() || (src.size() % k_fpga_block_size) != 0U) {
        return std::unexpected(ProtoError::invalid_alignment);
    }
    for (std::size_t offset = 0U; offset < src.size(); offset += k_fpga_block_size) {
        interleave_one_block_to_device(src.subspan(offset, k_fpga_block_size),
                                       dst.subspan(offset, k_fpga_block_size));
    }
    return {};
}

std::expected<void, ProtoError> convert_to_pc(std::span<const std::uint8_t> src,
                                              std::span<std::uint8_t> dst) noexcept {
    if (src.size() != dst.size() || (src.size() % k_fpga_block_size) != 0U) {
        return std::unexpected(ProtoError::invalid_alignment);
    }
    for (std::size_t offset = 0U; offset < src.size(); offset += k_fpga_block_size) {
        interleave_one_block_to_pc(src.subspan(offset, k_fpga_block_size),
                                   dst.subspan(offset, k_fpga_block_size));
    }
    return {};
}

std::expected<std::size_t, ProtoError>
build_fpga_outer_frame(std::uint8_t opcode, std::span<const std::uint8_t> payload,
                       std::span<std::uint8_t> out) noexcept {
    if (payload.size() > k_fpga_max_payload_len) {
        return std::unexpected(ProtoError::payload_too_large);
    }
    const std::size_t outer_len = payload.size() + k_fpga_outer_overhead;
    if (out.size() < outer_len) {
        return std::unexpected(ProtoError::buffer_too_small);
    }

    std::ranges::fill(out.first(k_fpga_preamble_len), std::uint8_t{0U});
    byte_at(out, k_fpga_preamble_len) = k_frame_header;
    const std::size_t inner_offset = k_fpga_preamble_len + 1U;
    byte_at(out, inner_offset) = opcode;
    byte_at(out, inner_offset + 1U) = static_cast<std::uint8_t>(payload.size() + 1U);
    if (!payload.empty()) {
        std::ranges::copy(payload, out.subspan(inner_offset + 2U).begin());
    }

    const std::size_t inner_len = payload.size() + 2U;
    const std::uint32_t checksum = crc32(out.subspan(inner_offset, inner_len));
    const std::size_t trailer_offset = inner_offset + inner_len;
    byte_at(out, trailer_offset) = k_frame_trailer;
    write_u32_le(out, trailer_offset + 1U, checksum);
    return outer_len;
}

std::expected<std::size_t, ProtoError>
build_fpga_wire_frame(std::uint8_t opcode, std::span<const std::uint8_t> payload,
                      std::span<std::uint8_t> out) noexcept {
    if (out.size() < k_fpga_block_size) {
        return std::unexpected(ProtoError::buffer_too_small);
    }
    // payload <= 254 => outer_len <= 270 <= 2048，补零至单个 2048 字节块
    std::array<std::uint8_t, k_fpga_block_size> padded{};
    const auto outer_res = build_fpga_outer_frame(opcode, payload, padded);
    if (!outer_res.has_value()) {
        return std::unexpected(outer_res.error());
    }
    const auto conv_res = convert_to_device(padded, out.first(k_fpga_block_size));
    if (!conv_res.has_value()) {
        return std::unexpected(conv_res.error());
    }
    return k_fpga_block_size;
}

std::expected<std::size_t, ProtoError> build_mcu_frame(std::uint8_t opcode,
                                                       std::span<const std::uint8_t> args,
                                                       std::span<std::uint8_t> out) noexcept {
    if (args.size() > k_mcu_max_args_len) {
        return std::unexpected(ProtoError::payload_too_large);
    }
    if (out.size() < k_mcu_frame_size) {
        return std::unexpected(ProtoError::buffer_too_small);
    }
    std::ranges::fill(out.first(k_mcu_frame_size), std::uint8_t{0U});
    byte_at(out, 0U) = k_frame_header;
    byte_at(out, 1U) = opcode;
    if (!args.empty()) {
        std::ranges::copy(args, out.subspan(2U).begin());
    }
    return k_mcu_frame_size;
}

} // namespace atk::proto
