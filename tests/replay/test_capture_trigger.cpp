// ============================================================================
// capture 硬件触发（Buffer 模式 0x12 冻结编码）离线 replay 测试（SPEC §4.5、§8 Gate 2）
//
// 用内存中随机生成的 replay 记录驱动完整的 capture::run 硬件触发路径，覆盖：
// 1. 首次采集即命中（随机信号/深度/pct/通道/条件/skip_bits，≥20 次迭代）；
// 2. 等待 N（1..50）个 progress == pre 心跳后才命中；
// 3. 触发点靠近设备环形缓存首部/尾部的 4 类边界（skip_bits = 0、仅 0..7 位偏移、
//    trig_off = depth − pre 的尾部的确界、bytes×8 == depth + skip_bits 的无尾部填充）；
// 4. 多条件 AND（1 边沿 + ≥1 电平）编码与 t=0 同时满足；两个边沿条件在打开
//    Transport 前拦截退出 2；
// 5. 持续 progress == pre 心跳直至 --timeout-ms → 退出 4 且无任何输出残留；
// 6. --rle off 超过 62.5M 或预算超限 → 打开 Transport 前退出 2。
//
// 所有命中判定使用固定种子的 std::mt19937_64 随机化并多次迭代，失败消息中带
// 场景名/种子/迭代号以便复现；0x12 期望载荷按 DL16_PROTOCOL.md §7.3 冻结规则在
// 测试内独立计算（不经由 src/ 的 encode_trigger_payload）。
// ============================================================================

#include "capture/capture.hpp"
#include "check.hpp"
#include "cli/exit_code.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/replay_transport.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"
#include "storage/capture_reader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <memory>
#include <random>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// --- 失败上下文：失败消息必须带场景/种子/迭代号以便复现 ---------------------

struct IterContext {
    std::string_view scenario;
    std::uint64_t seed{0ULL};
    std::size_t iteration{0U};
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
IterContext iter_context;

void check_ctx(bool condition, const std::string& message,
               std::source_location location = std::source_location::current()) {
    const std::string full = std::string(iter_context.scenario) +
                             " seed=" + std::to_string(iter_context.seed) +
                             " iter=" + std::to_string(iter_context.iteration) + ": " + message;
    atk::test::check(condition, full.c_str(), location);
}

// --- .bin 读取（与 test_capture_replay 相同的独立读取方式） ------------------

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] std::vector<std::uint16_t> read_bin_samples(const std::filesystem::path& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path.c_str(), "rb")};
    atk::test::check(file != nullptr, "bin file must open");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_END) == 0, "fseek end");
    const long size_long = std::ftell(file.get());
    atk::test::check(size_long >= 0L && (size_long % 2L) == 0L, "bin size must be even");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_SET) == 0, "fseek set");

    const auto byte_count = static_cast<std::size_t>(size_long);
    std::vector<std::uint8_t> raw(byte_count);
    if (!raw.empty()) {
        atk::test::check(std::fread(raw.data(), 1U, raw.size(), file.get()) == raw.size(),
                         "fread bin");
    }
    std::vector<std::uint16_t> samples(byte_count / 2U);
    for (std::size_t idx = 0U; idx < samples.size(); ++idx) {
        samples.at(idx) = static_cast<std::uint16_t>(
            raw.at(idx * 2U) | (static_cast<unsigned>(raw.at((idx * 2U) + 1U)) << 8U));
    }
    return samples;
}

// --- 线上帧构造 / replay 记录（与 test_capture_replay 相同的方式） ------------

[[nodiscard]] std::vector<std::uint8_t> make_mcu_wire(std::uint8_t opcode,
                                                      std::span<const std::uint8_t> args) {
    std::vector<std::uint8_t> buf(atk::proto::k_mcu_frame_size, 0U);
    atk::test::check(atk::proto::build_mcu_frame(opcode, args, buf).has_value(), "build_mcu_frame");
    return buf;
}

[[nodiscard]] std::vector<std::uint8_t> make_fpga_wire(std::uint8_t opcode,
                                                       std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> buf(atk::proto::k_fpga_block_size, 0U);
    atk::test::check(atk::proto::build_fpga_wire_frame(opcode, payload, buf).has_value(),
                     "build_fpga_wire_frame");
    return buf;
}

void append_upstream(std::vector<std::uint8_t>& stream, std::uint8_t order,
                     std::span<const std::uint8_t> payload) {
    stream.push_back(atk::proto::k_frame_header);
    stream.push_back(order);
    stream.push_back(static_cast<std::uint8_t>(payload.size() & 0xFFU));
    stream.push_back(static_cast<std::uint8_t>((payload.size() >> 8U) & 0xFFU));
    stream.insert(stream.end(), payload.begin(), payload.end());
    stream.push_back(atk::proto::k_upstream_trailer_zero);
    stream.push_back(atk::proto::k_frame_trailer);
}

[[nodiscard]] std::vector<std::uint8_t> encode_in_wire(const std::vector<std::uint8_t>& stream) {
    std::vector<std::uint8_t> padded = stream;
    const std::size_t rem = padded.size() % atk::proto::k_fpga_block_size;
    if (rem != 0U || padded.empty()) {
        padded.resize(padded.size() + (atk::proto::k_fpga_block_size - rem), 0U);
    }
    std::vector<std::uint8_t> wire(padded.size(), 0U);
    atk::test::check(atk::proto::convert_to_device(padded, wire).has_value(), "convert_to_device");
    return wire;
}

void push_out(std::vector<atk::hal::ReplayRecord>& recs, std::vector<std::uint8_t> payload,
              std::int32_t status = 0) {
    recs.push_back(atk::hal::ReplayRecord{
        .t_us = 0ULL,
        .direction = atk::hal::Direction::out,
        .endpoint = atk::proto::k_endpoint_out,
        .status = status,
        .payload = std::move(payload),
    });
}

void push_in(std::vector<atk::hal::ReplayRecord>& recs, std::vector<std::uint8_t> payload,
             std::int32_t status = 0) {
    recs.push_back(atk::hal::ReplayRecord{
        .t_us = 0ULL,
        .direction = atk::hal::Direction::in,
        .endpoint = atk::proto::k_endpoint_in,
        .status = status,
        .payload = std::move(payload),
    });
}

