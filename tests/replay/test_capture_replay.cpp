// ============================================================================
// capture + replay 综合测试（准则 3/4/5/6/8/10）
//
// 覆盖：
// - 4 个合成 .frames fixture（Buffer 非 RLE 含非零位偏移、Buffer 无触发、
//   Buffer RLE 超容截断、Stream 正常结束），独立计算参考样本逐采样比对；
// - 准则 5 全部失败路径（含真信号 SIGINT/SIGTERM、Stream 空窗 > 2s 与总时长超限），
//   每条路径均断言 0x15 已发、0x87 0 只在握手中发一次、从未发 0x18、无 .tmp 或孤立 .bin；
// - 准则 6 [READOUT] 超时公式取值与触发行为、Stream 0x11 bytes 8..12 恒为 0；
// - 握手异常、OUT 不匹配、未消费尾部记录、预校验不触碰设备。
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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] std::uint8_t gen_channel_byte(std::size_t channel, std::size_t byte_idx) noexcept {
    return static_cast<std::uint8_t>(((channel * 37U) + (byte_idx * 13U) + 7U) & 0xFFU);
}

[[nodiscard]] unsigned gen_channel_bit(std::size_t channel, std::size_t bit_idx) noexcept {
    const unsigned byte_val = gen_channel_byte(channel, bit_idx >> 3U);
    return (byte_val >> (bit_idx & 7U)) & 1U;
}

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

// 统计 0x87 0（FPGA 休眠）的次数：只允许握手中出现一次（DL16_PROTOCOL.md §5.3、§12）。
[[nodiscard]] std::size_t count_mcu_dormant(std::span<const atk::hal::RecordedOut> outs) {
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

void assert_cleanup_and_dir_clean(const atk::hal::ReplayTransport& transport,
                                  const std::filesystem::path& dir, bool expect_no_output_files) {
    const auto outs = transport.recorded_outs();
    atk::test::check(atk::hal::recorded_contains_fpga_opcode(outs, atk::proto::k_fpga_op_stop),
                     "0x15 stop must be recorded");
    atk::test::check(count_mcu_dormant(outs) == 1U,
                     "0x87 0 must be sent exactly once (handshake wake edge), never in cleanup");
    atk::test::check(!atk::hal::recorded_contains_fpga_opcode(outs, atk::proto::k_fpga_op_exit),
                     "0x18 exit must never be sent");

    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = entry.path().filename().string();
        atk::test::check(!name.ends_with(".tmp"), "no leftover .tmp files allowed");
        if (expect_no_output_files) {
            atk::test::check(false, "no output files allowed on failure path");
        }
        if (name.ends_with(".bin")) {
            const std::filesystem::path meta{entry.path().string() + ".meta.json"};
            atk::test::check(std::filesystem::exists(meta), ".bin must have .meta.json");
        }
    }
}

void test_fixture_buffer_non_rle_offset(const std::filesystem::path& work_dir) {
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_buffer_non_rle_offset.frames";
    auto records = atk::hal::load_frames_file(fixture.c_str());
    atk::test::check(records.has_value(), "load synth_buffer_non_rle_offset.frames");

    const std::filesystem::path sub_dir = work_dir / "fix1";
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "cap.bin";

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = 400ULL;
    req.enabled_channel_mask = static_cast<std::uint16_t>((1U << 0U) | (1U << 3U) | (1U << 8U) | (1U << 15U));
    req.threshold_uv = 1'650'000;
    req.immediate_trigger = false;
    req.trigger_terms.at(0) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
    req.trigger_term_count = 1U;
    req.pre_trigger_pct = 10U;
    req.rle_mode = atk::capture::RleMode::off;
    req.output_bin_path = out_bin.native();

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(*records), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(res.has_value(), "fixture 1 capture must succeed");
    atk::test::check(res->triggered && res->trigger_sample_index == 40ULL &&
                         res->captured_samples == 400ULL && !res->overflow && !res->rle_enabled,
                     "fixture 1 metadata match");
    assert_cleanup_and_dir_clean(transport, sub_dir, false);

    // 独立逐采样比对（skip_bits = 75 = 9B + 3b，非连续通道 0,3,8,15）
    const auto samples = read_bin_samples(out_bin);
    atk::test::check(samples.size() == 400U, "fixture 1 bin has 400 samples");
    constexpr std::array<std::size_t, 4U> k_channels = {0U, 3U, 8U, 15U};
    for (std::size_t idx = 0U; idx < 400U; ++idx) {
        std::uint16_t expected = 0U;
        for (const std::size_t ch_id : k_channels) {
            if (gen_channel_bit(ch_id, 75U + idx) != 0U) {
                expected = static_cast<std::uint16_t>(expected | static_cast<std::uint16_t>(1U << ch_id));
            }
        }
        atk::test::check(samples.at(idx) == expected, "fixture 1 sample mismatch");
    }
}

