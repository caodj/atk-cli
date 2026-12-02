// ============================================================================
// proto/frame 单测：DL16_PROTOCOL.md §2.3 全部测试向量 + MCU 帧 + REQ-PROTO-06 交织往返
// ============================================================================

#include "check.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

namespace {

[[nodiscard]] std::uint32_t next_prng(std::uint32_t& state) noexcept {
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

[[nodiscard]] std::uint8_t hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return static_cast<std::uint8_t>(ch - '0');
    }
    if (ch >= 'a' && ch <= 'f') {
        return static_cast<std::uint8_t>(10 + (ch - 'a'));
    }
    if (ch >= 'A' && ch <= 'F') {
        return static_cast<std::uint8_t>(10 + (ch - 'A'));
    }
    atk::test::check(false, "invalid hex char in test vector");
    return 0U;
}

[[nodiscard]] std::vector<std::uint8_t> from_hex(std::string_view hex) {
    atk::test::check((hex.size() % 2U) == 0U, "hex string must have even length");
    std::vector<std::uint8_t> bytes;
    bytes.reserve(hex.size() / 2U);
    for (std::size_t idx = 0U; idx < hex.size(); idx += 2U) {
        const unsigned hi = hex_nibble(hex.at(idx));
        const unsigned lo = hex_nibble(hex.at(idx + 1U));
        bytes.push_back(static_cast<std::uint8_t>((hi << 4U) | lo));
    }
    return bytes;
}

void verify_fpga_vector(std::uint8_t opcode, std::span<const std::uint8_t> payload,
                        std::uint32_t expected_crc, std::string_view expected_outer_hex) {
    const std::vector<std::uint8_t> expected_outer = from_hex(expected_outer_hex);

    std::array<std::uint8_t, 512U> outer_buf{};
    const auto outer_res = atk::proto::build_fpga_outer_frame(opcode, payload, outer_buf);
    atk::test::check(outer_res.has_value(), "build_fpga_outer_frame must succeed");
    atk::test::check(*outer_res == expected_outer.size(), "outer frame length must match vector");
    atk::test::check(std::ranges::equal(expected_outer,
                                        std::span<const std::uint8_t>{outer_buf}.first(*outer_res)),
                     "outer frame bytes must match DL16_PROTOCOL 2.3 byte-for-byte");

    // 校验内层 CRC32 与表 2.3 一致
    const auto inner =
        std::span<const std::uint8_t>{outer_buf}.subspan(9U, payload.size() + 2U);
    atk::test::check(atk::proto::crc32(inner) == expected_crc, "CRC32 must match DL16_PROTOCOL 2.3");

    // 校验线上帧补零至 2048 字节且反交织后可还原出外层帧 + 零填充
    std::array<std::uint8_t, atk::proto::k_fpga_block_size> wire_buf{};
    const auto wire_res = atk::proto::build_fpga_wire_frame(opcode, payload, wire_buf);
    atk::test::check(wire_res.has_value() && *wire_res == atk::proto::k_fpga_block_size,
                     "wire frame must be 2048 bytes");

    std::array<std::uint8_t, atk::proto::k_fpga_block_size> roundtrip{};
    const auto pc_res = atk::proto::convert_to_pc(wire_buf, roundtrip);
    atk::test::check(pc_res.has_value(), "convert_to_pc on wire frame must succeed");
    atk::test::check(std::ranges::equal(expected_outer,
                                        std::span<const std::uint8_t>{roundtrip}.first(*outer_res)),
                     "de-interleaved wire frame prefix must equal outer frame");
    for (std::size_t pad_idx = expected_outer.size(); pad_idx < roundtrip.size(); ++pad_idx) {
        atk::test::check(roundtrip.at(pad_idx) == 0U, "wire frame tail padding must be zero");
    }
}

void test_protocol_2_3_vectors() {
    // 空输入 CRC32 返回 0xFFFFFFFF（DL16_PROTOCOL.md §2.3）
    atk::test::check(atk::proto::crc32({}) == 0xFFFFFFFFU, "empty CRC32 must be 0xFFFFFFFF");

    // 1. 0x10 读设备信息
    verify_fpga_vector(atk::proto::k_fpga_op_device_info, {}, 0xC23ADD38U,
                       "00000000000000000a10010b38dd3ac2");

    // 2. 0x15 停止
    verify_fpga_vector(atk::proto::k_fpga_op_stop, {}, 0xBF4D297DU,
                       "00000000000000000a15010b7d294dbf");

    // 3. 0x18 退出
    verify_fpga_vector(atk::proto::k_fpga_op_exit, {}, 0x0AE35730U,
                       "00000000000000000a18010b3057e30a");

    // 4. 0x17 PWM0 开 100 kHz / 30%
    const auto pwm_on_payload = from_hex("11d007000058020000");
    verify_fpga_vector(atk::proto::k_fpga_op_pwm, pwm_on_payload, 0x1A2C53FDU,
                       "00000000000000000a170a11d0070000580200000bfd532c1a");

    // 5. 0x17 PWM0 关
    const auto pwm_off_payload = from_hex("10");
    verify_fpga_vector(atk::proto::k_fpga_op_pwm, pwm_off_payload, 0xC91738ECU,
                       "00000000000000000a1702100bec3817c9");

    // 6. 0x11 HIL-02 参数
    const auto hil02_cfg = from_hex("80110640420f0000a086010000");
    verify_fpga_vector(atk::proto::k_fpga_op_config, hil02_cfg, 0x18B682D4U,
                       "00000000000000000a110e80110640420f0000a0860100000bd482b618");

    // 7. 0x12 HIL-02 触发
    const auto hil02_trig = from_hex("900000000000000000");
    verify_fpga_vector(atk::proto::k_fpga_op_trigger, hil02_trig, 0xD4D25002U,
                       "00000000000000000a120a9000000000000000000b0250d2d4");
}

