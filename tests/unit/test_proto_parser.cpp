// ============================================================================
// proto/frame_parser 单测（SPEC REQ-PROTO-05、DL16_PROTOCOL.md §3.2、契约 E8）
//
// 覆盖：残片跨块、空块、伪帧头（payload 内含 0x0A 及垃圾前缀中的伪头）、
// len 越界、len==0、无效 order、残片缓冲边界（正好 16384 vs 超限报错）、早停回调。
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"
#include "proto/constants.hpp"
#include "proto/frame_parser.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace {

[[nodiscard]] std::vector<std::uint8_t> make_upstream_frame(std::uint8_t order,
                                                            std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> frame;
    frame.reserve(payload.size() + 6U);
    frame.push_back(atk::proto::k_frame_header);
    frame.push_back(order);
    frame.push_back(static_cast<std::uint8_t>(payload.size() & 0xFFU));
    frame.push_back(static_cast<std::uint8_t>((payload.size() >> 8U) & 0xFFU));
    frame.insert(frame.end(), payload.begin(), payload.end());
    frame.push_back(atk::proto::k_upstream_trailer_zero);
    frame.push_back(atk::proto::k_frame_trailer);
    return frame;
}

struct CapturedFrame {
    std::uint8_t order{0U};
    std::vector<std::uint8_t> payload;
};

void test_split_across_chunks_and_empty_chunks() {
    std::vector<std::uint8_t> work(atk::proto::FrameParser::k_required_buffer_size);
    atk::proto::FrameParser parser{work};

    const std::array<std::uint8_t, 6U> pay1 = {0x00U, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U};
    const std::array<std::uint8_t, 4U> pay2 = {0x00U, 0x00U, 0x12U, 0x03U};
    std::vector<std::uint8_t> stream = make_upstream_frame(1U, pay1);
    const std::vector<std::uint8_t> frame2 = make_upstream_frame(4U, pay2);
    stream.insert(stream.end(), frame2.begin(), frame2.end());

    // 切分成 3 块并在中间插入空块（切点正好落在帧头与帧尾之间）
    std::vector<CapturedFrame> got;
    const auto collect = [&got](atk::proto::UpstreamFrame frame) {
        got.push_back(CapturedFrame{
            .order = frame.order,
            .payload = std::vector<std::uint8_t>(frame.payload.begin(), frame.payload.end()),
        });
    };

    const std::span<const std::uint8_t> full{stream};
    atk::test::check(parser.feed(full.subspan(0U, 3U), collect).has_value(), "chunk 1 ok");
    atk::test::check(got.empty() && parser.residual_size() == 3U, "partial header kept as residual");
    atk::test::check(parser.feed({}, collect).has_value(), "empty chunk ok");
    atk::test::check(parser.residual_size() == 3U, "empty chunk preserves residual");
    atk::test::check(parser.feed(full.subspan(3U, 12U), collect).has_value(), "chunk 2 ok");
    atk::test::check(got.size() == 1U && got.at(0).order == 1U, "first frame parsed");
    atk::test::check(parser.feed(full.subspan(15U), collect).has_value(), "chunk 3 ok");
    atk::test::check(got.size() == 2U && got.at(1).order == 4U, "second frame parsed");
    atk::test::check(parser.residual_size() == 0U, "no residual left after complete frames");
    atk::test::check(got.at(0).payload.size() == pay1.size() &&
                         got.at(1).payload.size() == pay2.size(),
                     "parsed payload lengths match");
}