void test_fixture_buffer_no_trigger(const std::filesystem::path& work_dir) {
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_buffer_no_trigger.frames";
    auto records = atk::hal::load_frames_file(fixture.c_str());
    atk::test::check(records.has_value(), "load synth_buffer_no_trigger.frames");

    const std::filesystem::path sub_dir = work_dir / "fix2";
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "cap.bin";

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 10'000'000ULL;
    req.samples = 200ULL;
    req.enabled_channel_mask = 0x0003U;
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = true;
    req.pre_trigger_pct = 10U;
    req.rle_mode = atk::capture::RleMode::off;
    req.output_bin_path = out_bin.native();

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(*records), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(res.has_value(), "fixture 2 capture must succeed");
    atk::test::check(!res->triggered && res->trigger_sample_index == 0ULL &&
                         res->captured_samples == 200ULL && !res->overflow,
                     "fixture 2 metadata match");
    assert_cleanup_and_dir_clean(transport, sub_dir, false);

    const auto samples = read_bin_samples(out_bin);
    atk::test::check(samples.size() == 200U, "fixture 2 bin has 200 samples");
    for (std::size_t idx = 0U; idx < 200U; ++idx) {
        const auto expected = static_cast<std::uint16_t>(
            gen_channel_bit(0U, idx) | static_cast<std::uint16_t>(gen_channel_bit(1U, idx) << 1U));
        atk::test::check(samples.at(idx) == expected, "fixture 2 sample mismatch");
    }
}

void test_fixture_buffer_rle_cap_overflow(const std::filesystem::path& work_dir) {
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_buffer_rle_cap_overflow.frames";
    auto records = atk::hal::load_frames_file(fixture.c_str());
    atk::test::check(records.has_value(), "load synth_buffer_rle_cap_overflow.frames");

    const std::filesystem::path sub_dir = work_dir / "fix3";
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "cap.bin";

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = 400ULL;
    req.enabled_channel_mask = static_cast<std::uint16_t>((1U << 0U) | (1U << 2U));
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = true;
    req.pre_trigger_pct = 10U;
    req.rle_mode = atk::capture::RleMode::on;
    req.output_bin_path = out_bin.native();

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(*records), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(res.has_value(), "fixture 3 RLE overflow capture must succeed");
    atk::test::check(res->overflow && res->rle_enabled && res->captured_samples == 240ULL &&
                         !res->triggered && res->trigger_sample_index == 0ULL,
                     "fixture 3 metadata match");
    assert_cleanup_and_dir_clean(transport, sub_dir, false);

    // 独立计算 RLE 展开与对齐截断后的 240 个采样
    const auto samples = read_bin_samples(out_bin);
    atk::test::check(samples.size() == 240U, "fixture 3 bin has 240 samples");
    for (std::size_t idx = 0U; idx < 240U; ++idx) {
        const std::size_t byte_pos = idx >> 3U;
        const std::size_t bit_pos = idx & 7U;
        const std::uint8_t ch0_byte = (byte_pos < 15U) ? 0xAAU : 0x55U;
        const std::uint8_t ch2_byte = (byte_pos < 10U) ? 0xF0U : 0x0FU;
        const unsigned bit0 = (static_cast<unsigned>(ch0_byte) >> bit_pos) & 1U;
        const unsigned bit2 = (static_cast<unsigned>(ch2_byte) >> bit_pos) & 1U;
        const auto expected = static_cast<std::uint16_t>(bit0 | (bit2 << 2U));
        atk::test::check(samples.at(idx) == expected, "fixture 3 RLE sample mismatch");
    }
}

void test_fixture_stream_ok(const std::filesystem::path& work_dir) {
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_stream_ok.frames";
    auto records = atk::hal::load_frames_file(fixture.c_str());
    atk::test::check(records.has_value(), "load synth_stream_ok.frames");

    const std::filesystem::path sub_dir = work_dir / "fix4";
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "cap.bin";

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::stream;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = 256ULL;
    req.enabled_channel_mask = static_cast<std::uint16_t>((1U << 0U) | (1U << 1U) | (1U << 5U));
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = true;
    req.rle_mode = atk::capture::RleMode::auto_select;
    req.output_bin_path = out_bin.native();

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(*records), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(res.has_value(), "fixture 4 stream capture must succeed");
    atk::test::check(!res->triggered && res->trigger_sample_index == 0ULL &&
                         res->captured_samples == 256ULL && !res->overflow && !res->rle_enabled,
                     "fixture 4 stream metadata match");
    assert_cleanup_and_dir_clean(transport, sub_dir, false);

    // 准则 6：断言线上 0x11 帧 bytes 8..12 恒为 0
    bool checked_0x11 = false;
    std::array<std::uint8_t, atk::proto::k_fpga_max_payload_len> payload_buf{};
    for (const auto& rec : transport.recorded_outs()) {
        const auto len =
            atk::hal::extract_fpga_out_payload(rec, atk::proto::k_fpga_op_config, payload_buf);
        if (len.has_value()) {
            atk::test::check(*len == atk::proto::k_config_payload_len, "0x11 len == 13");
            for (std::size_t byte_idx = 8U; byte_idx <= 12U; ++byte_idx) {
                atk::test::check(payload_buf.at(byte_idx) == 0U,
                                 "stream 0x11 bytes 8..12 must be 0 on the wire");
            }
            checked_0x11 = true;
        }
    }
    atk::test::check(checked_0x11, "0x11 wire frame must be recorded");

    const auto samples = read_bin_samples(out_bin);
    atk::test::check(samples.size() == 256U, "fixture 4 bin has 256 samples");
    for (std::size_t idx = 0U; idx < 256U; ++idx) {
        const auto expected = static_cast<std::uint16_t>(
            gen_channel_bit(0U, idx) | (gen_channel_bit(1U, idx) << 1U) |
            (gen_channel_bit(5U, idx) << 5U));
        atk::test::check(samples.at(idx) == expected, "fixture 4 stream sample mismatch");
    }
}