void append_standard_handshake(std::vector<atk::hal::ReplayRecord>& recs) {
    push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_version, {}));
    push_in(recs, {0x0AU, 0x81U, 0x01U, 0x61U, 2U, 3U, 1U, 0U, 0U});
    const std::array<std::uint8_t, 1U> dormant = {atk::proto::k_mcu_reset_dormant};
    push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_reset_state, dormant));
    const std::array<std::uint8_t, 1U> wake = {atk::proto::k_mcu_reset_active};
    push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_reset_state, wake));
    push_out(recs, make_fpga_wire(atk::proto::k_fpga_op_device_info, {}));
    const std::vector<std::uint8_t> ord2 = {
        0U, 0U, 1U, 2U, 0U, 1U, 20U, 10U, 66U, 'A', 'T', 'K', '-', 'D', 'L', '1', '6', 0U,
    };
    std::vector<std::uint8_t> stream;
    append_upstream(stream, atk::proto::k_order_device_info, ord2);
    push_in(recs, encode_in_wire(stream));
}

void append_config_out(std::vector<atk::hal::ReplayRecord>& recs,
                       const atk::capture::CaptureRequest& req) {
    const auto validated = atk::capture::validate_capture_request(req);
    atk::test::check(validated.has_value(), "request must validate");
    push_out(recs, make_fpga_wire(atk::proto::k_fpga_op_config, validated->config_payload));
    push_out(recs, make_fpga_wire(atk::proto::k_fpga_op_trigger, validated->trigger_payload));
}

void append_stop_cleanup(std::vector<atk::hal::ReplayRecord>& recs) {
    push_out(recs, make_fpga_wire(atk::proto::k_fpga_op_stop, {}));
    std::vector<std::uint8_t> stream;
    const std::array<std::uint8_t, 4U> ack = {0U, 0U, atk::proto::k_fpga_op_stop, 0U};
    append_upstream(stream, atk::proto::k_order_ack, ack);
    push_in(recs, encode_in_wire(stream));
}

// --- 清理与残留断言 ---------------------------------------------------------

// 统计 FPGA 休眠命令（休眠状态字 0）的次数：只允许握手中出现一次（DL16_PROTOCOL.md §5.3、§12）。
[[nodiscard]] std::size_t count_fpga_sleep(std::span<const atk::hal::RecordedOut> outs) {
    std::size_t count = 0U;
    for (const atk::hal::RecordedOut& out : outs) {
        const auto bytes = out.span();
        if (bytes.size() == atk::proto::k_mcu_frame_size &&
            bytes.subspan(1U, 1U).front() == atk::proto::k_mcu_op_reset_state &&
            bytes.subspan(2U, 1U).front() == atk::proto::k_mcu_reset_dormant) {
            ++count;
        }
    }
    return count;
}

void assert_stop_wire_cleanup(const atk::hal::ReplayTransport& transport) {
    const auto outs = transport.recorded_outs();
    check_ctx(atk::hal::recorded_contains_fpga_opcode(outs, atk::proto::k_fpga_op_stop),
              "stop command must be recorded on every exit path");
    check_ctx(count_fpga_sleep(outs) == 1U,
              "FPGA sleep command must be sent exactly once (handshake only)");
    check_ctx(!atk::hal::recorded_contains_fpga_opcode(outs, atk::proto::k_fpga_op_exit),
              "exit command must never be sent");
}

void assert_success_dir(const std::filesystem::path& dir) {
    std::size_t bin_count = 0U;
    std::size_t meta_count = 0U;
    std::size_t total = 0U;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = entry.path().filename().string();
        ++total;
        check_ctx(!name.ends_with(".tmp"), "no leftover .tmp files allowed");
        if (name.ends_with(".bin")) {
            ++bin_count;
        }
        if (name.ends_with(".meta.json")) {
            ++meta_count;
        }
    }
    check_ctx(total == 2U && bin_count == 1U && meta_count == 1U,
              "output dir must contain exactly one .bin plus one .meta.json");
}

void assert_failure_dir_empty(const std::filesystem::path& dir) {
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        check_ctx(false,
                  "no output residue allowed on failure path: " +
                      entry.path().filename().string());
    }
}

// --- 环形缓存布局：由触发点反推 order=3 的 trig_off 与 bytes[ch] -------------
//
// DL16_PROTOCOL.md §7.2：skip_bits[ch] = bytes[ch]*8 − pre − trig_off
// （bytes[ch] ≠ 0 且 bytes[ch]*8 > depth 时），落盘后触发点位于序号 pre。
// 记设备环形位流中触发点位于比特 trig_pos，则 trig_off = bytes*8 − trig_pos、
// skip_bits = trig_pos − pre；输出样本 i = 环形位流比特 (skip_bits + i)。

struct RingLayout {
    std::uint64_t depth{0ULL};
    std::uint64_t pre{0ULL};
    std::uint64_t trig_pos{0ULL};
    std::uint64_t skip_bits{0ULL};
    std::uint64_t trig_off{0ULL};
    std::size_t bytes_per_channel{0U};
};

[[nodiscard]] RingLayout make_ring_layout(std::uint64_t depth, std::uint8_t pre_pct,
                                          std::uint64_t skip_bits, std::size_t extra_bytes) {
    RingLayout layout{};
    layout.depth = depth;
    layout.pre = (depth / 100ULL) * static_cast<std::uint64_t>(pre_pct);
    layout.skip_bits = skip_bits;
    layout.trig_pos = layout.pre + skip_bits;
    layout.bytes_per_channel =
        static_cast<std::size_t>((depth + skip_bits + 7ULL) / 8ULL) + extra_bytes;
    layout.trig_off = (layout.bytes_per_channel * 8ULL) - layout.trig_pos;
    check_ctx(layout.pre >= 1ULL && layout.pre < layout.depth,
              "layout precondition: 1 <= pre < depth");
    check_ctx(layout.trig_off >= 1ULL, "layout precondition: trig_off >= 1");
    check_ctx((layout.skip_bits + layout.depth) <= (layout.bytes_per_channel * 8ULL),
              "layout precondition: ring holds skip_bits + depth bits");
    return layout;
}

// --- 场景描述与随机绘制 ------------------------------------------------------

struct HitRequestSpec {
    std::uint64_t samples{0ULL};
    std::uint8_t pre_pct{10U};
    std::uint16_t channel_mask{0U};
    std::array<atk::proto::TriggerTerm, 3U> terms{};
    std::size_t term_count{0U};
    std::uint32_t timeout_ms{1000U};
};

struct HitScenario {
    RingLayout layout{};
    HitRequestSpec spec{};
    std::array<std::vector<std::uint8_t>, atk::proto::k_channel_count> streams{};
    std::vector<std::uint8_t> enabled_channels;
};

struct HitDraw {
    std::uint64_t samples{0ULL};
    std::uint8_t pre_pct{10U};
    std::uint16_t channel_mask{0U};
    std::uint8_t trig_channel{0U};
    atk::proto::TriggerCondition condition{atk::proto::TriggerCondition::rising};
    std::uint64_t skip_bits{0ULL};
    std::size_t extra_bytes{0U};
};

