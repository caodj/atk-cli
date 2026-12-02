// ============================================================================
// proto/channel_sink 单测（SPEC REQ-PROTO-04、DL16_PROTOCOL.md §6、契约 A3/E4）
//
// 覆盖：channel_buffer_capacity ceil((depth+7)/8)、RLE 奇数长度 MalformedRle、
// count==0 无操作、前导整字节 skip_bits/8 扣减、写满后尾部静默截断、
// 未收到 order=3 时 >128 MiB 报 MalformedRle、收到 order=3 后跳过 >128 MiB 允许、
// 未启用通道忽略、重复 order=3 拦截。
// ============================================================================

#include "check.hpp"
#include "core/alloc_guard.hpp"
#include "proto/channel_sink.hpp"
#include "proto/constants.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

void test_capacity_formula() {
    atk::test::check(atk::proto::channel_buffer_capacity(0ULL) == 0U, "depth 0 -> 0 bytes");
    atk::test::check(atk::proto::channel_buffer_capacity(1ULL) == 1U, "depth 1 -> 1 byte");
    atk::test::check(atk::proto::channel_buffer_capacity(8ULL) == 2U,
                     "depth 8 needs 2 bytes to hold up to 7-bit offset");
    atk::test::check(atk::proto::channel_buffer_capacity(9ULL) == 2U, "depth 9 -> 2 bytes");
    atk::test::check(atk::proto::channel_buffer_capacity(10ULL) == 3U, "depth 10 -> 3 bytes");
    atk::test::check(atk::proto::channel_buffer_capacity(1000000ULL) == 125001U,
                     "depth 1000000 -> 125001 bytes");
}

void test_rle_odd_and_zero_count_and_skip_and_truncate() {
    // depth = 16 -> capacity = ceil((16 + 7)/8) = 3 bytes
    constexpr std::uint64_t k_depth = 16ULL;
    const std::size_t cap = atk::proto::channel_buffer_capacity(k_depth);
    atk::test::check(cap == 3U, "depth 16 capacity must be 3 bytes");

    std::vector<std::uint8_t> ch0_buf(cap, 0U);
    atk::proto::ChannelDataSink sink;
    atk::test::check(sink.configure_channel(0U, ch0_buf).has_value(), "configure ch0 ok");

    // skip_bits = 29 => 跳过前导 3 整字节，留位偏移 5
    std::array<std::uint64_t, atk::proto::k_channel_count> skips{};
    skips.at(0) = 29ULL;
    atk::test::check(sink.apply_order3_skip_bits(skips).has_value(), "apply skip_bits ok");

    // 重复 order=3 必须报错
    const auto dup = sink.apply_order3_skip_bits(skips);
    atk::test::check(!dup.has_value() && dup.error() == atk::proto::ProtoError::duplicate_order3,
                     "duplicate order=3 must fail");

    // 在 SealGuard 下验证零堆分配热路径
    {
        const atk::core::SealGuard guard;

        // 奇数长度 RLE 载荷 -> malformed_rle
        const std::array<std::uint8_t, 5U> odd_payload = {0U, 0U, 2U, 0xAAU, 3U};
        const auto odd_res = sink.feed_order1(odd_payload, true);
        atk::test::check(!odd_res.has_value() &&
                             odd_res.error() == atk::proto::ProtoError::malformed_rle,
                         "odd RLE data must return malformed_rle");

        // 未启用通道的数据静默忽略
        const std::array<std::uint8_t, 4U> disabled_payload = {5U, 0U, 2U, 0xFFU};
        atk::test::check(sink.feed_order1(disabled_payload, true).has_value(),
                         "disabled channel ignored");

        // RLE 对：
        // (0, 0xFF) -> count==0 不产出
        // (2, 0x11) -> 扣减前导 2 字节（剩 1 字节待扣）
        // (3, 0x22) -> 扣减 1 字节，写入 2 字节 0x22
        // (5, 0x33) -> 容量仅剩 1 字节，写入 1 字节 0x33，其余 4 字节静默截断
        const std::array<std::uint8_t, 10U> rle_payload = {
            0U, 0U, 0U, 0xFFU, 2U, 0x11U, 3U, 0x22U, 5U, 0x33U,
        };
        atk::test::check(sink.feed_order1(rle_payload, true).has_value(), "valid RLE ok");

        // 缓冲已满后追加数据也必须静默丢弃而不报错
        const std::array<std::uint8_t, 4U> extra_payload = {0U, 0U, 10U, 0x44U};
        atk::test::check(sink.feed_order1(extra_payload, true).has_value(),
                         "tail bytes beyond capacity silently dropped");
    }

    atk::test::check(sink.written_bytes(0U) == 3U, "ch0 written bytes == capacity 3");
    atk::test::check(sink.bit_offset(0U) == 5U, "ch0 bit_offset == 5");
    atk::test::check(ch0_buf.at(0) == 0x22U && ch0_buf.at(1) == 0x22U && ch0_buf.at(2) == 0x33U,
                     "ch0 bytes match expected skip+truncate result");
    atk::test::check(sink.available_samples(0U) == 19ULL, "3*8 - 5 == 19 available samples");
    atk::test::check(sink.captured_samples(k_depth) == 16ULL, "captured_samples clamped to depth");
}