[[nodiscard]] atk::capture::CaptureRequest make_base_buffer_req(const std::filesystem::path& bin) {
    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = 400ULL;
    req.enabled_channel_mask = 0x0001U;
    req.threshold_uv = 1'600'000;
    req.immediate_trigger = false;
    req.trigger_terms.at(0) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
    req.trigger_term_count = 1U;
    req.pre_trigger_pct = 10U;
    req.timeout_ms = 1200U;
    req.output_bin_path = bin.native();
    return req;
}

void run_failure_case(const std::filesystem::path& sub_dir, const atk::capture::CaptureRequest& req,
                      std::vector<atk::hal::ReplayRecord> recs, atk::cli::ErrorCode expected_code,
                      atk::cli::ExitCode expected_exit) {
    std::filesystem::remove_all(sub_dir);
    std::filesystem::create_directories(sub_dir);
    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(recs), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(!res.has_value(), "failure case must fail");
    atk::test::check(res.error().code == expected_code && res.error().exit_code() == expected_exit,
                     "failure error code and exit code must match SPEC 5.1");
    assert_cleanup_and_dir_clean(transport, sub_dir, true);
}

// 转发适配器：统计 cancel_all()/drain()/cancel 后 read() 次数，使 REQ-HAL-01 的
// 清理序列（0x15 → 等 order=4 → cancel_all → 有界排空）在回放测试中可观测。
class CountingTransport final : public atk::hal::Transport {
public:
    explicit CountingTransport(atk::hal::ReplayTransport& inner) noexcept : inner_(inner) {}

    std::expected<void, atk::hal::HalError> open() noexcept override { return inner_.open(); }
    std::expected<void, atk::hal::HalError> close() noexcept override { return inner_.close(); }

    std::expected<void, atk::hal::HalError>
    write(std::span<const std::uint8_t> data, std::uint32_t timeout_ms) noexcept override {
        return inner_.write(data, timeout_ms);
    }

    std::expected<std::size_t, atk::hal::HalError>
    read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept override {
        if (cancel_calls != 0U) {
            ++reads_after_cancel;
        }
        return inner_.read(buffer, timeout_ms);
    }

    void cancel_all() noexcept override {
        ++cancel_calls;
        inner_.cancel_all();
    }

    std::expected<void, atk::hal::HalError>
    drain(std::uint32_t read_timeout_ms, std::size_t max_reads) noexcept override {
        ++drain_calls;
        return inner_.drain(read_timeout_ms, max_reads);
    }

    [[nodiscard]] std::string_view device_usb_path() const noexcept override {
        return inner_.device_usb_path();
    }

    [[nodiscard]] std::string_view last_error_detail() const noexcept override {
        return inner_.last_error_detail();
    }

    std::size_t cancel_calls{0U};
    std::size_t drain_calls{0U};
    std::size_t reads_after_cancel{0U};

private:
    atk::hal::ReplayTransport& inner_;
};

