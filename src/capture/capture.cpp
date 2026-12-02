#include "capture/capture.hpp"

#include "capture/link.hpp"

#include "cli/exit_code.hpp"
#include "core/alloc_guard.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"
#include "proto/channel_sink.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"
#include "proto/frame_parser.hpp"
#include "storage/capture_writer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <limits>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace atk::capture {
namespace {

constexpr std::uint32_t k_async_step_timeout_ms = 500U;     // REQ-HAL-04
constexpr std::uint64_t k_max_acq_reads = 100'000'000ULL;
constexpr std::uint64_t k_stop_ack_timeout_us = 200'000ULL; // REQ-HAL-01 (200 ms)
constexpr std::uint64_t k_cleanup_max_us = 3'000'000ULL;    // REQ-HAL-01 (3 s)
constexpr std::uint64_t k_stream_gap_timeout_us = 2'000'000ULL;

using detail::copy_text;
using detail::feed_in_transfer;
using detail::k_max_drain_reads;
using detail::k_sync_read_timeout_ms;
using detail::make_error;
using detail::map_hal_error;
using detail::perform_handshake;
using detail::read_and_dispatch;
using detail::send_fpga_cmd;

void format_rate_hint(proto::CaptureMode mode, std::uint8_t channel_count,
                      CaptureError& err) noexcept {
    const auto avail = proto::available_sample_rates(mode, channel_count);
    std::size_t pos = copy_text(err.hint, "available rates (Hz): ");
    for (std::size_t idx = 0U; idx < avail.count; ++idx) {
        if (idx > 0U && pos + 2U < err.hint.size()) {
            err.hint.at(pos++) = ',';
            err.hint.at(pos++) = ' ';
        }
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto res = std::to_chars(err.hint.data() + pos, err.hint.data() + err.hint.size(),
                                       avail.rates_hz.at(idx));
        if (res.ec != std::errc{}) {
            break;
        }
        pos = static_cast<std::size_t>(res.ptr - err.hint.data());
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
    err.hint_len = pos;
}

struct CaptureBuffers {
    detail::LinkBuffers link;
    std::vector<std::uint8_t> channel_pool;
    std::vector<std::uint16_t> transpose_chunk;

    void allocate(const ValidatedCaptureConfig& config, proto::ChannelDataSink& sink) noexcept {
        const std::size_t per_ch = proto::channel_buffer_capacity(config.samples);
        channel_pool.resize(per_ch * static_cast<std::size_t>(config.enabled_channel_count));
        link.allocate();
        transpose_chunk.resize(storage::k_transpose_chunk_samples);

        sink.reset();
        for (std::size_t idx = 0U; idx < config.enabled_channel_count; ++idx) {
            const std::uint8_t ch_id = config.enabled_channels.at(idx);
            const auto slice = std::span<std::uint8_t>{channel_pool}.subspan(idx * per_ch, per_ch);
            if (!sink.configure_channel(ch_id, slice).has_value()) {
                std::abort();
            }
        }
    }
};

// 继承 LinkIo：链路工具函数可直接接收 RuntimeContext。
struct RuntimeContext : detail::LinkIo {
    const ValidatedCaptureConfig* config{nullptr};
    CaptureBuffers* buffers{nullptr};
    proto::ChannelDataSink* sink{nullptr};
};



struct AcquisitionOutcome {
    bool overflow{false};
};

struct BufferLoopState {
    bool in_readout{false};
    bool order3_seen{false};
    bool overflow{false};
    bool completed{false};
    bool has_error{false};
    CaptureError error{};
    std::uint64_t armed_start_us{0ULL};
    std::uint64_t readout_start_us{0ULL};
    std::uint64_t armed_timeout_us{0ULL};
    std::uint64_t readout_timeout_us{0ULL};
};

void enter_readout_if_armed(BufferLoopState& state, std::uint64_t now_us) noexcept {
    if (!state.in_readout) {
        state.in_readout = true;
        state.readout_start_us = now_us;
    }
}

bool handle_buffer_order3(const RuntimeContext& ctx, BufferLoopState& state,
                          std::span<const std::uint8_t> payload) noexcept {
    enter_readout_if_armed(state, ctx.clock->now_us());
    if (state.order3_seen) {
        state.has_error = true;
        state.error = make_error(cli::ErrorCode::usb_io, "duplicate order=3 frame received");
        return false;
    }
    state.order3_seen = true;
    const auto reply = proto::decode_order3_trigger_offset(payload, proto::CaptureMode::buffer,
                                                           ctx.config->rle_enabled);
    if (!reply.has_value()) {
        state.has_error = true;
        state.error = make_error(cli::ErrorCode::usb_io, "malformed order=3 frame");
        return false;
    }
    if (reply->bandwidth_overflow) {
        state.has_error = true;
        state.error = make_error(cli::ErrorCode::stream_overflow, "buffer RLE bandwidth overflow");
        return false;
    }
    if (reply->capacity_overflow) {
        state.overflow = true;
    }
    const auto skip_bits = proto::compute_buffer_skip_bits(
        *reply, ctx.config->enabled_channel_mask, ctx.config->samples,
        ctx.config->pre_trigger_depth);
    if (!skip_bits.has_value()) {
        state.has_error = true;
        state.error = make_error(cli::ErrorCode::usb_io, "invalid order=3 skip_bits");
        return false;
    }
    if (!ctx.sink->apply_order3_skip_bits(*skip_bits).has_value()) {
        state.has_error = true;
        state.error = make_error(cli::ErrorCode::usb_io, "failed to apply order=3 skip_bits");
        return false;
    }
    return true;
}

bool handle_buffer_frame(const RuntimeContext& ctx, BufferLoopState& state,
                         proto::UpstreamFrame frame) noexcept {
    switch (frame.order) {
    case proto::k_order_ack: {
        const auto ack = proto::decode_order4_ack(frame.payload);
        if (ack.has_value() && ack->opcode == proto::k_fpga_op_trigger &&
            (!ack->has_status || ack->status != proto::k_trigger_ack_accepted)) {
            state.has_error = true;
            state.error =
                make_error(cli::ErrorCode::device_nack, "device rejected 0x12 trigger command");
            return false;
        }
        return true;
    }
    case proto::k_order_progress: {
        const auto prog = proto::decode_order5_progress(frame.payload);
        if (prog.has_value() && prog->samples_progress > ctx.config->pre_trigger_depth) {
            enter_readout_if_armed(state, ctx.clock->now_us());
        }
        return true;
    }
    case proto::k_order_trigger_offset:
        return handle_buffer_order3(ctx, state, frame.payload);
    case proto::k_order_channel_data: {
        enter_readout_if_armed(state, ctx.clock->now_us());
        const auto feed_res = ctx.sink->feed_order1(frame.payload, ctx.config->rle_enabled);
        if (!feed_res.has_value()) {
            state.has_error = true;
            state.error = make_error(cli::ErrorCode::usb_io, "invalid order=1 channel data or RLE");
            return false;
        }
        return true;
    }
    case proto::k_order_complete: {
        const auto done = proto::decode_order6_complete(frame.payload);
        if (!done.has_value()) {
            state.has_error = true;
            state.error = make_error(cli::ErrorCode::usb_io, "malformed order=6 complete frame");
            return false;
        }
        state.completed = true;
        return false;
    }
    default:
        return true;
    }
}

[[nodiscard]] std::expected<std::uint32_t, CaptureError>
compute_buffer_read_step(const BufferLoopState& state, std::uint64_t now_us) noexcept {
    if (!state.in_readout) {
        const std::uint64_t elapsed = now_us - state.armed_start_us;
        if (elapsed >= state.armed_timeout_us) {
            return std::unexpected(
                make_error(cli::ErrorCode::trigger_timeout, "timed out waiting for trigger"));
        }
        const std::uint64_t remaining_ms = ((state.armed_timeout_us - elapsed) + 999ULL) / 1000ULL;
        return static_cast<std::uint32_t>(
            std::clamp<std::uint64_t>(remaining_ms, 1ULL, k_async_step_timeout_ms));
    }
    const std::uint64_t elapsed = now_us - state.readout_start_us;
    if (elapsed >= state.readout_timeout_us) {
        return std::unexpected(make_error(cli::ErrorCode::usb_io, "buffer readout timed out"));
    }
    const std::uint64_t remaining_ms = ((state.readout_timeout_us - elapsed) + 999ULL) / 1000ULL;
    return static_cast<std::uint32_t>(
        std::clamp<std::uint64_t>(remaining_ms, 1ULL, k_async_step_timeout_ms));
}

[[nodiscard]] std::expected<AcquisitionOutcome, CaptureError>
run_buffer_loop(const RuntimeContext& ctx) noexcept {
    BufferLoopState state{};
    state.armed_start_us = ctx.clock->now_us();
    state.armed_timeout_us = static_cast<std::uint64_t>(ctx.config->timeout_ms) * 1000ULL;
    const double readout_s = proto::compute_readout_timeout_s(
        ctx.config->samples, ctx.config->pre_trigger_depth, ctx.config->sample_rate_hz);
    state.readout_timeout_us = static_cast<std::uint64_t>(std::ceil(readout_s * 1'000'000.0));

    const auto on_frame = [&](proto::UpstreamFrame frame) noexcept -> bool {
        return handle_buffer_frame(ctx, state, frame);
    };

    for (std::uint64_t iter = 0U; iter < k_max_acq_reads && !state.completed; ++iter) {
        if (core::interrupt_requested()) {
            return std::unexpected(
                make_error(cli::ErrorCode::interrupted, "capture interrupted by signal"));
        }
        const auto step_ms = compute_buffer_read_step(state, ctx.clock->now_us());
        if (!step_ms.has_value()) {
            return std::unexpected(step_ms.error());
        }
        const auto step_res = read_and_dispatch(
            ctx, *step_ms, "USB read failed during buffer capture", on_frame);
        if (!step_res.has_value()) {
            return std::unexpected(step_res.error());
        }
        if (state.has_error) {
            return std::unexpected(state.error);
        }
    }

    if (!state.completed) {
        return std::unexpected(
            make_error(cli::ErrorCode::usb_io, "buffer read iteration limit reached"));
    }
    return AcquisitionOutcome{.overflow = state.overflow};
}

struct StreamLoopState {
    bool completed{false};
    bool has_error{false};
    CaptureError error{};
    std::uint64_t start_us{0ULL};
    std::uint64_t last_data_us{0ULL};
    std::uint64_t total_timeout_us{0ULL};
    // 隐藏选项（Gate 3 C2）：首批 order=1 数据后停读 IN 端点一次并重置空窗计时。
    std::uint32_t host_stall_ms{0U};
    bool stall_done{false};
};

bool handle_stream_frame(const RuntimeContext& ctx, StreamLoopState& state,
                         proto::UpstreamFrame frame) noexcept {
    switch (frame.order) {
    case proto::k_order_ack: {
        const auto ack = proto::decode_order4_ack(frame.payload);
        if (ack.has_value() && ack->opcode == proto::k_fpga_op_trigger &&
            (!ack->has_status || ack->status != proto::k_trigger_ack_accepted)) {
            state.has_error = true;
            state.error =
                make_error(cli::ErrorCode::device_nack, "device rejected 0x12 stream start");
            return false;
        }
        return true;
    }
    case proto::k_order_channel_data: {
        const auto feed_res = ctx.sink->feed_order1(frame.payload, false);
        if (!feed_res.has_value()) {
            state.has_error = true;
            state.error = make_error(cli::ErrorCode::usb_io, "invalid order=1 stream data");
            return false;
        }
        state.last_data_us = ctx.clock->now_us();
        if (ctx.sink->all_enabled_have_samples(ctx.config->samples)) {
            state.completed = true;
            return false;
        }
        return true;
    }
    case proto::k_order_complete: {
        const auto done = proto::decode_order6_complete(frame.payload);
        if (!done.has_value()) {
            state.has_error = true;
            state.error = make_error(cli::ErrorCode::usb_io, "malformed order=6 frame");
            return false;
        }
        if (done->is_stream_overflow()) {
            state.has_error = true;
            state.error =
                make_error(cli::ErrorCode::stream_overflow, "device reported stream overflow");
            return false;
        }
        state.completed = true;
        return false;
    }
    default:
        return true;
    }
}

[[nodiscard]] std::expected<void, CaptureError>
check_stream_timeouts(const StreamLoopState& state, std::uint64_t now_us) noexcept {
    if ((now_us - state.last_data_us) > k_stream_gap_timeout_us) {
        return std::unexpected(
            make_error(cli::ErrorCode::usb_io, "stream data gap exceeded 2 seconds"));
    }
    if ((now_us - state.start_us) > state.total_timeout_us) {
        return std::unexpected(make_error(cli::ErrorCode::usb_io, "stream total duration timed out"));
    }
    return {};
}

// 隐藏选项（Gate 3 C2，DL16_PROTOCOL.md §12.3）：首批 order=1 数据后停读 IN 端点一次。
// 停读期间不调用 read()，传输池 URB 用尽后设备被 NAK 反压；实测 MCU 1.9 / FPGA 2.22
// 对 ≥5 s 的完全停读在恢复后立即上报 order=6 payload[2]==1（超容量）。恢复时重置
// 空窗计时，使 2 s 空窗守卫不误报（该守卫无法区分停读注入与设备停发）。
[[nodiscard]] std::expected<void, CaptureError>
host_stall_once(const RuntimeContext& ctx, StreamLoopState& state) noexcept {
    state.stall_done = true;
    std::uint64_t waited_us = 0ULL;
    const std::uint64_t target_us = static_cast<std::uint64_t>(state.host_stall_ms) * 1000ULL;
    while (waited_us < target_us) {
        if (core::interrupt_requested()) {
            return std::unexpected(
                make_error(cli::ErrorCode::interrupted, "capture interrupted by signal"));
        }
        const std::uint32_t slice_ms =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(100ULL, target_us - waited_us));
        ctx.clock->sleep_ms(slice_ms);
        waited_us += static_cast<std::uint64_t>(slice_ms) * 1000ULL;
    }
    state.last_data_us = ctx.clock->now_us();
    return {};
}

// 隐藏选项（Gate 3 C2）：首批 order=1 数据已到达且尚未执行过停读注入时为真。
[[nodiscard]] bool should_host_stall(const RuntimeContext& ctx,
                                     const StreamLoopState& state) noexcept {
    return (state.host_stall_ms != 0U) && !state.stall_done &&
           (ctx.sink->written_bytes(ctx.config->enabled_channels.at(0U)) != 0U);
}

// 每步读取后的收尾：错误传播 + 隐藏停读注入。返回 unexpected 时终止采集。
[[nodiscard]] std::expected<void, CaptureError>
finish_stream_step(const RuntimeContext& ctx, StreamLoopState& state) noexcept {
    if (state.has_error) {
        return std::unexpected(state.error);
    }
    if (should_host_stall(ctx, state)) {
        return host_stall_once(ctx, state);
    }
    return {};
}

[[nodiscard]] std::expected<AcquisitionOutcome, CaptureError>
run_stream_loop(const RuntimeContext& ctx) noexcept {
    StreamLoopState state{};
    state.start_us = ctx.clock->now_us();
    state.last_data_us = state.start_us;
    state.total_timeout_us = compute_stream_total_timeout_us(
        ctx.config->samples, ctx.config->sample_rate_hz, ctx.config->timeout_ms);
    state.host_stall_ms = ctx.config->stream_host_stall_ms;

    const auto on_frame = [&](proto::UpstreamFrame frame) noexcept -> bool {
        return handle_stream_frame(ctx, state, frame);
    };

    for (std::uint64_t iter = 0U; iter < k_max_acq_reads && !state.completed; ++iter) {
        if (core::interrupt_requested()) {
            return std::unexpected(
                make_error(cli::ErrorCode::interrupted, "capture interrupted by signal"));
        }
        const auto timeout_ok = check_stream_timeouts(state, ctx.clock->now_us());
        if (!timeout_ok.has_value()) {
            return std::unexpected(timeout_ok.error());
        }
        const auto step_res = read_and_dispatch(
            ctx, k_async_step_timeout_ms, "USB read failed during stream capture", on_frame);
        if (!step_res.has_value()) {
            return std::unexpected(step_res.error());
        }
        const auto finish = finish_stream_step(ctx, state);
        if (!finish.has_value()) {
            return std::unexpected(finish.error());
        }
    }

    if (!state.completed) {
        return std::unexpected(
            make_error(cli::ErrorCode::usb_io, "stream read iteration limit reached"));
    }
    return AcquisitionOutcome{.overflow = false};
}

[[nodiscard]] std::expected<AcquisitionOutcome, CaptureError>
run_sealed_hot_path(const RuntimeContext& ctx, bool& needs_stop_cleanup) noexcept {
    // 契约 C4 & REQ-ARCH-06：[CONFIGURE] 至 [READOUT]/[STREAMING] 全程封印堆分配
    const core::SealGuard seal;

    if (core::interrupt_requested()) {
        return std::unexpected(
            make_error(cli::ErrorCode::interrupted, "capture interrupted before configure"));
    }
    needs_stop_cleanup = true;
    const auto send_cfg = send_fpga_cmd(ctx, proto::k_fpga_op_config, ctx.config->config_payload);
    if (!send_cfg.has_value()) {
        return std::unexpected(send_cfg.error());
    }
    ctx.clock->sleep_ms(proto::k_config_settle_ms);

    if (core::interrupt_requested()) {
        return std::unexpected(
            make_error(cli::ErrorCode::interrupted, "capture interrupted during settle wait"));
    }
    const auto send_trig =
        send_fpga_cmd(ctx, proto::k_fpga_op_trigger, ctx.config->trigger_payload);
    if (!send_trig.has_value()) {
        return std::unexpected(send_trig.error());
    }

    ctx.parser->reset();
    if (ctx.config->mode == proto::CaptureMode::buffer) {
        return run_buffer_loop(ctx);
    }
    return run_stream_loop(ctx);
}

// 握手并启动异步传输池与事件线程（会分配内存，必须在 SealGuard 之前）；失败时关闭传输层。
[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
handshake_and_prepare(const RuntimeContext& ctx) noexcept {
    auto device_id = perform_handshake(ctx);
    if (device_id.has_value()) {
        // REQ-HAL-03：Buffer ≥ 16、Stream ≥ 32 个 16 KiB 异步传输。
        const std::size_t pool_transfers = (ctx.config->mode == proto::CaptureMode::stream)
                                               ? hal::k_pool_transfer_count_stream
                                               : hal::k_pool_transfer_count_buffer;
        const auto acq_start = ctx.transport->begin_acquisition(pool_transfers);
        if (!acq_start.has_value()) {
            device_id = std::unexpected(map_hal_error(acq_start.error(), *ctx.transport,
                                                      "failed to start USB transfer pool"));
        }
    }
    if (!device_id.has_value()) {
        const bool closed_ok = ctx.transport->close().has_value();
        static_cast<void>(closed_ok);
    }
    return device_id;
}

[[nodiscard]] bool is_stop_ack_frame(proto::UpstreamFrame frame) noexcept {
    if (frame.order != proto::k_order_ack) {
        return false;
    }
    const auto ack = proto::decode_order4_ack(frame.payload);
    return ack.has_value() && ack->opcode == proto::k_fpga_op_stop;
}

void wait_for_stop_ack(const RuntimeContext& ctx) noexcept {
    ctx.parser->reset();
    bool stop_acked = false;
    const auto on_ack = [&](proto::UpstreamFrame frame) noexcept -> bool {
        if (is_stop_ack_frame(frame)) {
            stop_acked = true;
            return false;
        }
        return true;
    };

    const std::uint64_t ack_start_us = ctx.clock->now_us();
    for (std::size_t attempt = 0U; attempt < k_max_drain_reads && !stop_acked; ++attempt) {
        const std::uint64_t elapsed = ctx.clock->now_us() - ack_start_us;
        if (elapsed >= k_stop_ack_timeout_us) {
            break;
        }
        const std::uint64_t rem_ms = ((k_stop_ack_timeout_us - elapsed) + 999ULL) / 1000ULL;
        const auto step_ms = static_cast<std::uint32_t>(
            std::clamp<std::uint64_t>(rem_ms, 1ULL, k_sync_read_timeout_ms));
        const auto read_res = ctx.transport->read(ctx.io_buffers->rx_wire, step_ms);
        if (!read_res.has_value()) {
            if (read_res.error() != hal::HalError::timeout) {
                break;
            }
            continue;
        }
        if (!feed_in_transfer(ctx, *read_res, on_ack).has_value()) {
            break;
        }
    }
}

void perform_stop_cleanup(const RuntimeContext& ctx) noexcept {
    // REQ-HAL-01 / 契约 C6：发 0x15 -> 等 order=4 [0x15]（<=200ms）-> cancel_all -> 有界排空（总时长 <=3s）
    // 清理流程不发 0x87 0 或 0x18。
    const std::uint64_t cleanup_start_us = ctx.clock->now_us();
    const auto stop_cmd_res = send_fpga_cmd(ctx, proto::k_fpga_op_stop, {});
    if (stop_cmd_res.has_value()) {
        wait_for_stop_ack(ctx);
    }

    ctx.transport->cancel_all();
    for (std::size_t iter = 0U; iter < k_max_drain_reads; ++iter) {
        if ((ctx.clock->now_us() - cleanup_start_us) >= k_cleanup_max_us) {
            break;
        }
        const auto read_res = ctx.transport->read(ctx.io_buffers->rx_wire, k_sync_read_timeout_ms);
        if (!read_res.has_value() || *read_res == 0U) {
            break;
        }
    }
}

// auto：总点数超过不开 RLE 的上限，或每通道深度超过 62.5M 时自动开启 RLE。
[[nodiscard]] bool resolve_buffer_rle(RleMode mode, std::uint64_t samples,
                                      std::uint64_t total_points) noexcept {
    if (mode != RleMode::auto_select) {
        return mode == RleMode::on;
    }
    return (total_points > proto::k_buffer_max_depth_no_rle) ||
           (samples > proto::k_buffer_max_samples_no_rle);
}

// 隐藏注入选项（Gate 3 C2，SPEC §5.2/§7.2）仅限 Stream 模式；Buffer 模式下传入一律退出 2。
[[nodiscard]] std::expected<void, CaptureError>
validate_stream_only_options(const CaptureRequest& request) noexcept {
    if (request.stream_bandwidth_oversubscribe) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args,
                       "bandwidth oversubscribe is only available with --mode stream"));
    }
    if (request.stream_host_stall_ms != 0U) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args,
                       "host stall injection is only available with --mode stream"));
    }
    return {};
}