[[nodiscard]] std::uint64_t uniform_in(std::mt19937_64& rng, std::uint64_t low_inclusive,
                                       std::uint64_t high_inclusive) {
    return std::uniform_int_distribution<std::uint64_t>(low_inclusive, high_inclusive)(rng);
}

[[nodiscard]] std::vector<std::uint8_t> enabled_channels_of(std::uint16_t channel_mask) {
    std::vector<std::uint8_t> channels;
    for (std::size_t ch_idx = 0U; ch_idx < atk::proto::k_channel_count; ++ch_idx) {
        const auto ch_bit = static_cast<std::uint16_t>(1U << ch_idx);
        if ((channel_mask & ch_bit) != 0U) {
            channels.push_back(static_cast<std::uint8_t>(ch_idx));
        }
    }
    return channels;
}

[[nodiscard]] std::vector<std::uint8_t> make_random_stream(std::uint64_t stream_seed,
                                                           std::size_t byte_count) {
    std::mt19937_64 rng{stream_seed};
    std::vector<std::uint8_t> stream(byte_count, 0U);
    std::size_t filled = 0U;
    while (filled < byte_count) {
        const auto word = rng();
        for (std::size_t lane = 0U; lane < 8U && filled < byte_count; ++lane) {
            stream.at(filled) = static_cast<std::uint8_t>((word >> (lane * 8U)) & 0xFFU);
            ++filled;
        }
    }
    return stream;
}

[[nodiscard]] unsigned stream_bit(const std::vector<std::uint8_t>& stream,
                                  std::uint64_t bit_index) {
    return (static_cast<unsigned>(stream.at(static_cast<std::size_t>(bit_index >> 3U))) >>
            static_cast<unsigned>(bit_index & 7ULL)) &
           1U;
}

void set_stream_bit(std::vector<std::uint8_t>& stream, std::uint64_t bit_index, unsigned value) {
    auto& byte = stream.at(static_cast<std::size_t>(bit_index >> 3U));
    const auto mask = static_cast<std::uint8_t>(1U << static_cast<unsigned>(bit_index & 7ULL));
    if (value != 0U) {
        byte = static_cast<std::uint8_t>(byte | mask);
    } else {
        byte = static_cast<std::uint8_t>(byte & static_cast<std::uint8_t>(~mask));
    }
}

// 独立参考样本：bit ch = 环形位流比特 (skip_bits + sample_index)。
[[nodiscard]] std::uint16_t reference_sample(const HitScenario& scenario,
                                             std::uint64_t sample_index) {
    const std::uint64_t raw_bit = scenario.layout.skip_bits + sample_index;
    std::uint16_t value = 0U;
    for (const std::uint8_t ch_id : scenario.enabled_channels) {
        const unsigned bit = stream_bit(scenario.streams.at(ch_id), raw_bit);
        value = static_cast<std::uint16_t>(value | (bit << ch_id));
    }
    return value;
}

// --- 采集期 IN 记录构造 ------------------------------------------------------

void write_u40_le(std::vector<std::uint8_t>& dst, std::size_t offset, std::uint64_t value) {
    for (std::size_t byte_idx = 0U; byte_idx < 5U; ++byte_idx) {
        dst.at(offset + byte_idx) =
            static_cast<std::uint8_t>((value >> (byte_idx * 8U)) & 0xFFU);
    }
}

void append_progress_frame(std::vector<std::uint8_t>& stream, std::uint64_t progress) {
    std::vector<std::uint8_t> payload(7U, 0U);
    write_u40_le(payload, 2U, progress);
    append_upstream(stream, atk::proto::k_order_progress, payload);
}

void append_order3_frame(std::vector<std::uint8_t>& stream, const RingLayout& layout,
                         std::uint16_t channel_mask) {
    std::vector<std::uint8_t> payload(atk::proto::k_order3_buffer_min_len, 0U);
    write_u40_le(payload, 2U, layout.trig_off);
    for (std::size_t ch_idx = 0U; ch_idx < atk::proto::k_channel_count; ++ch_idx) {
        const auto ch_bit = static_cast<std::uint16_t>(1U << ch_idx);
        const std::uint64_t channel_bytes =
            ((channel_mask & ch_bit) != 0U) ? layout.bytes_per_channel : 0ULL;
        write_u40_le(payload, 7U + (ch_idx * 5U), channel_bytes);
    }
    append_upstream(stream, atk::proto::k_order_trigger_offset, payload);
}

void append_channel_data_records(std::vector<atk::hal::ReplayRecord>& recs,
                                 const HitScenario& scenario) {
    constexpr std::size_t k_record_flush_bytes = 12'288U;
    constexpr std::size_t k_frame_data_chunk = 128U;
    std::vector<std::uint8_t> data_stream;
    for (const std::uint8_t ch_id : scenario.enabled_channels) {
        const auto& data = scenario.streams.at(ch_id);
        std::size_t offset = 0U;
        while (offset < data.size()) {
            const std::size_t chunk = std::min(k_frame_data_chunk, data.size() - offset);
            std::vector<std::uint8_t> payload{ch_id, 0U};
            const auto chunk_view = std::span<const std::uint8_t>{data}.subspan(offset, chunk);
            payload.insert(payload.end(), chunk_view.begin(), chunk_view.end());
            append_upstream(data_stream, atk::proto::k_order_channel_data, payload);
            offset += chunk;
        }
        if (data_stream.size() >= k_record_flush_bytes) {
            push_in(recs, encode_in_wire(data_stream));
            data_stream.clear();
        }
    }
    if (!data_stream.empty()) {
        push_in(recs, encode_in_wire(data_stream));
    }
}

// 完整命中序列：order=4 ack → progress == pre ×(1+N) → progress > pre → order=3
// → order=1 数据（按容量拆分为多个 IN 记录） → order=6。
void append_hit_in_records(std::vector<atk::hal::ReplayRecord>& recs, const HitScenario& scenario,
                           std::size_t wait_frame_count) {
    std::vector<std::uint8_t> ack_stream;
    const std::array<std::uint8_t, 4U> ack = {0U, 0U, atk::proto::k_fpga_op_trigger,
                                              atk::proto::k_trigger_ack_accepted,
    };
    append_upstream(ack_stream, atk::proto::k_order_ack, ack);
    push_in(recs, encode_in_wire(ack_stream));

    std::vector<std::uint8_t> arm_stream;
    const std::size_t pre_frames = wait_frame_count + 1U;
    for (std::size_t frame_idx = 0U; frame_idx < pre_frames; ++frame_idx) {
        append_progress_frame(arm_stream, scenario.layout.pre);
    }
    append_progress_frame(arm_stream, scenario.layout.pre + 1ULL);
    append_order3_frame(arm_stream, scenario.layout, scenario.spec.channel_mask);
    push_in(recs, encode_in_wire(arm_stream));

    append_channel_data_records(recs, scenario);

    std::vector<std::uint8_t> done_stream;
    const std::array<std::uint8_t, 3U> done = {0U, 0U, 0U};
    append_upstream(done_stream, atk::proto::k_order_complete, done);
    push_in(recs, encode_in_wire(done_stream));
}