// SPEC §9「超时与清理」：采集期 USB 错误路径（IN 读失败 -71）必须执行完整
// ABORT_AND_FLUSH 清理序列（0x15 停止 → 等 order=4 → cancel_all → 有界排空、
// 不发 0x87 0/0x18、无残留文件），且紧接的采集在全新回放传输上直接成功
// （REQ-HAL-01/REQ-HAL-02 的离线等价；真机形态见 HIL-04/05/08 与 run_gate3.sh G3-4）。
void test_usb_error_cleanup_and_recovery(const std::filesystem::path& work_dir) {
    // 1. 注入 USB 错误并断言完整清理序列。
    const std::filesystem::path sub_dir = work_dir / "fail_usb_io_cleanup";
    std::filesystem::remove_all(sub_dir);
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "out.bin";
    const auto req = make_base_buffer_req(out_bin);
    std::vector<atk::hal::ReplayRecord> recs;
    append_standard_handshake(recs);
    append_config_out(recs, req);
    push_in(recs, {}, -71);
    append_stop_cleanup(recs);
    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport inner{std::move(recs), clock};
    CountingTransport transport{inner};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(!res.has_value(), "USB error must fail the capture");
    atk::test::check(res.error().code == atk::cli::ErrorCode::usb_io &&
                         res.error().exit_code() == atk::cli::ExitCode::usb_io_error,
                     "USB error maps to 5 / USB_IO");
    atk::test::check(transport.cancel_calls == 1U,
                     "abort path must cancel all in-flight transfers exactly once");
    atk::test::check(transport.reads_after_cancel >= 1U,
                     "abort path must run the bounded IN-endpoint drain after cancel_all");
    atk::test::check(transport.reads_after_cancel <= 1000U,
                     "cleanup drain must stay within the bounded read limit");
    atk::test::check(inner.was_opened(), "transport must have been opened before the failure");
    assert_cleanup_and_dir_clean(inner, sub_dir, true);

    // 2. 紧接的采集在全新回放传输上成功（不插拔、不 reset —— REQ-HAL-02 离线等价）。
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_buffer_no_trigger.frames";
    auto records = atk::hal::load_frames_file(fixture.c_str());
    atk::test::check(records.has_value(), "load synth_buffer_no_trigger.frames");
    const std::filesystem::path sub_dir2 = work_dir / "after_usb_io_recovery";
    std::filesystem::create_directories(sub_dir2);
    const std::filesystem::path out_bin2 = sub_dir2 / "cap.bin";
    atk::capture::CaptureRequest req2{};
    req2.mode = atk::proto::CaptureMode::buffer;
    req2.sample_rate_hz = 10'000'000ULL;
    req2.samples = 200ULL;
    req2.enabled_channel_mask = 0x0003U;
    req2.threshold_uv = 1'600'000;
    req2.immediate_trigger = true;
    req2.pre_trigger_pct = 10U;
    req2.rle_mode = atk::capture::RleMode::off;
    req2.output_bin_path = out_bin2.native();
    atk::hal::VirtualClock clock2{};
    atk::hal::ReplayTransport transport2{std::move(*records), clock2};
    const auto res2 = atk::capture::run_capture(req2, transport2, clock2);
    atk::test::check(res2.has_value() && res2->captured_samples == 200ULL && !res2->overflow,
                     "next capture after USB-error cleanup must succeed on a fresh transport");
    assert_cleanup_and_dir_clean(transport2, sub_dir2, false);
}

void test_criterion5_buffer_failures(const std::filesystem::path& work_dir) {
    // 1. 触发超时 -> 4 / TRIGGER_TIMEOUT
    {
        const std::filesystem::path sub_dir = work_dir / "fail_trig_timeout";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        const auto req = make_base_buffer_req(out_bin);
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        std::vector<std::uint8_t> ack_stream;
        const std::array<std::uint8_t, 4U> ack = {0U, 0U, atk::proto::k_fpga_op_trigger, 3U};
        append_upstream(ack_stream, atk::proto::k_order_ack, ack);
        push_in(recs, encode_in_wire(ack_stream));
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::trigger_timeout,
                         atk::cli::ExitCode::trigger_timeout);
    }

    // 2. 0x12 应答 != 3 -> 5 / DEVICE_NACK
    {
        const std::filesystem::path sub_dir = work_dir / "fail_nack";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        const auto req = make_base_buffer_req(out_bin);
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        std::vector<std::uint8_t> nack_stream;
        const std::array<std::uint8_t, 4U> nack = {0U, 0U, atk::proto::k_fpga_op_trigger, 1U};
        append_upstream(nack_stream, atk::proto::k_order_ack, nack);
        push_in(recs, encode_in_wire(nack_stream));
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::device_nack,
                         atk::cli::ExitCode::usb_io_error);
    }

    // 3. Transport 报错（status = -71）-> 5 / USB_IO
    {
        const std::filesystem::path sub_dir = work_dir / "fail_usb_io";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        const auto req = make_base_buffer_req(out_bin);
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        push_in(recs, {}, -71);
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::usb_io,
                         atk::cli::ExitCode::usb_io_error);
    }

    // 4. Buffer RLE 超带宽（order=3 flags.bit1 == 1）-> 5 / STREAM_OVERFLOW
    {
        const std::filesystem::path sub_dir = work_dir / "fail_rle_bw";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        auto req = make_base_buffer_req(out_bin);
        req.rle_mode = atk::capture::RleMode::on;
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        std::vector<std::uint8_t> ord3(88U, 0U);
        ord3.at(87) = atk::proto::k_order3_flag_bandwidth_overflow;
        std::vector<std::uint8_t> stream;
        append_upstream(stream, atk::proto::k_order_trigger_offset, ord3);
        push_in(recs, encode_in_wire(stream));
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::stream_overflow,
                         atk::cli::ExitCode::usb_io_error);
    }
}

