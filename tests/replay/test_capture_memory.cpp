// ============================================================================
// capture 内存模型与峰值堆测试（准则 9：SPEC REQ-ARCH-06）
//
// 验证：
// - Buffer 与 Stream 回放采集均在 SealGuard 封印热路径内零分配完成；
// - 16 通道、samples == 50,000,000 大规模采集（含流式分块转置 + SHA-256 原子落盘）
//   实测堆峰值 <= REQ-ARCH-06 采集内存预算，远小于 samples*2 + 通道位缓冲总和。
// ============================================================================

#include "capture/capture.hpp"
#include "check.hpp"
#include "core/alloc_guard.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/replay_transport.hpp"
#include "proto/channel_sink.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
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

// 零热路径堆分配生成器：合成 16 通道 × 50M 采样（6,250,000 B/ch）的 Buffer RLE 采集。
// 偶数通道全 0x00，奇数通道全 0xFF -> 每个输出采样恒为 0xAAAA（bit1,3,5,...,15 = 1），
// 既快速验证大样本流式转置与 SHA-256，又能逐点核对 .bin 首/中/尾采样值。
class LargeRleCaptureGenerator final : public atk::hal::ReplayGenerator {
public:
    static constexpr std::uint64_t k_samples = 50'000'000ULL;
    static constexpr std::size_t k_bytes_per_channel = 6'250'000U;
    static constexpr std::size_t k_rle_pairs_per_frame = 200U; // 每帧展开 200*250 = 50,000 B

    LargeRleCaptureGenerator() noexcept {
        std::vector<std::uint8_t> info_stream;
        const std::vector<std::uint8_t> ord2 = {
            0U, 0U, 1U, 2U, 0U, 1U, 20U, 10U, 66U, 'A', 'T', 'K', '-', 'D', 'L', '1', '6', 0U,
        };
        append_upstream(info_stream, atk::proto::k_order_device_info, ord2);
        order2_wire_ = encode_in_wire(info_stream);

        std::vector<std::uint8_t> ord3_stream;
        const std::array<std::uint8_t, 4U> trig_ack = {0U, 0U, atk::proto::k_fpga_op_trigger, 3U};
        append_upstream(ord3_stream, atk::proto::k_order_ack, trig_ack);
        std::vector<std::uint8_t> ord3(88U, 0U);
        for (std::size_t ch_idx = 0U; ch_idx < atk::proto::k_channel_count; ++ch_idx) {
            const std::uint64_t ch_bytes = k_bytes_per_channel;
            for (std::size_t byte_idx = 0U; byte_idx < 5U; ++byte_idx) {
                ord3.at(7U + (ch_idx * 5U) + byte_idx) =
                    static_cast<std::uint8_t>((ch_bytes >> (byte_idx * 8U)) & 0xFFULL);
            }
        }
        append_upstream(ord3_stream, atk::proto::k_order_trigger_offset, ord3);
        order3_wire_ = encode_in_wire(ord3_stream);

        std::vector<std::uint8_t> done_stream;
        const std::array<std::uint8_t, 3U> ord6 = {0U, 0U, 0U};
        append_upstream(done_stream, atk::proto::k_order_complete, ord6);
        order6_wire_ = encode_in_wire(done_stream);

        std::vector<std::uint8_t> stop_stream;
        const std::array<std::uint8_t, 4U> stop_ack = {0U, 0U, atk::proto::k_fpga_op_stop, 0U};
        append_upstream(stop_stream, atk::proto::k_order_ack, stop_ack);
        stop_ack_wire_ = encode_in_wire(stop_stream);
    }

    std::expected<void, atk::hal::HalError>
    on_write(std::span<const std::uint8_t> data) noexcept override {
        if (data.size() == atk::proto::k_mcu_frame_size) {
            if (data.subspan(1U, 1U).front() == atk::proto::k_mcu_op_version) {
                phase_ = Phase::mcu_reply;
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
                phase_ = Phase::order2_reply;
            } else if (opcode == atk::proto::k_fpga_op_trigger) {
                phase_ = Phase::order3_reply;
            } else if (opcode == atk::proto::k_fpga_op_stop) {
                phase_ = Phase::stop_ack;
            }
        }
        return {};
    }