[[nodiscard]] std::expected<void, CaptureError>
validate_mode_and_depth(const CaptureRequest& request, std::uint8_t enabled_count,
                        bool& resolved_rle) noexcept {
    if (request.mode == proto::CaptureMode::stream) {
        if (request.rle_mode == RleMode::on) {
            return std::unexpected(
                make_error(cli::ErrorCode::invalid_args, "RLE is not supported in stream mode"));
        }
        if (!request.immediate_trigger || request.trigger_term_count > 0U) {
            return std::unexpected(make_error(cli::ErrorCode::unsupported_trigger,
                                              "stream mode only supports --trigger none"));
        }
        if (request.pre_trigger_specified) {
            return std::unexpected(make_error(cli::ErrorCode::invalid_args,
                                              "--pre-trigger is not allowed in stream mode"));
        }
        resolved_rle = false;
        return {};
    }
    const auto stream_only = validate_stream_only_options(request);
    if (!stream_only.has_value()) {
        return std::unexpected(stream_only.error());
    }

    if (request.pre_trigger_pct < k_min_pre_trigger_pct ||
        request.pre_trigger_pct > k_max_pre_trigger_pct) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args, "--pre-trigger must be within 1..90"));
    }

    const std::uint64_t total_points =
        request.samples * static_cast<std::uint64_t>(enabled_count);
    resolved_rle = resolve_buffer_rle(request.rle_mode, request.samples, total_points);

    const std::uint64_t max_points =
        resolved_rle ? proto::k_buffer_max_depth_rle : proto::k_buffer_max_depth_no_rle;
    if (total_points > max_points) {
        return std::unexpected(make_error(
            cli::ErrorCode::invalid_args, "samples * enabled_channels exceeds buffer depth limit"));
    }
    // 设备缓存按 16 通道均分，与启用通道数无关（DL16_PROTOCOL.md §12，超出时设备拒绝 0x12）。
    if (!resolved_rle && request.samples > proto::k_buffer_max_samples_no_rle) {
        return std::unexpected(make_error(cli::ErrorCode::invalid_args,
                                          "--samples exceeds 62.5M per channel without RLE",
                                          "reduce --samples or use --rle on|auto"));
    }
    return {};
}