void test_criterion5_stream_failures(const std::filesystem::path& work_dir) {
    // 5. Stream order=6 payload[2] == 1 -> 5 / STREAM_OVERFLOW
    {
        const std::filesystem::path sub_dir = work_dir / "fail_stream_ovf";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 400ULL;
        req.enabled_channel_mask = 0x0001U;
        req.immediate_trigger = true;
        req.output_bin_path = out_bin.native();
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        std::vector<std::uint8_t> stream;
        const std::array<std::uint8_t, 3U> ovf = {0U, 0U, 1U};
        append_upstream(stream, atk::proto::k_order_complete, ovf);
        push_in(recs, encode_in_wire(stream));
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::stream_overflow,
                         atk::cli::ExitCode::usb_io_error);
    }

    // 6. Stream 单次空窗 > 2 s -> 5 / USB_IO
    {
        const std::filesystem::path sub_dir = work_dir / "fail_stream_gap";
        const std::filesystem::path out_bin = sub_dir / "out.bin";
        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 400ULL;
        req.enabled_channel_mask = 0x0001U;
        req.immediate_trigger = true;
        req.timeout_ms = 5000U;
        req.output_bin_path = out_bin.native();
        std::vector<atk::hal::ReplayRecord> recs;
        append_standard_handshake(recs);
        append_config_out(recs, req);
        append_stop_cleanup(recs);
        run_failure_case(sub_dir, req, std::move(recs), atk::cli::ErrorCode::usb_io,
                         atk::cli::ExitCode::usb_io_error);
    }
}

// 通用轻量生成器基类：完成握手与停止应答，子类控制采集期读行为（热路径零堆分配）。
class ScriptedCaptureGenerator : public atk::hal::ReplayGenerator {
public:
    ScriptedCaptureGenerator() noexcept {
        std::vector<std::uint8_t> info_stream;
        const std::vector<std::uint8_t> ord2 = {
            0U, 0U, 1U, 2U, 0U, 1U, 20U, 10U, 66U, 'A', 'T', 'K', '-', 'D', 'L', '1', '6', 0U,
        };
        append_upstream(info_stream, atk::proto::k_order_device_info, ord2);
        order2_wire_ = encode_in_wire(info_stream);

        std::vector<std::uint8_t> ack_stream;
        const std::array<std::uint8_t, 4U> ack = {0U, 0U, atk::proto::k_fpga_op_stop, 0U};
        append_upstream(ack_stream, atk::proto::k_order_ack, ack);
        stop_ack_wire_ = encode_in_wire(ack_stream);
    }

    std::expected<void, atk::hal::HalError>
    on_write(std::span<const std::uint8_t> data) noexcept override {
        if (data.size() == atk::proto::k_mcu_frame_size) {
            if (data.subspan(1U, 1U).front() == atk::proto::k_mcu_op_version) {
                pending_reply_ = PendingReply::mcu_version;
            }
            return {};
        }
        if (data.size() == atk::proto::k_fpga_block_size) {
            std::array<std::uint8_t, atk::proto::k_fpga_block_size> decoded{};
            if (!atk::proto::convert_to_pc(data, decoded).has_value()) {
                return std::unexpected(atk::hal::HalError::io_error);
            }
            const std::uint8_t opcode = decoded.at(atk::proto::k_fpga_preamble_len + 1U);
            if (opcode == atk::proto::k_fpga_op_device_info) {
                pending_reply_ = PendingReply::order2_info;
            } else if (opcode == atk::proto::k_fpga_op_trigger) {
                pending_reply_ = PendingReply::acq_active;
            } else if (opcode == atk::proto::k_fpga_op_stop) {
                pending_reply_ = PendingReply::stop_ack;
            }
        }
        return {};
    }

    std::expected<std::size_t, atk::hal::HalError>
    on_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept override {
        if (pending_reply_ == PendingReply::mcu_version) {
            pending_reply_ = PendingReply::none;
            const std::array<std::uint8_t, 9U> reply = {0x0AU, 0x81U, 0x01U, 0x61U, 2U, 3U, 1U, 0U, 0U};
            std::ranges::copy(reply, buffer.begin());
            return reply.size();
        }
        if (pending_reply_ == PendingReply::order2_info) {
            pending_reply_ = PendingReply::none;
            std::ranges::copy(order2_wire_, buffer.begin());
            return order2_wire_.size();
        }
        if (pending_reply_ == PendingReply::stop_ack) {
            pending_reply_ = PendingReply::none;
            std::ranges::copy(stop_ack_wire_, buffer.begin());
            return stop_ack_wire_.size();
        }
        if (pending_reply_ == PendingReply::acq_active) {
            return on_acq_read(buffer, timeout_ms);
        }
        return std::unexpected(atk::hal::HalError::timeout);
    }

protected:
    virtual std::expected<std::size_t, atk::hal::HalError>
    on_acq_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept = 0;

private:
    enum class PendingReply : std::uint8_t { none, mcu_version, order2_info, acq_active, stop_ack };

    PendingReply pending_reply_{PendingReply::none};
    std::vector<std::uint8_t> order2_wire_;
    std::vector<std::uint8_t> stop_ack_wire_;
};

class SignalInjectGenerator final : public ScriptedCaptureGenerator {
public:
    explicit SignalInjectGenerator(bool use_sigterm) noexcept : use_sigterm_(use_sigterm) {}

protected:
    std::expected<std::size_t, atk::hal::HalError>
    on_acq_read(std::span<std::uint8_t> /*buffer*/, std::uint32_t /*timeout_ms*/) noexcept override {
        if (!raised_) {
            raised_ = true;
            const bool ok = use_sigterm_ ? atk::core::raise_terminate_signal()
                                         : atk::core::raise_interrupt_signal();
            atk::test::check(ok, "raising real signal must succeed");
        }
        return std::unexpected(atk::hal::HalError::timeout);
    }

private:
    bool use_sigterm_{false};
    bool raised_{false};
};