// --- 场景组装 ---------------------------------------------------------------

void draw_common_params(std::mt19937_64& rng, HitDraw& draw) {
    draw.pre_pct = static_cast<std::uint8_t>(uniform_in(rng, 1ULL, 90ULL));
    draw.channel_mask = static_cast<std::uint16_t>(uniform_in(rng, 1ULL, 0xFFFFULL));
    while (draw.channel_mask == 0U) {
        draw.channel_mask = static_cast<std::uint16_t>(uniform_in(rng, 1ULL, 0xFFFFULL));
    }
    const auto channels = enabled_channels_of(draw.channel_mask);
    const auto pick = static_cast<std::size_t>(uniform_in(rng, 0ULL, channels.size() - 1ULL));
    draw.trig_channel = channels.at(pick);
    draw.condition = static_cast<atk::proto::TriggerCondition>(uniform_in(rng, 0ULL, 4ULL));
}

[[nodiscard]] HitDraw draw_first_hit_params(std::mt19937_64& rng) {
    HitDraw draw{};
    draw.samples = uniform_in(rng, 200ULL, 2500ULL);
    draw.skip_bits = uniform_in(rng, 0ULL, 31ULL); // 整字节部分 + 0..7 位偏移混合
    draw.extra_bytes = static_cast<std::size_t>(uniform_in(rng, 0ULL, 3ULL));
    draw_common_params(rng, draw);
    return draw;
}

[[nodiscard]] HitDraw draw_ring_edge_params(std::mt19937_64& rng, std::size_t iteration) {
    HitDraw draw{};
    const std::size_t sub_case = iteration % 4U;
    if (sub_case == 0U) {
        // skip_bits == 0：触发点前只剩恰好 pre 个采样
        draw.samples = uniform_in(rng, 200ULL, 2500ULL);
        draw.skip_bits = 0ULL;
        draw.extra_bytes = static_cast<std::size_t>(uniform_in(rng, 0ULL, 3ULL));
    } else if (sub_case == 1U) {
        // 仅 0..7 位偏移，无整字节跳过
        draw.samples = uniform_in(rng, 200ULL, 2500ULL);
        draw.skip_bits = uniform_in(rng, 1ULL, 7ULL);
        draw.extra_bytes = 0U;
    } else if (sub_case == 2U) {
        // bytes×8 − depth 附近的极值：trig_off = depth − pre（触发点后只剩恰好 depth−pre 个采样）
        draw.samples = uniform_in(rng, 200ULL, 2500ULL);
        const std::uint64_t whole_bytes = ((draw.samples + 7ULL) / 8ULL) + 1ULL;
        draw.skip_bits = (whole_bytes * 8ULL) - draw.samples;
        draw.extra_bytes = 0U;
    } else {
        // bytes×8 == depth + skip_bits：数据尾部无任何填充
        draw.samples = uniform_in(rng, 30ULL, 300ULL) * 8ULL;
        draw.skip_bits = uniform_in(rng, 1ULL, 2ULL) * 8ULL;
        draw.extra_bytes = 0U;
    }
    draw_common_params(rng, draw);
    return draw;
}

void fill_scenario_streams(HitScenario& scenario, std::uint64_t stream_seed) {
    for (const std::uint8_t ch_id : scenario.enabled_channels) {
        const std::uint64_t channel_seed = (stream_seed << 8U) | static_cast<std::uint64_t>(ch_id);
        scenario.streams.at(ch_id) =
            make_random_stream(channel_seed, scenario.layout.bytes_per_channel);
    }
}

// 在触发点处构造满足条件的电平/边沿（按冻结语义随机选方向）。
void patch_scenario_trigger_bits(HitScenario& scenario, std::uint64_t stream_seed) {
    const auto terms =
        std::span<const atk::proto::TriggerTerm>{scenario.spec.terms}.first(scenario.spec.term_count);
    const bool either_as_rising = (stream_seed & 1ULL) != 0ULL;
    for (const auto& term : terms) {
        auto& stream = scenario.streams.at(term.channel);
        const std::uint64_t pos = scenario.layout.trig_pos;
        unsigned prev_bit = stream_bit(stream, pos - 1ULL);
        unsigned cur_bit = stream_bit(stream, pos);
        switch (term.condition) {
        case atk::proto::TriggerCondition::rising:
            prev_bit = 0U;
            cur_bit = 1U;
            break;
        case atk::proto::TriggerCondition::falling:
            prev_bit = 1U;
            cur_bit = 0U;
            break;
        case atk::proto::TriggerCondition::either:
            prev_bit = either_as_rising ? 0U : 1U;
            cur_bit = either_as_rising ? 1U : 0U;
            break;
        case atk::proto::TriggerCondition::high:
            cur_bit = 1U;
            break;
        case atk::proto::TriggerCondition::low:
            cur_bit = 0U;
            break;
        case atk::proto::TriggerCondition::dont_care:
            break;
        }
        set_stream_bit(stream, pos - 1ULL, prev_bit);
        set_stream_bit(stream, pos, cur_bit);
    }
}

void setup_single_term_scenario(HitScenario& scenario, const HitDraw& draw,
                                std::uint64_t stream_seed) {
    scenario.spec.samples = draw.samples;
    scenario.spec.pre_pct = draw.pre_pct;
    scenario.spec.channel_mask = draw.channel_mask;
    scenario.spec.terms.at(0U) = {.channel = draw.trig_channel, .condition = draw.condition};
    scenario.spec.term_count = 1U;
    scenario.layout = make_ring_layout(draw.samples, draw.pre_pct, draw.skip_bits, draw.extra_bytes);
    scenario.enabled_channels = enabled_channels_of(draw.channel_mask);
    fill_scenario_streams(scenario, stream_seed);
    patch_scenario_trigger_bits(scenario, stream_seed);
}