[[nodiscard]] std::expected<void, CaptureError>
encode_and_check_budgets(const CaptureRequest& request, ValidatedCaptureConfig& out) noexcept {
    const auto rate_info =
        proto::lookup_sample_rate(request.sample_rate_hz, request.mode, out.enabled_channel_count,
                                  request.stream_bandwidth_oversubscribe);
    if (!rate_info.has_value()) {
        CaptureError err = make_error(cli::ErrorCode::unsupported_rate,
                                      "sample rate not supported for mode/channels");
        format_rate_hint(request.mode, out.enabled_channel_count, err);
        return std::unexpected(err);
    }
    out.period_ns = rate_info->period_ns;

    const auto cfg = proto::encode_config_payload(proto::CaptureConfigParams{
        .mode = request.mode,
        .rle_enabled = out.rle_enabled,
        .threshold_uv = request.threshold_uv,
        .sample_rate_hz = request.sample_rate_hz,
        .depth = request.samples,
        .pre_trigger_pct = request.pre_trigger_pct,
        .enabled_channel_count = out.enabled_channel_count,
        .allow_oversubscribed_bandwidth = request.stream_bandwidth_oversubscribe,
    });
    if (!cfg.has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::invalid_args,
                                          "threshold or capture config parameters out of range"));
    }
    out.config_payload = cfg->payload;
    out.actual_threshold_uv = cfg->actual_threshold_uv;
    out.actual_threshold_v = cfg->actual_threshold_v;
    out.pre_trigger_depth = cfg->pre_trigger_depth;
    out.stream_host_stall_ms = request.stream_host_stall_ms;

    const auto trig_span =
        std::span<const proto::TriggerTerm>{request.trigger_terms}.first(request.trigger_term_count);
    const auto trig = proto::encode_trigger_payload(request.enabled_channel_mask, trig_span,
                                                    request.immediate_trigger);
    if (!trig.has_value()) {
        return std::unexpected(
            make_error(cli::ErrorCode::unsupported_trigger, "unsupported trigger combination"));
    }
    out.trigger_payload = *trig;

    const auto budget = compute_memory_budget(request.samples, out.enabled_channel_count, request.mode);
    if (!budget.has_value()) {
        return std::unexpected(
            make_error(budget.error(), "capture budget calculation overflowed or invalid"));
    }
    if (budget->disk_bytes > request.max_bytes || budget->capture_memory_bytes > request.max_bytes) {
        return std::unexpected(make_error(cli::ErrorCode::exceeds_max_bytes,
                                          "capture disk or memory budget exceeds --max-bytes"));
    }
    out.budget = *budget;
    return {};
}