// Stream 总时长超限生成器：每 2 次 500ms 超时（空窗仅 1s < 2s）送 1 字节数据，持续直至超过总超时。
class SlowStreamGenerator final : public ScriptedCaptureGenerator {
public:
    SlowStreamGenerator() noexcept {
        std::vector<std::uint8_t> stream;
        const std::array<std::uint8_t, 3U> ord1 = {0U, 0U, 0x55U};
        append_upstream(stream, atk::proto::k_order_channel_data, ord1);
        tiny_data_wire_ = encode_in_wire(stream);
    }

protected:
    std::expected<std::size_t, atk::hal::HalError>
    on_acq_read(std::span<std::uint8_t> buffer, std::uint32_t /*timeout_ms*/) noexcept override {
        ++read_calls_;
        if ((read_calls_ % 3U) != 0U) {
            return std::unexpected(atk::hal::HalError::timeout);
        }
        std::ranges::copy(tiny_data_wire_, buffer.begin());
        return tiny_data_wire_.size();
    }

private:
    std::size_t read_calls_{0U};
    std::vector<std::uint8_t> tiny_data_wire_;
};

void test_criterion5_signals_and_stream_total_timeout(const std::filesystem::path& work_dir) {
    atk::test::check(atk::core::install_interrupt_handlers(), "install signal handlers");

    // SIGINT 与 SIGTERM 真实信号中断 -> 7 / INTERRUPTED
    for (const bool use_sigterm : {false, true}) {
        atk::core::clear_interrupt_request();
        const std::filesystem::path sub_dir = work_dir / (use_sigterm ? "fail_sigterm" : "fail_sigint");
        std::filesystem::remove_all(sub_dir);
        std::filesystem::create_directories(sub_dir);
        const std::filesystem::path out_bin = sub_dir / "out.bin";

        const auto req = make_base_buffer_req(out_bin);
        atk::hal::VirtualClock clock{};
        SignalInjectGenerator gen{use_sigterm};
        atk::hal::ReplayTransport transport{gen, clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::core::clear_interrupt_request();

        atk::test::check(!res.has_value(), "signal must abort capture");
        atk::test::check(res.error().code == atk::cli::ErrorCode::interrupted &&
                             res.error().exit_code() == atk::cli::ExitCode::interrupted,
                         "SIGINT/SIGTERM must map to 7 / INTERRUPTED");
        assert_cleanup_and_dir_clean(transport, sub_dir, true);
    }

    // Stream 总时长 > max(--timeout-ms, samples/rate + 2 s)（保持每次空窗 < 2 s）-> 5 / USB_IO
    {
        const std::filesystem::path sub_dir = work_dir / "fail_stream_total";
        std::filesystem::remove_all(sub_dir);
        std::filesystem::create_directories(sub_dir);
        const std::filesystem::path out_bin = sub_dir / "out.bin";

        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::stream;
        req.sample_rate_hz = 1'000'000ULL;
        req.samples = 1'000'000ULL; // 采样时长 1 s -> samples/rate + 2 s = 3 s
        req.enabled_channel_mask = 0x0001U;
        req.immediate_trigger = true;
        req.timeout_ms = 4000U; // max(4 s, 3 s) = 4 s
        req.output_bin_path = out_bin.native();

        atk::hal::VirtualClock clock{};
        SlowStreamGenerator gen{};
        atk::hal::ReplayTransport transport{gen, clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::test::check(!res.has_value(), "stream total timeout must fail");
        atk::test::check(res.error().code == atk::cli::ErrorCode::usb_io &&
                             res.error().exit_code() == atk::cli::ExitCode::usb_io_error,
                         "stream total timeout maps to 5 / USB_IO");
        atk::test::check(clock.now_us() >= 4'000'000ULL,
                         "stream total timeout did not fire before max(--timeout-ms, dur+2s)");
        assert_cleanup_and_dir_clean(transport, sub_dir, true);
    }
}

void test_criterion6_readout_timeout(const std::filesystem::path& work_dir) {
    // 1. 公式取值断言（契约 A1）
    const double t_short = atk::proto::compute_readout_timeout_s(100'000ULL, 10'000ULL, 20'000'000ULL);
    atk::test::check(std::fabs(t_short - 2.0) < 1e-9, "short capture clamped to 2.0 s");

    // post = 9M / 1M = 9.0 s; transfer = 3 * 10M / 20M = 1.5 s => 10.5 s
    const double t_post = atk::proto::compute_readout_timeout_s(10'000'000ULL, 1'000'000ULL, 1'000'000ULL);
    atk::test::check(std::fabs(t_post - 10.5) < 1e-9, "post-trigger dominant A1 formula");

    // post = 45M / 250M = 0.18 s; transfer = 3 * 50M / 20M = 7.5 s => 7.68 s
    const double t_xfer =
        atk::proto::compute_readout_timeout_s(50'000'000ULL, 5'000'000ULL, 250'000'000ULL);
    atk::test::check(std::fabs(t_xfer - 7.68) < 1e-9, "transfer dominant A1 formula");

    // 2. 触发行为验证：配置为 samples=5M, pre=500k, rate=1M, ch=1 => A1 = 4.5 + 0.75 = 5.25 s
    const std::filesystem::path sub_dir = work_dir / "readout_timeout";
    std::filesystem::remove_all(sub_dir);
    std::filesystem::create_directories(sub_dir);
    const std::filesystem::path out_bin = sub_dir / "out.bin";

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 1'000'000ULL;
    req.samples = 5'000'000ULL;
    req.enabled_channel_mask = 0x0001U;
    req.immediate_trigger = false;
    req.trigger_terms.at(0) = {.channel = 0U, .condition = atk::proto::TriggerCondition::rising};
    req.trigger_term_count = 1U;
    req.pre_trigger_pct = 10U;
    req.timeout_ms = 500U; // [ARMED] 超时仅 0.5 s，但进入 [READOUT] 后应采用 5.25 s
    req.output_bin_path = out_bin.native();

    std::vector<atk::hal::ReplayRecord> recs;
    append_standard_handshake(recs);
    append_config_out(recs, req);
    std::vector<std::uint8_t> ord3(87U, 0U);
    std::vector<std::uint8_t> enter_readout_stream;
    append_upstream(enter_readout_stream, atk::proto::k_order_trigger_offset, ord3);
    push_in(recs, encode_in_wire(enter_readout_stream));
    // 不发送 order=6，等待 [READOUT] 按 A1 公式超时
    append_stop_cleanup(recs);

    atk::hal::VirtualClock clock{};
    atk::hal::ReplayTransport transport{std::move(recs), clock};
    const auto res = atk::capture::run_capture(req, transport, clock);
    atk::test::check(!res.has_value(), "stalled readout must time out");
    atk::test::check(res.error().code == atk::cli::ErrorCode::usb_io &&
                         res.error().exit_code() == atk::cli::ExitCode::usb_io_error,
                     "readout timeout maps to 5 / USB_IO");
    // 虚拟时间：握手 4 次排空（开头、0x87 0、0x87 1、order=2 后，各 50ms）+ settle(30ms)
    //          + readout(5250ms) + stop drain(50ms) = 5530ms
    atk::test::check(clock.now_us() >= 5'250'000ULL && clock.now_us() <= 5'600'000ULL,
                     "readout timeout must fire at exact A1 deadline (5.25 s), not armed 0.5 s");
    assert_cleanup_and_dir_clean(transport, sub_dir, true);
}

void test_prevalidation_never_opens_transport() {
    // 1. 预校验失败时绝不打开 Transport（准则 8）
    {
        atk::capture::CaptureRequest bad_req{};
        bad_req.mode = atk::proto::CaptureMode::buffer;
        bad_req.sample_rate_hz = 20'000'000ULL;
        bad_req.samples = 50ULL; // < 100
        bad_req.enabled_channel_mask = 0x0001U;

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::vector<atk::hal::ReplayRecord>{}, clock};
        const auto res = atk::capture::run_capture(bad_req, transport, clock);
        atk::test::check(!res.has_value() && res.error().exit_code() == atk::cli::ExitCode::invalid_args,
                         "samples < 100 returns exit 2");
        atk::test::check(!transport.was_opened(), "pre-validation must not open transport");
    }

    // 2. 超预算（落盘或内存）返回 2 / EXCEEDS_MAX_BYTES 且不打开 Transport
    {
        atk::capture::CaptureRequest over_budget{};
        over_budget.mode = atk::proto::CaptureMode::buffer;
        over_budget.sample_rate_hz = 20'000'000ULL;
        over_budget.samples = 1000ULL;
        over_budget.enabled_channel_mask = 0x0001U;
        over_budget.max_bytes = 1000ULL; // < 1000*2

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::vector<atk::hal::ReplayRecord>{}, clock};
        const auto res = atk::capture::run_capture(over_budget, transport, clock);
        atk::test::check(!res.has_value() &&
                             res.error().code == atk::cli::ErrorCode::exceeds_max_bytes &&
                             res.error().exit_code() == atk::cli::ExitCode::invalid_args,
                         "exceeds_max_bytes returns exit 2");
        atk::test::check(!transport.was_opened(), "budget failure must not open transport");
    }
}