void setup_multi_term_scenario(HitScenario& scenario, std::mt19937_64& rng,
                               std::uint64_t stream_seed) {
    const auto enabled_count = uniform_in(rng, 2ULL, 4ULL);
    auto mask = static_cast<std::uint16_t>(uniform_in(rng, 1ULL, 0xFFFFULL));
    while (std::cmp_not_equal(std::popcount(mask), enabled_count)) {
        mask = static_cast<std::uint16_t>(uniform_in(rng, 1ULL, 0xFFFFULL));
    }
    scenario.spec.channel_mask = mask;
    scenario.spec.samples = uniform_in(rng, 200ULL, 2500ULL);
    scenario.spec.pre_pct = static_cast<std::uint8_t>(uniform_in(rng, 1ULL, 90ULL));
    scenario.layout = make_ring_layout(
        scenario.spec.samples, scenario.spec.pre_pct, uniform_in(rng, 0ULL, 15ULL),
        static_cast<std::size_t>(uniform_in(rng, 0ULL, 2ULL)));
    scenario.enabled_channels = enabled_channels_of(mask);
    fill_scenario_streams(scenario, stream_seed);

    // 1 个边沿条件 + ≥1 个电平条件，全部位于启用通道且通道互不相同。
    std::size_t cursor = 0U;
    const auto edge_channel = scenario.enabled_channels.at(cursor++);
    scenario.spec.terms.at(0U) = {
        .channel = edge_channel,
        .condition = static_cast<atk::proto::TriggerCondition>(uniform_in(rng, 1ULL, 3ULL)),
    };
    scenario.spec.term_count = 1U;
    const auto level_count = std::min<std::uint64_t>(uniform_in(rng, 1ULL, 2ULL),
                                                     scenario.enabled_channels.size() - 1ULL);
    for (std::uint64_t level_idx = 0ULL; level_idx < level_count; ++level_idx) {
        const auto level_channel = scenario.enabled_channels.at(cursor++);
        const auto level_condition = (uniform_in(rng, 0ULL, 1ULL) == 0ULL)
                                         ? atk::proto::TriggerCondition::low
                                         : atk::proto::TriggerCondition::high;
        scenario.spec.terms.at(scenario.spec.term_count) = {
            .channel = level_channel,
            .condition = level_condition,
        };
        ++scenario.spec.term_count;
    }
    patch_scenario_trigger_bits(scenario, stream_seed);
}

[[nodiscard]] atk::capture::CaptureRequest make_hit_request(const std::filesystem::path& bin,
                                                            const HitRequestSpec& spec) {
    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = spec.samples;
    req.enabled_channel_mask = spec.channel_mask;
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = false;
    for (std::size_t term_idx = 0U; term_idx < spec.term_count; ++term_idx) {
        req.trigger_terms.at(term_idx) = spec.terms.at(term_idx);
    }
    req.trigger_term_count = spec.term_count;
    req.pre_trigger_pct = spec.pre_pct;
    req.rle_mode = atk::capture::RleMode::off;
    req.timeout_ms = spec.timeout_ms;
    req.output_bin_path = bin.native();
    return req;
}

// --- 0x12 载荷的独立期望计算（DL16_PROTOCOL.md §7.3 冻结规则） ----------------

[[nodiscard]] unsigned frozen_condition_nibble(atk::proto::TriggerCondition condition) {
    switch (condition) {
    case atk::proto::TriggerCondition::low:
        return 0x8U;
    case atk::proto::TriggerCondition::rising:
        return 0x9U;
    case atk::proto::TriggerCondition::falling:
        return 0xAU;
    case atk::proto::TriggerCondition::either:
        return 0xBU;
    case atk::proto::TriggerCondition::high:
        return 0xCU;
    case atk::proto::TriggerCondition::dont_care:
        return 0xFU;
    }
    return 0xFU;
}

[[nodiscard]] unsigned expected_channel_nibble(std::size_t channel_id, std::uint16_t channel_mask,
                                               std::span<const atk::proto::TriggerTerm> terms) {
    const auto ch_bit = static_cast<std::uint16_t>(1U << channel_id);
    if ((channel_mask & ch_bit) == 0U) {
        return 0x0U; // 未启用：不采集、不回传
    }
    for (const auto& term : terms) {
        if (static_cast<std::size_t>(term.channel) == channel_id) {
            return frozen_condition_nibble(term.condition);
        }
    }
    return 0xFU; // 启用但无条件：恒真直通（多通道 AND 填充）
}

[[nodiscard]] std::array<std::uint8_t, atk::proto::k_trigger_payload_len>
compute_expected_trigger_payload(std::uint16_t channel_mask,
                                 std::span<const atk::proto::TriggerTerm> terms) {
    std::array<std::uint8_t, atk::proto::k_trigger_payload_len> payload{};
    for (std::size_t pair_idx = 0U; pair_idx < 8U; ++pair_idx) {
        const std::size_t even_ch = pair_idx * 2U;
        const unsigned high_nibble = expected_channel_nibble(even_ch, channel_mask, terms);
        const unsigned low_nibble = expected_channel_nibble(even_ch + 1U, channel_mask, terms);
        payload.at(pair_idx) = static_cast<std::uint8_t>((high_nibble << 4U) | low_nibble);
    }
    payload.at(8U) = 0U; // 字节 8 = 0：等待触发
    payload.at(9U) = 0U; // 字节 9 恒为 0
    return payload;
}

void assert_wire_trigger_payload(const atk::hal::ReplayTransport& transport,
                                 const atk::capture::CaptureRequest& req) {
    const auto expected = compute_expected_trigger_payload(
        req.enabled_channel_mask,
        std::span<const atk::proto::TriggerTerm>{req.trigger_terms}.first(req.trigger_term_count));
    std::size_t frame_count = 0U;
    std::array<std::uint8_t, atk::proto::k_fpga_max_payload_len> payload_buf{};
    for (const atk::hal::RecordedOut& out_record : transport.recorded_outs()) {
        const auto len = atk::hal::extract_fpga_out_payload(out_record,
                                                            atk::proto::k_fpga_op_trigger,
                                                            payload_buf);
        if (!len.has_value()) {
            continue;
        }
        ++frame_count;
        check_ctx(*len == atk::proto::k_trigger_payload_len,
                  "0x12 payload must be exactly 10 bytes on the wire");
        for (std::size_t byte_idx = 0U; byte_idx < atk::proto::k_trigger_payload_len; ++byte_idx) {
            if (payload_buf.at(byte_idx) != expected.at(byte_idx)) {
                check_ctx(false, "0x12 payload byte " + std::to_string(byte_idx) + " mismatch");
            }
        }
    }
    check_ctx(frame_count == 1U, "exactly one 0x12 OUT frame must be recorded");
}

// --- 命中结果断言 -----------------------------------------------------------

void assert_hit_result(const atk::capture::CaptureResult& result, const RingLayout& layout) {
    check_ctx(result.triggered, "result.triggered must be true for hardware trigger");
    check_ctx(result.trigger_sample_index == layout.pre,
              "trigger_sample_index must equal floor(samples/100)*pct");
    check_ctx(result.captured_samples == layout.depth, "captured_samples must equal samples");
    check_ctx(!result.overflow, "buffer capture must not report overflow");
    check_ctx(!result.rle_enabled, "rle must stay off");
}