[[nodiscard]] CaptureResult build_capture_result(const ValidatedCaptureConfig& config,
                                                 const DeviceIdentity& device_id,
                                                 const proto::ChannelDataSink& sink,
                                                 const AcquisitionOutcome& outcome,
                                                 std::uint64_t elapsed_ms) noexcept {
    CaptureResult result{};
    result.device = device_id;
    result.captured_samples = sink.captured_samples(config.samples);
    if (config.mode == proto::CaptureMode::buffer) {
        result.triggered = !config.immediate_trigger;
        result.trigger_sample_index = result.triggered ? config.pre_trigger_depth : 0ULL;
        result.overflow = outcome.overflow;
        result.rle_enabled = config.rle_enabled;
    } else {
        result.triggered = false;
        result.trigger_sample_index = 0ULL;
        result.overflow = false;
        result.rle_enabled = false;
    }
    result.elapsed_ms = elapsed_ms;
    result.actual_threshold_v = config.actual_threshold_v;
    return result;
}

[[nodiscard]] std::expected<void, CaptureError>
finalize_output_files(const ValidatedCaptureConfig& config, const proto::ChannelDataSink& sink,
                      std::span<std::uint16_t> chunk_buffer, CaptureResult& result) noexcept {
    if (config.output_bin_path.empty()) {
        return {};
    }

    const storage::CaptureMetaParams meta{
        .sample_rate_hz = config.sample_rate_hz,
        .captured_samples = result.captured_samples,
        .trigger_sample_index = result.trigger_sample_index,
        .triggered = result.triggered,
        // SPEC §4.5/§6：--trigger 非 none（等待硬件触发）时落盘 trigger_source=hardware。
        .hardware_trigger = !config.immediate_trigger,
        .enabled_channels = config.enabled_channels_span(),
        .threshold_v = static_cast<double>(config.threshold_uv) /
                       static_cast<double>(proto::k_decimal_micro_scale),
        .actual_threshold_v = config.actual_threshold_v,
        .mode = config.mode,
        .rle_enabled = result.rle_enabled,
        .overflow = result.overflow,
        .device =
            storage::DeviceMetadataView{
                .model = result.device.model_view(),
                .level = result.device.level,
                .mcu_fw = result.device.mcu_fw_view(),
                .fpga_fw = result.device.fpga_fw_view(),
                .usb = result.device.usb_speed_view(),
                .usb_path = result.device.usb_path_view(),
            },
        .timestamp_utc = config.timestamp_utc,
        .atk_cli_version = config.atk_cli_version,
    };

    const auto streams = sink.all_channel_streams();
    const auto write_res =
        storage::write_capture_files(config.output_bin_path, streams, meta, chunk_buffer);
    if (!write_res.has_value()) {
        if (write_res.error() == storage::StorageError::interrupted) {
            return std::unexpected(
                make_error(cli::ErrorCode::interrupted, "capture interrupted while writing output"));
        }
        return std::unexpected(
            make_error(cli::ErrorCode::io_write, "failed to write capture output files"));
    }
    result.bin_sha256_hex = write_res->bin_sha256_hex;
    result.files_written = true;
    return {};
}

} // namespace