void test_handshake_failures() {
    // 1. MCU 0x62 Bootloader 应答 -> 3 / NO_DEVICE
    {
        std::vector<atk::hal::ReplayRecord> recs;
        push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_version, {}));
        push_in(recs, {0x0AU, 0x81U, 0x01U, 0x62U, 2U, 3U, 1U, 0U, 0U});
        atk::capture::CaptureRequest req{};
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 200ULL;
        req.enabled_channel_mask = 0x0001U;

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(recs), clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::test::check(!res.has_value() && res.error().code == atk::cli::ErrorCode::no_device &&
                             res.error().exit_code() == atk::cli::ExitCode::no_device,
                         "MCU 0x62 maps to 3 / NO_DEVICE");
    }

    // 2. 未知型号 -> 3 / UNKNOWN_MODEL
    {
        std::vector<atk::hal::ReplayRecord> recs;
        push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_version, {}));
        push_in(recs, {0x0AU, 0x81U, 0x01U, 0x61U, 2U, 3U, 1U, 0U, 0U});
        const std::array<std::uint8_t, 1U> dormant = {atk::proto::k_mcu_reset_dormant};
        push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_reset_state, dormant));
        const std::array<std::uint8_t, 1U> wake = {atk::proto::k_mcu_reset_active};
        push_out(recs, make_mcu_wire(atk::proto::k_mcu_op_reset_state, wake));
        push_out(recs, make_fpga_wire(atk::proto::k_fpga_op_device_info, {}));
        const std::vector<std::uint8_t> ord2 = {
            0U, 0U, 1U, 2U, 0U, 1U, 20U, 10U, 66U, 'O', 'T', 'H', 'E', 'R', '-', '9', '9', 0U,
        };
        std::vector<std::uint8_t> stream;
        append_upstream(stream, atk::proto::k_order_device_info, ord2);
        push_in(recs, encode_in_wire(stream));

        atk::capture::CaptureRequest req{};
        req.sample_rate_hz = 20'000'000ULL;
        req.samples = 200ULL;
        req.enabled_channel_mask = 0x0001U;

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(recs), clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::test::check(!res.has_value() && res.error().code == atk::cli::ErrorCode::unknown_model &&
                             res.error().exit_code() == atk::cli::ExitCode::no_device,
                         "unknown model maps to 3 / UNKNOWN_MODEL");
    }
}