void assert_output_samples(const std::vector<std::uint16_t>& samples,
                           const HitScenario& scenario) {
    const RingLayout& layout = scenario.layout;
    check_ctx(samples.size() == static_cast<std::size_t>(layout.depth),
              ".bin must contain exactly depth samples");
    for (std::uint64_t sample_idx = 0ULL; sample_idx < layout.depth; ++sample_idx) {
        const std::uint16_t expected = reference_sample(scenario, sample_idx);
        const auto position = static_cast<std::size_t>(sample_idx);
        if (samples.at(position) != expected) {
            check_ctx(false, "sample mismatch at index " + std::to_string(sample_idx) +
                                 ": got " + std::to_string(samples.at(position)) + ", want " +
                                 std::to_string(expected));
        }
    }
}

void assert_trigger_conditions_met(const std::vector<std::uint16_t>& samples,
                                   const HitScenario& scenario) {
    const auto terms =
        std::span<const atk::proto::TriggerTerm>{scenario.spec.terms}.first(scenario.spec.term_count);
    const auto trig_index = static_cast<std::size_t>(scenario.layout.pre);
    for (const auto& term : terms) {
        const unsigned prev_bit =
            (static_cast<unsigned>(samples.at(trig_index - 1U)) >> term.channel) & 1U;
        const unsigned cur_bit =
            (static_cast<unsigned>(samples.at(trig_index)) >> term.channel) & 1U;
        bool met = false;
        switch (term.condition) {
        case atk::proto::TriggerCondition::rising:
            met = (prev_bit == 0U) && (cur_bit == 1U);
            break;
        case atk::proto::TriggerCondition::falling:
            met = (prev_bit == 1U) && (cur_bit == 0U);
            break;
        case atk::proto::TriggerCondition::either:
            met = prev_bit != cur_bit;
            break;
        case atk::proto::TriggerCondition::high:
            met = cur_bit == 1U;
            break;
        case atk::proto::TriggerCondition::low:
            met = cur_bit == 0U;
            break;
        case atk::proto::TriggerCondition::dont_care:
            met = true;
            break;
        }
        check_ctx(met, "condition of channel " + std::to_string(term.channel) +
                           " must hold at t=0 (sample index " + std::to_string(trig_index) + ")");
    }
}

void assert_meta_hardware(const std::filesystem::path& bin, const RingLayout& layout,
                          std::uint16_t channel_mask) {
    const auto input_res = atk::storage::open_capture_input(bin.native(), true);
    check_ctx(input_res.has_value(), ".bin + .meta.json must open with valid sha256");
    if (!input_res.has_value()) {
        return;
    }
    const auto& meta = input_res->metadata();
    check_ctx(meta.hardware_trigger, ".meta.json trigger_source must be hardware");
    check_ctx(meta.triggered, "meta triggered must be true");
    check_ctx(meta.trigger_sample_index == layout.pre, "meta trigger_sample_index must equal pre");
    check_ctx(meta.captured_samples == layout.depth, "meta captured_samples must equal depth");
    check_ctx(meta.enabled_channel_mask == channel_mask, "meta channel mask must match");
    check_ctx(meta.mode == atk::proto::CaptureMode::buffer, "meta mode must be buffer");
}

// 驱动一次完整命中场景：握手 → 0x11/0x12 → IN 命中序列 → 清理，并完成全部断言。
// 返回采集结束时的虚拟时钟读数（微秒），供调用方断言未超 --timeout-ms。
[[nodiscard]] std::uint64_t run_hit_scenario(const std::filesystem::path& sub_dir,
                                             const HitScenario& scenario,
                                             std::size_t wait_frame_count) {
    std::filesystem::remove_all(sub_dir);
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "cap.bin";
    const auto req = make_hit_request(out_bin, scenario.spec);

    std::vector<atk::hal::ReplayRecord> recs;
    append_standard_handshake(recs);
    append_config_out(recs, req);
    append_hit_in_records(recs, scenario, wait_frame_count);
    append_stop_cleanup(recs);

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(recs), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    check_ctx(res.has_value(), "hardware-trigger capture must succeed");
    if (!res.has_value()) {
        return clock.now_us();
    }
    assert_hit_result(*res, scenario.layout);
    assert_stop_wire_cleanup(transport);
    assert_wire_trigger_payload(transport, req);
    assert_success_dir(sub_dir);
    const auto samples = read_bin_samples(out_bin);
    assert_output_samples(samples, scenario);
    assert_trigger_conditions_met(samples, scenario);
    assert_meta_hardware(out_bin, scenario.layout, scenario.spec.channel_mask);
    return clock.now_us();
}

// --- 场景 1：首次采集即命中 --------------------------------------------------

void test_first_hit_random(const std::filesystem::path& work_dir) {
    constexpr std::uint64_t k_seed = 20'261'202'001ULL;
    constexpr std::size_t k_iterations = 24U;
    // 固定种子（可复现性是硬性要求）：
    // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
    std::mt19937_64 rng{k_seed};
    const std::filesystem::path sub_dir = work_dir / "first_hit";
    for (std::size_t iteration = 0U; iteration < k_iterations; ++iteration) {
        iter_context = IterContext{.scenario = "first_hit", .seed = k_seed, .iteration = iteration};
        HitScenario scenario{};
        const auto draw = draw_first_hit_params(rng);
        setup_single_term_scenario(scenario, draw, iteration + 1ULL);
        const auto elapsed_us = run_hit_scenario(sub_dir, scenario, 0U);
        check_ctx(elapsed_us < static_cast<std::uint64_t>(scenario.spec.timeout_ms) * 1000ULL,
                  "capture must finish within --timeout-ms");
    }
}

// --- 场景 2：等待 N 个 progress == pre 心跳后才命中 ---------------------------

void test_hit_after_wait(const std::filesystem::path& work_dir) {
    constexpr std::uint64_t k_seed = 20'261'202'002ULL;
    constexpr std::size_t k_iterations = 20U;
    // 固定种子（可复现性是硬性要求）：
    // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
    std::mt19937_64 rng{k_seed};
    const std::filesystem::path sub_dir = work_dir / "hit_after_wait";
    for (std::size_t iteration = 0U; iteration < k_iterations; ++iteration) {
        iter_context =
            IterContext{.scenario = "hit_after_wait", .seed = k_seed, .iteration = iteration};
        HitScenario scenario{};
        const auto draw = draw_first_hit_params(rng);
        scenario.spec.timeout_ms = 1500U;
        setup_single_term_scenario(scenario, draw, iteration + 1ULL);
        const auto wait_frames = static_cast<std::size_t>(uniform_in(rng, 1ULL, 50ULL));
        const auto elapsed_us = run_hit_scenario(sub_dir, scenario, wait_frames);
        check_ctx(elapsed_us < static_cast<std::uint64_t>(scenario.spec.timeout_ms) * 1000ULL,
                  "capture with " + std::to_string(wait_frames) +
                      " waiting heartbeats must still finish within --timeout-ms");
    }
}