void test_mcu_frame_and_bounds() {
    std::array<std::uint8_t, atk::proto::k_mcu_frame_size> mcu_buf{};
    mcu_buf.fill(0xAAU);

    // 0x81 读 MCU 版本（无参数）
    const auto ver_res = atk::proto::build_mcu_frame(atk::proto::k_mcu_op_version, {}, mcu_buf);
    atk::test::check(ver_res.has_value() && *ver_res == 512U, "MCU frame must be 512 bytes");
    atk::test::check(mcu_buf.at(0) == 0x0AU && mcu_buf.at(1) == 0x81U, "MCU 0x81 header mismatch");
    for (std::size_t idx = 2U; idx < mcu_buf.size(); ++idx) {
        atk::test::check(mcu_buf.at(idx) == 0U, "MCU frame tail must be zero-padded");
    }

    // 0x87 1 唤醒 FPGA
    const std::array<std::uint8_t, 1U> wake_arg = {atk::proto::k_mcu_reset_active};
    const auto wake_res =
        atk::proto::build_mcu_frame(atk::proto::k_mcu_op_reset_state, wake_arg, mcu_buf);
    atk::test::check(wake_res.has_value() && *wake_res == 512U, "MCU 0x87 frame must be 512 bytes");
    atk::test::check(mcu_buf.at(0) == 0x0AU && mcu_buf.at(1) == 0x87U && mcu_buf.at(2) == 1U,
                     "MCU 0x87 1 bytes mismatch");
    for (std::size_t idx = 3U; idx < mcu_buf.size(); ++idx) {
        atk::test::check(mcu_buf.at(idx) == 0U, "MCU 0x87 tail must be zero-padded");
    }

    // 越界错误检查
    const std::array<std::uint8_t, 255U> oversize_payload{};
    std::array<std::uint8_t, 512U> out_buf{};
    const auto too_large =
        atk::proto::build_fpga_outer_frame(atk::proto::k_fpga_op_config, oversize_payload, out_buf);
    atk::test::check(!too_large.has_value() &&
                         too_large.error() == atk::proto::ProtoError::payload_too_large,
                     "payload > 254 must fail with payload_too_large");

    std::array<std::uint8_t, 10U> tiny_buf{};
    const auto too_small =
        atk::proto::build_fpga_outer_frame(atk::proto::k_fpga_op_device_info, {}, tiny_buf);
    atk::test::check(!too_small.has_value() &&
                         too_small.error() == atk::proto::ProtoError::buffer_too_small,
                     "tiny output buffer must fail with buffer_too_small");
}

void test_interleave_roundtrip_property() {
    // 确定性伪随机属性测试（REQ-PROTO-06）
    std::uint32_t prng_state = 0x20261202U;
    const std::array<std::size_t, 4U> block_counts = {1U, 2U, 4U, 8U};

    for (const std::size_t blocks : block_counts) {
        const std::size_t total_bytes = blocks * atk::proto::k_fpga_block_size;
        std::vector<std::uint8_t> original(total_bytes);
        std::vector<std::uint8_t> device_wire(total_bytes);
        std::vector<std::uint8_t> recovered(total_bytes);

        for (int trial = 0; trial < 16; ++trial) {
            for (std::uint8_t& byte : original) {
                byte = static_cast<std::uint8_t>(next_prng(prng_state) & 0xFFU);
            }
            atk::test::check(atk::proto::convert_to_device(original, device_wire).has_value(),
                             "convert_to_device must succeed");
            atk::test::check(atk::proto::convert_to_pc(device_wire, recovered).has_value(),
                             "convert_to_pc must succeed");
            atk::test::check(recovered == original,
                             "convert_to_pc(convert_to_device(x)) must equal x");

            // 反向亦互为逆运算
            atk::test::check(atk::proto::convert_to_pc(original, device_wire).has_value(),
                             "reverse convert_to_pc must succeed");
            atk::test::check(atk::proto::convert_to_device(device_wire, recovered).has_value(),
                             "reverse convert_to_device must succeed");
            atk::test::check(recovered == original,
                             "convert_to_device(convert_to_pc(x)) must equal x");
        }
    }

    // 非 2048 整数倍必须报错
    const std::array<std::uint8_t, 2047U> bad_src{};
    std::array<std::uint8_t, 2047U> bad_dst{};
    const auto bad_align = atk::proto::convert_to_device(bad_src, bad_dst);
    atk::test::check(!bad_align.has_value() &&
                         bad_align.error() == atk::proto::ProtoError::invalid_alignment,
                     "non-2048-aligned interleave must fail");
}

} // namespace

int main() {
    test_protocol_2_3_vectors();
    test_mcu_frame_and_bounds();
    test_interleave_roundtrip_property();
    static_cast<void>(std::puts("test_proto_frame: ok"));
    return 0;
}