std::expected<MemoryBudget, cli::ErrorCode>
compute_memory_budget(std::uint64_t samples, std::uint8_t enabled_channel_count,
                      proto::CaptureMode mode) noexcept {
    if (enabled_channel_count == 0U || enabled_channel_count > proto::k_channel_count) {
        return std::unexpected(cli::ErrorCode::invalid_args);
    }
    constexpr std::uint64_t k_u64_max = std::numeric_limits<std::uint64_t>::max();
    if (samples > (k_u64_max / 2ULL)) {
        return std::unexpected(cli::ErrorCode::exceeds_max_bytes);
    }

    const std::uint64_t disk_bytes = samples * 2ULL;
    const std::uint64_t per_channel_bytes = (samples == 0ULL) ? 0ULL : ((samples + 14ULL) / 8ULL);
    if (per_channel_bytes > (k_u64_max / static_cast<std::uint64_t>(enabled_channel_count))) {
        return std::unexpected(cli::ErrorCode::exceeds_max_bytes);
    }
    const std::uint64_t channel_bytes =
        per_channel_bytes * static_cast<std::uint64_t>(enabled_channel_count);

    const std::uint64_t pool_bytes = (mode == proto::CaptureMode::buffer)
                                         ? k_transfer_pool_bytes_buffer
                                         : k_transfer_pool_bytes_stream;
    const std::uint64_t fixed_overhead = pool_bytes + k_residual_overhead_bytes +
                                         k_rle_expansion_overhead_bytes +
                                         k_transpose_chunk_overhead_bytes;
    if (channel_bytes > (k_u64_max - fixed_overhead)) {
        return std::unexpected(cli::ErrorCode::exceeds_max_bytes);
    }

    return MemoryBudget{
        .disk_bytes = disk_bytes,
        .channel_buffer_bytes = channel_bytes,
        .fixed_overhead_bytes = fixed_overhead,
        .capture_memory_bytes = channel_bytes + fixed_overhead,
    };
}