// --- 场景 3：触发点靠近设备环形缓存首部/尾部 ---------------------------------

// 返回含子场景名的字面量（静态存储期，避免悬垂 string_view）。
[[nodiscard]] constexpr std::string_view ring_edge_scenario_name(std::size_t iteration) {
    switch (iteration % 4U) {
    case 0U:
        return "ring_edges/head_skip_zero";
    case 1U:
        return "ring_edges/bit_offset_only";
    case 2U:
        return "ring_edges/tail_exact";
    default:
        return "ring_edges/no_tail_padding";
    }
}

void test_ring_edge_cases(const std::filesystem::path& work_dir) {
    constexpr std::uint64_t k_seed = 20'261'202'003ULL;
    constexpr std::size_t k_iterations = 24U;
    // 固定种子（可复现性是硬性要求）：
    // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
    std::mt19937_64 rng{k_seed};
    const std::filesystem::path sub_dir = work_dir / "ring_edges";
    for (std::size_t iteration = 0U; iteration < k_iterations; ++iteration) {
        iter_context = IterContext{.scenario = ring_edge_scenario_name(iteration),
                                   .seed = k_seed,
                                   .iteration = iteration,
        };
        HitScenario scenario{};
        const auto draw = draw_ring_edge_params(rng, iteration);
        setup_single_term_scenario(scenario, draw, iteration + 1ULL);
        const auto elapsed_us = run_hit_scenario(sub_dir, scenario, 0U);
        check_ctx(elapsed_us < static_cast<std::uint64_t>(scenario.spec.timeout_ms) * 1000ULL,
                  "ring edge capture must finish within --timeout-ms");
    }
}

// --- 场景 4：多条件 AND + 双边沿拦截 -----------------------------------------

void test_two_edge_conditions_rejected() {
    iter_context = IterContext{.scenario = "two_edges_rejected", .seed = 0ULL, .iteration = 0U};
    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = 400ULL;
    req.enabled_channel_mask = 0x0003U;
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = false;
    req.trigger_terms.at(0U) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
    req.trigger_terms.at(1U) = {.channel = 1U, .condition = atk::proto::TriggerCondition::falling};
    req.trigger_term_count = 2U;
    req.pre_trigger_pct = 10U;
    req.rle_mode = atk::capture::RleMode::off;
    req.timeout_ms = 1000U;

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::vector<atk::hal::ReplayRecord>{}, clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    check_ctx(!res.has_value(), "two edge conditions must be rejected");
    if (res.has_value()) {
        return;
    }
    check_ctx(res.error().code == atk::cli::ErrorCode::unsupported_trigger,
              "two edge conditions must map to UNSUPPORTED_TRIGGER");
    check_ctx(res.error().exit_code() == atk::cli::ExitCode::invalid_args,
              "two edge conditions must exit 2");
    check_ctx(!transport.was_opened(), "transport must never be opened");
    check_ctx(transport.recorded_outs().empty() && transport.out_write_count() == 0U,
              "no OUT interaction allowed before rejection");
}

void test_multi_condition_and(const std::filesystem::path& work_dir) {
    test_two_edge_conditions_rejected();
    constexpr std::uint64_t k_seed = 20'261'202'004ULL;
    constexpr std::size_t k_iterations = 24U;
    // 固定种子（可复现性是硬性要求）：
    // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
    std::mt19937_64 rng{k_seed};
    const std::filesystem::path sub_dir = work_dir / "multi_and";
    for (std::size_t iteration = 0U; iteration < k_iterations; ++iteration) {
        iter_context = IterContext{.scenario = "multi_and", .seed = k_seed, .iteration = iteration};
        HitScenario scenario{};
        setup_multi_term_scenario(scenario, rng, iteration + 1ULL);
        const auto elapsed_us = run_hit_scenario(sub_dir, scenario, 0U);
        check_ctx(elapsed_us < static_cast<std::uint64_t>(scenario.spec.timeout_ms) * 1000ULL,
                  "AND capture must finish within --timeout-ms");
    }
}

// --- 场景 5：持续心跳直至超时，退出 4 且无残留 -------------------------------

void test_timeout_exit_four(const std::filesystem::path& work_dir) {
    iter_context = IterContext{.scenario = "trigger_timeout", .seed = 0ULL, .iteration = 0U};
    const std::filesystem::path sub_dir = work_dir / "trigger_timeout";
    std::filesystem::remove_all(sub_dir);
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "out.bin";

    HitRequestSpec spec{};
    spec.samples = 400ULL;
    spec.pre_pct = 10U;
    spec.channel_mask = 0x0001U;
    spec.terms.at(0U) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
    spec.term_count = 1U;
    spec.timeout_ms = 700U;
    const auto req = make_hit_request(out_bin, spec);

    std::vector<atk::hal::ReplayRecord> recs;
    append_standard_handshake(recs);
    append_config_out(recs, req);
    std::vector<std::uint8_t> ack_stream;
    const std::array<std::uint8_t, 4U> ack = {0U, 0U, atk::proto::k_fpga_op_trigger,
                                              atk::proto::k_trigger_ack_accepted,
    };
    append_upstream(ack_stream, atk::proto::k_order_ack, ack);
    push_in(recs, encode_in_wire(ack_stream));
    // 等待期间 progress 恒等于 pre（DL16_PROTOCOL.md §12 V4），永不 > pre。
    const std::uint64_t progress_pre = (400ULL / 100ULL) * 10ULL;
    for (std::size_t beat_idx = 0U; beat_idx < 5U; ++beat_idx) {
        std::vector<std::uint8_t> beat_stream;
        append_progress_frame(beat_stream, progress_pre);
        push_in(recs, encode_in_wire(beat_stream));
    }
    append_stop_cleanup(recs);

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(recs), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    check_ctx(!res.has_value(), "eternal heartbeat must time out");
    if (res.has_value()) {
        return;
    }
    check_ctx(res.error().code == atk::cli::ErrorCode::trigger_timeout,
              "armed timeout must map to TRIGGER_TIMEOUT");
    check_ctx(res.error().exit_code() == atk::cli::ExitCode::trigger_timeout,
              "armed timeout must exit 4");
    check_ctx(clock.now_us() >= static_cast<std::uint64_t>(spec.timeout_ms) * 1000ULL,
              "armed timeout must not fire before --timeout-ms");
    assert_stop_wire_cleanup(transport);
    assert_failure_dir_empty(sub_dir);
}

// --- 场景 6：预算/深度超限在打开 Transport 前退出 2 --------------------------