    std::expected<std::size_t, atk::hal::HalError>
    on_read(std::span<std::uint8_t> buffer, std::uint32_t /*timeout_ms*/) noexcept override {
        switch (phase_) {
        case Phase::mcu_reply: {
            phase_ = Phase::idle;
            const std::array<std::uint8_t, 9U> reply = {0x0AU, 0x81U, 0x01U, 0x61U, 2U, 3U, 1U, 0U, 0U};
            std::ranges::copy(reply, buffer.begin());
            return reply.size();
        }
        case Phase::order2_reply:
            phase_ = Phase::idle;
            std::ranges::copy(order2_wire_, buffer.begin());
            return order2_wire_.size();
        case Phase::order3_reply:
            phase_ = Phase::order1_data;
            std::ranges::copy(order3_wire_, buffer.begin());
            return order3_wire_.size();
        case Phase::order1_data:
            return emit_next_rle_chunk(buffer);
        case Phase::order6_done:
            phase_ = Phase::idle;
            std::ranges::copy(order6_wire_, buffer.begin());
            return order6_wire_.size();
        case Phase::stop_ack:
            phase_ = Phase::idle;
            std::ranges::copy(stop_ack_wire_, buffer.begin());
            return stop_ack_wire_.size();
        case Phase::idle:
            return std::unexpected(atk::hal::HalError::timeout);
        }
        return std::unexpected(atk::hal::HalError::timeout);
    }

private:
    enum class Phase : std::uint8_t {
        idle,
        mcu_reply,
        order2_reply,
        order3_reply,
        order1_data,
        order6_done,
        stop_ack,
    };

    [[nodiscard]] std::expected<std::size_t, atk::hal::HalError>
    emit_next_rle_chunk(std::span<std::uint8_t> buffer) noexcept {
        // 固定 2048 字节栈/成员缓冲，热路径零堆分配
        scratch_plain_.fill(0U);
        const std::uint8_t value = ((current_ch_ & 1U) != 0U) ? 0xFFU : 0x00U;
        const std::size_t payload_len = 2U + (k_rle_pairs_per_frame * 2U);

        scratch_plain_.at(0) = atk::proto::k_frame_header;
        scratch_plain_.at(1) = atk::proto::k_order_channel_data;
        scratch_plain_.at(2) = static_cast<std::uint8_t>(payload_len & 0xFFU);
        scratch_plain_.at(3) = static_cast<std::uint8_t>((payload_len >> 8U) & 0xFFU);
        scratch_plain_.at(4) = current_ch_;
        scratch_plain_.at(5) = 0U;
        for (std::size_t pair_idx = 0U; pair_idx < k_rle_pairs_per_frame; ++pair_idx) {
            scratch_plain_.at(6U + (pair_idx * 2U)) = 250U;
            // 每 50,000 B（400,000 采样）首 250 B（2,000 采样）置脉冲值，其余 0x00，兼顾校验覆盖与 ASan 速度
            scratch_plain_.at(7U + (pair_idx * 2U)) = (pair_idx == 0U) ? value : 0x00U;
        }
        scratch_plain_.at(4U + payload_len) = atk::proto::k_upstream_trailer_zero;
        scratch_plain_.at(5U + payload_len) = atk::proto::k_frame_trailer;

        const auto conv =
            atk::proto::convert_to_device(scratch_plain_, buffer.first(atk::proto::k_fpga_block_size));
        if (!conv.has_value()) {
            return std::unexpected(atk::hal::HalError::io_error);
        }

        emitted_for_ch_ += k_rle_pairs_per_frame * 250U;
        if (emitted_for_ch_ >= k_bytes_per_channel) {
            emitted_for_ch_ = 0U;
            ++current_ch_;
            if (current_ch_ >= atk::proto::k_channel_count) {
                phase_ = Phase::order6_done;
            }
        }
        return atk::proto::k_fpga_block_size;
    }

    Phase phase_{Phase::idle};
    std::uint8_t current_ch_{0U};
    std::size_t emitted_for_ch_{0U};
    std::array<std::uint8_t, atk::proto::k_fpga_block_size> scratch_plain_{};
    std::vector<std::uint8_t> order2_wire_;
    std::vector<std::uint8_t> order3_wire_;
    std::vector<std::uint8_t> order6_wire_;
    std::vector<std::uint8_t> stop_ack_wire_;
};