std::uint64_t compute_stream_total_timeout_us(std::uint64_t samples, std::uint64_t rate_hz,
                                              std::uint32_t timeout_ms) noexcept {
    const std::uint64_t floor_us = static_cast<std::uint64_t>(timeout_ms) * 1000ULL;
    if (rate_hz == 0ULL) {
        return floor_us;
    }
    const std::uint64_t whole_s = samples / rate_hz;
    const std::uint64_t rem_samples = samples % rate_hz;
    const std::uint64_t rem_us = ((rem_samples * 1'000'000ULL) + (rate_hz - 1ULL)) / rate_hz;
    const std::uint64_t duration_plus_gap =
        (whole_s * 1'000'000ULL) + rem_us + k_stream_gap_timeout_us;
    return std::max(floor_us, duration_plus_gap);
}

std::expected<ValidatedCaptureConfig, CaptureError>
validate_capture_request(const CaptureRequest& request) noexcept {
    if (request.enabled_channel_mask == 0U) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args, "at least one channel must be enabled"));
    }
    if (request.samples < k_min_samples || request.samples > proto::k_u40_max) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args, "--samples must be >= 100 and fit in u40"));
    }
    if (request.timeout_ms == 0U || request.max_bytes == 0ULL) {
        return std::unexpected(
            make_error(cli::ErrorCode::invalid_args, "--timeout-ms and --max-bytes must be > 0"));
    }
    if (request.trigger_term_count > request.trigger_terms.size()) {
        return std::unexpected(
            make_error(cli::ErrorCode::unsupported_trigger, "too many trigger terms"));
    }

    ValidatedCaptureConfig out{};
    out.mode = request.mode;
    out.immediate_trigger = request.immediate_trigger;
    out.sample_rate_hz = request.sample_rate_hz;
    out.samples = request.samples;
    out.pre_trigger_pct = request.pre_trigger_pct;
    out.enabled_channel_mask = request.enabled_channel_mask;
    out.threshold_uv = request.threshold_uv;
    out.timeout_ms = request.timeout_ms;
    out.max_bytes = request.max_bytes;
    out.output_bin_path = request.output_bin_path;
    out.atk_cli_version = request.atk_cli_version;
    out.timestamp_utc = request.timestamp_utc;

    for (std::uint8_t ch_idx = 0U; ch_idx < proto::k_channel_count; ++ch_idx) {
        if ((request.enabled_channel_mask & static_cast<std::uint16_t>(1U << ch_idx)) != 0U) {
            out.enabled_channels.at(out.enabled_channel_count) = ch_idx;
            ++out.enabled_channel_count;
        }
    }

    const auto mode_res = validate_mode_and_depth(request, out.enabled_channel_count, out.rle_enabled);
    if (!mode_res.has_value()) {
        return std::unexpected(mode_res.error());
    }
    const auto enc_res = encode_and_check_budgets(request, out);
    if (!enc_res.has_value()) {
        return std::unexpected(enc_res.error());
    }
    return out;
}

