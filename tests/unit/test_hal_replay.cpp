// ============================================================================
// hal/replay_transport 单测：.frames 解析校验、B2–B5 契约与热路径零分配
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"
#include "hal/clock.hpp"
#include "hal/replay_transport.hpp"
#include "proto/constants.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <utility>
#include <vector>

namespace {

void test_frames_parsing() {
    // 正例：含 0x 与无 0x 端点、大小写 hex、空行、CRLF、len==0、负 status
    const std::string_view valid_text =
        "\n"
        "100 OUT 0x02 0 4 0a8100ff\r\n"
        "200 IN 81 0 3 0A8101\n"
        "\n"
        "300 IN 0x81 -71 0\n";
    const auto parsed = atk::hal::parse_frames_text(valid_text);
    atk::test::check(parsed.has_value() && parsed->size() == 3U, "3 valid records parsed");
    atk::test::check(parsed->at(0).t_us == 100ULL &&
                         parsed->at(0).direction == atk::hal::Direction::out &&
                         parsed->at(0).endpoint == 0x02U && parsed->at(0).status == 0 &&
                         parsed->at(0).payload.size() == 4U && parsed->at(0).payload.at(3) == 0xFFU,
                     "record 0 fields match");
    atk::test::check(parsed->at(1).direction == atk::hal::Direction::in &&
                         parsed->at(1).endpoint == 0x81U && parsed->at(1).payload.size() == 3U,
                     "record 1 without 0x prefix matches");
    atk::test::check(parsed->at(2).status == -71 && parsed->at(2).payload.empty(),
                     "record 2 negative status and len==0 match");

    // 反例：格式错误必须报错而不崩溃
    const std::array<std::string_view, 9U> bad_lines = {
        "abc OUT 0x02 0 1 00",
        "0 SIDE 0x02 0 1 00",
        "0 OUT 0xZZ 0 1 00",
        "0 OUT 0x02 bad 1 00",
        "0 OUT 0x02 0 2 00",
        "0 OUT 0x02 0 1 001",
        "0 OUT 0x02 0 1 gg",
        "0 IN 0x81 0 16385 00",
        "0 OUT 0x02 0",
    };
    for (const std::string_view bad : bad_lines) {
        atk::test::check(!atk::hal::parse_frames_text(bad).has_value(),
                         "malformed .frames line must fail");
    }

    atk::test::check(!atk::hal::load_frames_file("/nonexistent/atk_missing_fixture.frames").has_value(),
                     "missing file returns parse error");
}

void test_replay_b3_b4_b5_and_seal_guard() {
    const std::string_view text =
        "10 OUT 0x02 0 4 01020304\n"
        "20 IN 0x81 0 3 aabbcc\n"
        "30 IN 0x81 -71 0\n";
    auto records = atk::hal::parse_frames_text(text);
    atk::test::check(records.has_value(), "parse valid records");

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(*records), clock};
    atk::test::check(transport.open().has_value(), "open succeeds");

    std::array<std::uint8_t, 16U> rx_buf{};
    const std::array<std::uint8_t, 4U> expected_out = {0x01U, 0x02U, 0x03U, 0x04U};

    // 在 SealGuard 内验证 write / read / timeout / drain / close 全程零堆分配
    {
        const atk::core::SealGuard seal;

        // 下一条是 OUT，此时 read 必须超时并推进虚拟时钟（契约 B4）
        const auto early_read = transport.read(rx_buf, 120U);
        atk::test::check(!early_read.has_value() && early_read.error() == atk::hal::HalError::timeout,
                         "read before OUT times out");
        atk::test::check(clock.now_us() == 120'000ULL, "virtual clock advanced by read timeout");

        // 正确 write 消费 OUT 并被录制
        atk::test::check(transport.write(expected_out, 100U).has_value(), "matching OUT succeeds");
        atk::test::check(transport.out_write_count() == 1U &&
                             transport.recorded_outs().size() == 1U,
                         "OUT recorded");

        // 消费 IN 成功
        const auto in1 = transport.read(rx_buf, 100U);
        atk::test::check(in1.has_value() && *in1 == 3U && rx_buf.at(0) == 0xAAU &&
                             rx_buf.at(2) == 0xCCU,
                         "IN payload returned");

        // 非零状态 IN 报错 USB_IO（HalError::io_error）
        const auto in2 = transport.read(rx_buf, 100U);
        atk::test::check(!in2.has_value() && in2.error() == atk::hal::HalError::io_error,
                         "nonzero status IN returns io_error");

        // EOF 后 drain 超时一次后正常返回
        atk::test::check(transport.drain(50U, 10U).has_value(), "drain at EOF succeeds");
        atk::test::check(transport.close().has_value(), "close succeeds when all consumed");
    }
}

void test_out_mismatch_and_unconsumed_close() {
    // 1. OUT 字节不匹配 -> 粘滞 replay_mismatch（B3）
    {
        auto records = atk::hal::parse_frames_text("10 OUT 0x02 0 2 aabb\n");
        atk::test::check(records.has_value(), "parse");
        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(*records), clock};
        atk::test::check(transport.open().has_value(), "open");

        const std::array<std::uint8_t, 2U> wrong = {0xAAU, 0xCCU};
        const auto write_res = transport.write(wrong, 100U);
        atk::test::check(!write_res.has_value() &&
                             write_res.error() == atk::hal::HalError::replay_mismatch,
                         "mismatched OUT returns replay_mismatch");
        atk::test::check(transport.has_mismatch() &&
                             transport.last_error_detail().contains("replay mismatch"),
                         "mismatch detail mentions replay mismatch");
        const auto close_res = transport.close();
        atk::test::check(!close_res.has_value() &&
                             close_res.error() == atk::hal::HalError::replay_mismatch,
                         "mismatch is sticky on close");
    }

    // 2. 关闭时仍有未消费记录 -> replay_mismatch（B5）
    {
        auto records = atk::hal::parse_frames_text("10 IN 0x81 0 2 aabb\n");
        atk::test::check(records.has_value(), "parse");
        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(*records), clock};
        atk::test::check(transport.open().has_value(), "open");

        const auto close_res = transport.close();
        atk::test::check(!close_res.has_value() &&
                             close_res.error() == atk::hal::HalError::replay_mismatch,
                         "unconsumed records fail close");
    }
}

} // namespace

int main() {
    test_frames_parsing();
    test_replay_b3_b4_b5_and_seal_guard();
    test_out_mismatch_and_unconsumed_close();
    static_cast<void>(std::puts("test_hal_replay: ok"));
    return 0;
}