void test_fake_headers_and_out_of_bounds_len() {
    std::vector<std::uint8_t> work(atk::proto::FrameParser::k_required_buffer_size);
    atk::proto::FrameParser parser{work};

    // payload 内含伪帧头 0x0A 0x04 ... 0x00 0x0B，不应破坏外层帧解析
    const std::array<std::uint8_t, 8U> tricky_payload = {
        0x00U, 0x00U, 0x0AU, 0x04U, 0x01U, 0x00U, 0xFFU, 0x0BU,
    };
    const std::vector<std::uint8_t> valid_frame = make_upstream_frame(1U, tricky_payload);

    // 前缀垃圾包含：无效 order(0/7)、len==0、len 越界(0xFFFF)、错误帧尾的伪帧头
    std::vector<std::uint8_t> noisy = {
        0x0AU, 0x00U, 0x02U, 0x00U, 0xAAU, 0xBBU, 0x00U, 0x0BU, // order=0 无效
        0x0AU, 0x07U, 0x02U, 0x00U, 0xAAU, 0xBBU, 0x00U, 0x0BU, // order=7 无效
        0x0AU, 0x01U, 0x00U, 0x00U, 0x00U, 0x0BU,               // len==0 无效
        0x0AU, 0x02U, 0xFFU, 0xFFU, 0x11U, 0x22U,               // len 越界
        0x0AU, 0x03U, 0x02U, 0x00U, 0x33U, 0x44U, 0x00U, 0x0CU, // 帧尾不是 0x0B
    };
    noisy.insert(noisy.end(), valid_frame.begin(), valid_frame.end());

    std::vector<CapturedFrame> got;
    const auto res = parser.feed(noisy, [&got](atk::proto::UpstreamFrame frame) {
        got.push_back(CapturedFrame{
            .order = frame.order,
            .payload = std::vector<std::uint8_t>(frame.payload.begin(), frame.payload.end()),
        });
    });
    atk::test::check(res.has_value(), "parser must self-synchronize over fake headers");
    atk::test::check(got.size() == 1U && got.at(0).order == 1U &&
                         got.at(0).payload.size() == tricky_payload.size(),
                     "exactly one valid frame extracted with tricky payload verbatim");
    atk::test::check(parser.residual_size() == 0U, "residual cleared after synced frame");
}

void test_residual_capacity_and_zero_alloc_hot_path() {
    std::vector<std::uint8_t> work(atk::proto::FrameParser::k_required_buffer_size);
    atk::proto::FrameParser parser{work};

    const std::vector<std::uint8_t> garbage(atk::proto::k_async_transfer_size, 0x55U);
    const std::array<std::uint8_t, 1U> one_more = {0x55U};

    // 整个热路径在 SealGuard 下验证零堆分配
    {
        const atk::core::SealGuard guard;
        std::size_t frame_count = 0U;
        const auto noop = [&frame_count](atk::proto::UpstreamFrame /*frame*/) { ++frame_count; };

        // 恰好 16384 字节残片允许保留
        const auto ok_res = parser.feed(garbage, noop);
        atk::test::check(ok_res.has_value(), "exact 16384 residual must succeed");
        atk::test::check(parser.residual_size() == atk::proto::k_async_transfer_size,
                         "residual size must equal 16384");

        // 再来 1 字节无有效帧 -> 超过 16384 容量，判为 corrupt_stream
        const auto err_res = parser.feed(one_more, noop);
        atk::test::check(!err_res.has_value() &&
                             err_res.error() == atk::proto::ProtoError::corrupt_stream,
                         "exceeding 16384 residual must fail with corrupt_stream");
        atk::test::check(frame_count == 0U, "no frames emitted from garbage");
    }
}

void test_early_stop_callback() {
    std::vector<std::uint8_t> work(atk::proto::FrameParser::k_required_buffer_size);
    atk::proto::FrameParser parser{work};

    const std::array<std::uint8_t, 3U> pay = {0x00U, 0x00U, 0x01U};
    std::vector<std::uint8_t> stream = make_upstream_frame(6U, pay);
    const std::vector<std::uint8_t> second = make_upstream_frame(1U, pay);
    stream.insert(stream.end(), second.begin(), second.end());

    std::size_t seen = 0U;
    const auto res = parser.feed(stream, [&seen](atk::proto::UpstreamFrame frame) -> bool {
        ++seen;
        return frame.order != atk::proto::k_order_complete;
    });
    atk::test::check(res.has_value() && seen == 1U, "returning false stops parsing immediately");
}

} // namespace

int main() {
    test_split_across_chunks_and_empty_chunks();
    test_fake_headers_and_out_of_bounds_len();
    test_residual_capacity_and_zero_alloc_hot_path();
    test_early_stop_callback();
    static_cast<void>(std::puts("test_proto_parser: ok"));
    return 0;
}