std::expected<CaptureResult, CaptureError>
run_capture(const CaptureRequest& request, hal::Transport& transport, hal::Clock& clock) noexcept {
    // 1. [VALIDATE] 预校验（不触碰设备）
    const auto validated = validate_capture_request(request);
    if (!validated.has_value()) {
        return std::unexpected(validated.error());
    }
    const ValidatedCaptureConfig& config = *validated;

    // 2. 预分配全部采集缓冲区（在 SealGuard 之外）
    CaptureBuffers buffers{};
    proto::ChannelDataSink sink{};
    buffers.allocate(config, sink);
    proto::FrameParser parser{buffers.link.parser_work};

    // 3. [OPEN] 打开传输层并完成设备握手
    const auto open_res = transport.open();
    if (!open_res.has_value()) {
        return std::unexpected(
            map_hal_error(open_res.error(), transport, "failed to open transport"));
    }

    RuntimeContext runtime{};
    runtime.transport = &transport;
    runtime.clock = &clock;
    runtime.io_buffers = &buffers.link;
    runtime.parser = &parser;
    runtime.config = &config;
    runtime.buffers = &buffers;
    runtime.sink = &sink;
    const RuntimeContext& ctx = runtime;

    const auto device_id = handshake_and_prepare(ctx);
    if (!device_id.has_value()) {
        return std::unexpected(device_id.error());
    }

    // 4. 热路径（SealGuard 包裹 [CONFIGURE]..[READOUT]/[STREAMING]）
    const std::uint64_t capture_start_us = clock.now_us();
    bool needs_stop_cleanup = false;
    const auto acq_res = run_sealed_hot_path(ctx, needs_stop_cleanup);

    // 5. 离开 SealGuard 后统一执行 ABORT_AND_FLUSH 清理并关闭传输层
    if (needs_stop_cleanup) {
        perform_stop_cleanup(ctx);
    }
    const auto close_res = transport.close();

    if (!acq_res.has_value()) {
        return std::unexpected(acq_res.error());
    }
    if (!close_res.has_value()) {
        return std::unexpected(
            map_hal_error(close_res.error(), transport, "transport close check failed"));
    }
    if (core::interrupt_requested()) {
        return std::unexpected(
            make_error(cli::ErrorCode::interrupted, "capture interrupted before finalize"));
    }

    // 6. [FINALIZE] 汇总结果并流式分块转置 + SHA-256 + 原子落盘
    const std::uint64_t elapsed_ms = (clock.now_us() - capture_start_us) / 1000ULL;
    CaptureResult result = build_capture_result(config, *device_id, sink, *acq_res, elapsed_ms);
    const auto finalize_res = finalize_output_files(config, sink, buffers.transpose_chunk, result);
    if (!finalize_res.has_value()) {
        return std::unexpected(finalize_res.error());
    }
    return result;
}

} // namespace atk::capture