void test_rle_128mib_guard_without_order3() {
    std::array<std::uint8_t, 64U> small_buf{};
    atk::proto::ChannelDataSink sink;
    atk::test::check(sink.configure_channel(0U, small_buf).has_value(), "configure ch0 ok");

    // 构造 256 个 (255, 0xAA) RLE 对 = 65280 字节/帧；喂入直到超过 128 MiB
    std::array<std::uint8_t, 512U> chunk{};
    for (std::size_t idx = 0U; idx < chunk.size(); idx += 2U) {
        chunk.at(idx) = 255U;
        chunk.at(idx + 1U) = 0xAAU;
    }

    constexpr std::uint64_t k_chunk_expanded = 256ULL * 255ULL;
    const std::uint64_t safe_iters =
        atk::proto::k_rle_max_bytes_before_order3 / k_chunk_expanded;

    for (std::uint64_t iter = 0ULL; iter < safe_iters; ++iter) {
        atk::test::check(sink.feed_channel_data(0U, chunk, true).has_value(),
                         "below 128 MiB before order=3 must succeed");
    }

    // 再喂 1 帧必然越过 128 MiB 上限
    const auto overflow_res = sink.feed_channel_data(0U, chunk, true);
    atk::test::check(!overflow_res.has_value() &&
                         overflow_res.error() == atk::proto::ProtoError::malformed_rle,
                     "exceeding 128 MiB without order=3 must return malformed_rle");

    // 若已收到 order=3，则大跳过量（> 128 MiB）不触发该守卫
    sink.reset();
    atk::test::check(sink.configure_channel(0U, small_buf).has_value(), "reconfigure ch0 ok");
    std::array<std::uint64_t, atk::proto::k_channel_count> skips{};
    skips.at(0) = (atk::proto::k_rle_max_bytes_before_order3 + 1024ULL) * 8ULL;
    atk::test::check(sink.apply_order3_skip_bits(skips).has_value(), "apply large skip ok");
    for (std::uint64_t iter = 0ULL; iter <= safe_iters + 1ULL; ++iter) {
        atk::test::check(sink.feed_channel_data(0U, chunk, true).has_value(),
                         "after order=3, >128 MiB RLE expansion is permitted");
    }
}

void test_non_rle_raw_skip_and_stream_completion() {
    std::array<std::uint8_t, 4U> ch1_buf{};
    std::array<std::uint8_t, 4U> ch2_buf{};
    atk::proto::ChannelDataSink sink;
    atk::test::check(sink.configure_channel(1U, ch1_buf).has_value(), "configure ch1");
    atk::test::check(sink.configure_channel(2U, ch2_buf).has_value(), "configure ch2");

    std::array<std::uint64_t, atk::proto::k_channel_count> skips{};
    skips.at(1) = 18ULL; // 跳 2 字节，bit_offset = 2
    skips.at(2) = 0ULL;
    atk::test::check(sink.apply_order3_skip_bits(skips).has_value(), "apply skips");

    const std::array<std::uint8_t, 6U> raw1 = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U};
    const std::array<std::uint8_t, 3U> raw2 = {0xA1U, 0xA2U, 0xA3U};
    atk::test::check(sink.feed_channel_data(1U, raw1, false).has_value(), "feed raw ch1");
    atk::test::check(sink.feed_channel_data(2U, raw2, false).has_value(), "feed raw ch2");

    atk::test::check(sink.written_bytes(1U) == 4U && ch1_buf.at(0) == 0x03U &&
                         ch1_buf.at(3) == 0x06U,
                     "ch1 skipped 2 bytes and stored 4 bytes");
    atk::test::check(sink.available_samples(1U) == 30ULL, "ch1 32 - 2 = 30 samples");
    atk::test::check(sink.available_samples(2U) == 24ULL, "ch2 24 samples");
    atk::test::check(sink.all_enabled_have_samples(24ULL), "both enabled channels have 24 samples");
    atk::test::check(!sink.all_enabled_have_samples(25ULL), "ch2 has only 24 samples");
    atk::test::check(sink.captured_samples(100ULL) == 24ULL, "min across enabled channels is 24");
}

} // namespace

int main() {
    test_capacity_formula();
    test_rle_odd_and_zero_count_and_skip_and_truncate();
    test_rle_128mib_guard_without_order3();
    test_non_rle_raw_skip_and_stream_completion();
    static_cast<void>(std::puts("test_proto_sink: ok"));
    return 0;
}