void assert_prevalidation_rejected(const atk::capture::CaptureRequest& req,
                                   atk::cli::ErrorCode expected_code) {
    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::vector<atk::hal::ReplayRecord>{}, clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    check_ctx(!res.has_value(), "over-budget request must fail");
    if (res.has_value()) {
        return;
    }
    check_ctx(res.error().code == expected_code,
              "unexpected error code for over-budget request");
    check_ctx(res.error().exit_code() == atk::cli::ExitCode::invalid_args,
              "over-budget request must exit 2");
    check_ctx(!transport.was_opened(), "transport must never be opened");
    check_ctx(transport.recorded_outs().empty() && transport.out_write_count() == 0U,
              "no OUT/IN interaction allowed before rejection");
}

void test_budget_prevalidation() {
    iter_context = IterContext{.scenario = "budget", .seed = 0ULL, .iteration = 0U};
    // (a) --rle off 且 samples > 62.5M（设备缓存按 16 通道均分的每通道上限）
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 62'500'001ULL;
        req.enabled_channel_mask = 0x0001U;
        req.threshold_uv = 1'600'000;
        req.immediate_trigger = false;
        req.trigger_terms.at(0U) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
        req.trigger_term_count = 1U;
        req.pre_trigger_pct = 10U;
        req.rle_mode = atk::capture::RleMode::off;
        req.timeout_ms = 1000U;
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::invalid_args);
    }
    // (b1) 落盘预算：samples×2 > --max-bytes
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 30'000'000ULL;
        req.enabled_channel_mask = 0x0001U;
        req.threshold_uv = 1'600'000;
        req.immediate_trigger = false;
        req.trigger_terms.at(0U) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
        req.trigger_term_count = 1U;
        req.pre_trigger_pct = 10U;
        req.rle_mode = atk::capture::RleMode::off;
        req.timeout_ms = 1000U;
        req.max_bytes = 50'000'000ULL; // 60 MB > 50 MB
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::exceeds_max_bytes);
    }
    // (b2) 采集内存预算超限（16 通道位缓冲 + 固定开销 > --max-bytes，落盘不超）
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 200'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.threshold_uv = 1'600'000;
        req.immediate_trigger = false;
        req.trigger_terms.at(0U) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
        req.trigger_term_count = 1U;
        req.pre_trigger_pct = 10U;
        req.rle_mode = atk::capture::RleMode::off;
        req.timeout_ms = 1000U;
        req.max_bytes = 400'000ULL; // disk == 400000，16 通道内存预算必超
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::exceeds_max_bytes);
    }
}

// --- Gate 3 C2：Stream 带宽超额隐藏选项的预校验行为 -------------------

// 纯预校验：不触碰 Transport，直接断言 validate_capture_request 的接受/拒绝。
void assert_stream_validated(const atk::capture::CaptureRequest& req,
                             std::uint8_t expected_rate_code) {
    const auto validated = atk::capture::validate_capture_request(req);
    check_ctx(validated.has_value(), "oversubscribed stream request must validate");
    if (!validated.has_value()) {
        return;
    }
    check_ctx(validated->config_payload.at(2U) == expected_rate_code, "0x11 rate code mismatch");
    // V12（DL16_PROTOCOL.md §12.3）：Stream 模式字节 8..12 恒为 0。
    for (std::size_t idx = 8U; idx < 13U; ++idx) {
        check_ctx(validated->config_payload.at(idx) == 0U, "stream pre bytes 8..12 must be 0");
    }
}

void test_stream_oversubscribe_bypass() {
    iter_context = IterContext{.scenario = "oversubscribe", .seed = 0ULL, .iteration = 0U};

    // 基准：不带隐藏选项时 100M×16（1.6 GHz > 320 MHz）在打开 Transport 前拒绝。
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 100'000'000ULL;
        req.samples = 100'000'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.timeout_ms = 15000U;
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::unsupported_rate);
    }
    // 带隐藏选项：同一请求通过预校验，rate code 10（100 MHz），pre 字节恒 0。
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 100'000'000ULL;
        req.samples = 100'000'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.stream_bandwidth_oversubscribe = true;
        req.timeout_ms = 15000U;
        assert_stream_validated(req, 10U);
    }
    // 档位上限放开到普通版硬件档位 11（250 MHz，code 12）；Plus 专有 12/13 仍拦截。
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 250'000'000ULL;
        req.samples = 100'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.stream_bandwidth_oversubscribe = true;
        req.timeout_ms = 5000U;
        assert_stream_validated(req, 12U);
    }
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 500'000'000ULL;
        req.samples = 100'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.stream_bandwidth_oversubscribe = true;
        req.timeout_ms = 5000U;
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::unsupported_rate);
    }
    // Buffer 模式带隐藏选项 → 无意义，退出 2。
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 1'000'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.stream_bandwidth_oversubscribe = true;
        req.timeout_ms = 5000U;
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::invalid_args);
    }
}

// 主机停读注入（Gate 3 C2 第二隐藏入口）的预校验行为：Buffer 模式拒绝，Stream 模式透传。
void test_stream_host_stall_prevalidation() {
    iter_context = IterContext{.scenario = "host-stall", .seed = 0ULL, .iteration = 0U};
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 1'000'000ULL;
        req.enabled_channel_mask = 0xFFFFU;
        req.stream_host_stall_ms = 10'000U;
        req.timeout_ms = 5000U;
        assert_prevalidation_rejected(req, atk::cli::ErrorCode::invalid_args);
    }
    {
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 100'000'000ULL;
        req.samples = 100'000ULL;
        req.enabled_channel_mask = 0x0007U;
        req.stream_bandwidth_oversubscribe = true;
        req.stream_host_stall_ms = 10'000U;
        req.timeout_ms = 5000U;
        const auto validated = atk::capture::validate_capture_request(req);
        check_ctx(validated.has_value(), "stall stream request must validate");
        check_ctx(validated.has_value() && validated->stream_host_stall_ms == 10'000U,
                  "stall ms must pass through to validated config");
    }
}

} // namespace

int main() {
    atk::core::clear_interrupt_request();
    const std::filesystem::path work_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_capture_trigger";
    std::filesystem::remove_all(work_dir);
    std::filesystem::create_directories(work_dir);

    test_first_hit_random(work_dir);
    test_hit_after_wait(work_dir);
    test_ring_edge_cases(work_dir);
    test_multi_condition_and(work_dir);
    test_timeout_exit_four(work_dir);
    test_budget_prevalidation();
    test_stream_oversubscribe_bypass();
    test_stream_host_stall_prevalidation();

    std::filesystem::remove_all(work_dir);
    static_cast<void>(std::puts("test_capture_trigger: ok"));
    return 0;
}