void test_replay_mismatch_and_unconsumed() {
    const std::filesystem::path fixture =
        std::filesystem::path{ATK_REPLAY_FIXTURES_DIR} / "synth_buffer_no_trigger.frames";

    // 1. 未消费尾部 OUT 记录（契约 B5，无法被 drain 消耗）-> 5 / USB_IO 且消息含 replay mismatch
    {
        auto records = atk::hal::load_frames_file(fixture.c_str());
        atk::test::check(records.has_value(), "load fixture for unconsumed test");
        push_out(*records, {0x01U, 0x02U});

        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 10'000'000ULL;
        req.samples = 200ULL;
        req.enabled_channel_mask = 0x0003U;
        req.threshold_uv = 1'600'000;
        req.immediate_trigger = true;
        req.rle_mode = atk::capture::RleMode::off;

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(*records), clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::test::check(!res.has_value() && res.error().code == atk::cli::ErrorCode::usb_io &&
                             res.error().message_view().contains("replay mismatch"),
                         "unconsumed trailing record must fail with replay mismatch");
    }

    // 2. OUT 线上字节不匹配（契约 B3，请求采样率与 fixture 不符）-> 5 / USB_IO
    {
        auto records = atk::hal::load_frames_file(fixture.c_str());
        atk::test::check(records.has_value(), "load fixture for OUT mismatch");

        atk::capture::CaptureRequest req{};
        req.mode = atk::proto::CaptureMode::buffer;
        req.sample_rate_hz = 20'000'000ULL; // fixture 为 10M
        req.samples = 200ULL;
        req.enabled_channel_mask = 0x0003U;
        req.threshold_uv = 1'600'000;
        req.immediate_trigger = true;
        req.rle_mode = atk::capture::RleMode::off;

        atk::hal::VirtualClock clock{};
        atk::hal::ReplayTransport transport{std::move(*records), clock};
        const auto res = atk::capture::run_capture(req, transport, clock);
        atk::test::check(!res.has_value() && res.error().code == atk::cli::ErrorCode::usb_io &&
                             res.error().message_view().contains("replay mismatch"),
                         "OUT wire mismatch must fail with replay mismatch");
    }
}

} // namespace

int main() {
    atk::core::clear_interrupt_request();
    const std::filesystem::path work_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_capture_replay";
    std::filesystem::remove_all(work_dir);
    std::filesystem::create_directories(work_dir);

    test_fixture_buffer_non_rle_offset(work_dir);
    test_fixture_buffer_no_trigger(work_dir);
    test_fixture_buffer_rle_cap_overflow(work_dir);
    test_fixture_stream_ok(work_dir);
    test_criterion5_buffer_failures(work_dir);
    test_criterion5_stream_failures(work_dir);
    test_criterion5_signals_and_stream_total_timeout(work_dir);
    test_usb_error_cleanup_and_recovery(work_dir);
    test_criterion6_readout_timeout(work_dir);
    test_prevalidation_never_opens_transport();
    test_handshake_failures();
    test_replay_mismatch_and_unconsumed();

    std::filesystem::remove_all(work_dir);
    static_cast<void>(std::puts("test_capture_replay: ok"));
    return 0;
}