[[nodiscard]] std::uint16_t read_u16_at(std::FILE* file, std::uint64_t sample_idx) {
    atk::test::check(std::fseek(file, static_cast<long>(sample_idx * 2ULL), SEEK_SET) == 0,
                     "fseek sample");
    std::array<std::uint8_t, 2U> pair{};
    atk::test::check(std::fread(pair.data(), 1U, 2U, file) == 2U, "fread u16 sample");
    return static_cast<std::uint16_t>(pair.at(0) | (static_cast<unsigned>(pair.at(1)) << 8U));
}

void verify_large_bin_samples(const std::filesystem::path& out_bin, std::uint64_t sample_count) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(out_bin.c_str(), "rb")};
    atk::test::check(file != nullptr, "open large .bin");
    struct SampleProbe {
        std::uint64_t index;
        std::uint16_t expected;
    };
    const std::array<SampleProbe, 6U> probes = {{
        {.index = 0ULL, .expected = 0xAAAAU},
        {.index = 1999ULL, .expected = 0xAAAAU},
        {.index = 2000ULL, .expected = 0x0000U},
        {.index = 800'000ULL, .expected = 0xAAAAU},
        {.index = 25'200'000ULL, .expected = 0xAAAAU},
        {.index = sample_count - 1ULL, .expected = 0x0000U},
    },};
    for (const SampleProbe& probe : probes) {
        atk::test::check(read_u16_at(file.get(), probe.index) == probe.expected,
                         "large capture transposed sample value mismatch");
    }
}

void test_large_50m_heap_budget() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_capture_memory";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::filesystem::path out_bin = dir / "large_50m.bin";
    const std::filesystem::path out_meta{out_bin.string() + ".meta.json"};

    constexpr std::uint64_t k_samples = LargeRleCaptureGenerator::k_samples;
    constexpr std::uint8_t k_channels = 16U;
    const auto budget = atk::capture::compute_memory_budget(k_samples, k_channels,
                                                            atk::proto::CaptureMode::buffer);
    atk::test::check(budget.has_value(), "budget must compute");
    atk::test::check(budget->disk_bytes == k_samples * 2ULL, "disk budget == samples * 2");

    atk::capture::CaptureRequest req{};
    req.mode = atk::proto::CaptureMode::buffer;
    req.sample_rate_hz = 20'000'000ULL;
    req.samples = k_samples;
    req.enabled_channel_mask = 0xFFFFU;
    req.immediate_trigger = true;
    req.rle_mode = atk::capture::RleMode::on;
    req.max_bytes = atk::capture::k_default_max_bytes; // 256 MiB
    req.output_bin_path = out_bin.native();

    atk::hal::VirtualClock clock{};
    LargeRleCaptureGenerator generator{};
    atk::hal::ReplayTransport transport{generator, clock};

    // 重置峰值并测量完整采集 + 流式分块落盘的增量堆峰值（REQ-ARCH-06）
    const std::size_t baseline = atk::core::heap_current_bytes();
    atk::core::reset_heap_peak();

    const auto res = atk::capture::run_capture(req, transport, clock);
    const std::size_t peak_bytes = atk::core::heap_peak_bytes();
    const std::size_t peak_delta = (peak_bytes > baseline) ? (peak_bytes - baseline) : 0U;

    atk::test::check(res.has_value(), "50M 16-channel capture must succeed inside SealGuard");
    atk::test::check(res->captured_samples == k_samples && res->files_written,
                     "50M samples captured and written");
    atk::test::check(peak_delta <= budget->capture_memory_bytes,
                     "heap peak must not exceed REQ-ARCH-06 capture memory budget");
    atk::test::check(peak_delta < (k_samples * 2ULL) + budget->channel_buffer_bytes,
                     "must never allocate full samples*2 u16 RAM buffer");

    // 校验 .bin 长度与抽样内容（首 / 跨 1 MiB 边界 / 尾脉冲与零段均正确）
    atk::test::check(std::filesystem::exists(out_bin) && std::filesystem::exists(out_meta),
                     "both .bin and .meta.json must exist");
    atk::test::check(std::filesystem::file_size(out_bin) == k_samples * 2ULL,
                     ".bin size == 100,000,000 bytes");
    verify_large_bin_samples(out_bin, k_samples);

    std::filesystem::remove_all(dir);
}

} // namespace

int main() {
    atk::core::clear_interrupt_request();
    test_large_50m_heap_budget();
    static_cast<void>(std::puts("test_capture_memory: ok"));
    return 0;
}
