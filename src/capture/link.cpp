#include "capture/link.hpp"

#include "capture/capture.hpp"
#include "cli/exit_code.hpp"
#include "hal/transport.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"
#include "proto/frame_parser.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <system_error>

namespace atk::capture::detail {

[[nodiscard]] CaptureError make_error(cli::ErrorCode code, std::string_view message,
                                      std::string_view hint) noexcept {
    CaptureError err{};
    err.code = code;
    err.message_len = copy_text(err.message, message);
    const std::string_view eff_hint = hint.empty() ? cli::default_error_hint(code) : hint;
    err.hint_len = copy_text(err.hint, eff_hint);
    return err;
}

[[nodiscard]] CaptureError map_hal_error(hal::HalError err, const hal::Transport& transport,
                                         std::string_view fallback_msg) noexcept {
    const std::string_view detail = transport.last_error_detail();
    const std::string_view msg = detail.empty() ? fallback_msg : detail;
    switch (err) {
    case hal::HalError::no_device:
        return make_error(cli::ErrorCode::no_device, msg);
    case hal::HalError::device_busy:
        return make_error(cli::ErrorCode::device_busy, msg);
    case hal::HalError::access_denied:
        return make_error(cli::ErrorCode::access_denied, msg);
    case hal::HalError::replay_parse_error:
        return make_error(cli::ErrorCode::invalid_args, msg);
    case hal::HalError::replay_mismatch:
        return make_error(cli::ErrorCode::usb_io,
                          detail.empty() ? "replay mismatch on transport" : detail);
    case hal::HalError::timeout:
    case hal::HalError::io_error:
    case hal::HalError::not_open:
    case hal::HalError::buffer_too_small:
        return make_error(cli::ErrorCode::usb_io, msg);
    }
    return make_error(cli::ErrorCode::internal, msg);
}

[[nodiscard]] std::size_t format_dotted_version(std::uint8_t major_ver, std::uint8_t minor_ver,
                                                std::span<char> out) noexcept {
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto* begin = out.data();
    auto* end = out.data() + out.size();
    const auto first = std::to_chars(begin, end, static_cast<unsigned>(major_ver));
    if (first.ec != std::errc{} || first.ptr >= end) {
        return 0U;
    }
    *first.ptr = '.';
    const auto second = std::to_chars(first.ptr + 1, end, static_cast<unsigned>(minor_ver));
    if (second.ec != std::errc{}) {
        return 0U;
    }
    return static_cast<std::size_t>(second.ptr - begin);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

void LinkBuffers::allocate() noexcept {
    rx_wire.resize(proto::k_async_transfer_size);
    rx_deinterleaved.resize(proto::k_async_transfer_size);
    parser_work.resize(proto::FrameParser::k_required_buffer_size);
}

[[nodiscard]] std::expected<void, CaptureError>
send_mcu_cmd(const LinkIo& ctx, std::uint8_t opcode, std::span<const std::uint8_t> args) noexcept {
    const auto build_res = proto::build_mcu_frame(opcode, args, ctx.io_buffers->tx_mcu);
    if (!build_res.has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::internal, "failed to build MCU frame"));
    }
    const auto write_res = ctx.transport->write(ctx.io_buffers->tx_mcu, k_cmd_timeout_ms);
    if (!write_res.has_value()) {
        return std::unexpected(
            map_hal_error(write_res.error(), *ctx.transport, "failed to write MCU command"));
    }
    return {};
}

[[nodiscard]] std::expected<void, CaptureError>
send_fpga_cmd(const LinkIo& ctx, std::uint8_t opcode,
              std::span<const std::uint8_t> payload) noexcept {
    const auto build_res = proto::build_fpga_wire_frame(opcode, payload, ctx.io_buffers->tx_fpga);
    if (!build_res.has_value()) {
        return std::unexpected(make_error(cli::ErrorCode::internal, "failed to build FPGA frame"));
    }
    const auto write_res = ctx.transport->write(ctx.io_buffers->tx_fpga, k_cmd_timeout_ms);
    if (!write_res.has_value()) {
        return std::unexpected(
            map_hal_error(write_res.error(), *ctx.transport, "failed to write FPGA command"));
    }
    return {};
}

namespace {

// 发 0x87 <state> 并排空其 512 字节 MCU 应答。
[[nodiscard]] std::expected<void, CaptureError> set_reset_state(const LinkIo& ctx,
                                                                std::uint8_t state) noexcept {
    const std::array<std::uint8_t, 1U> state_arg = {state};
    const auto send_res = send_mcu_cmd(ctx, proto::k_mcu_op_reset_state, state_arg);
    if (!send_res.has_value()) {
        return send_res;
    }
    const auto drain_res = ctx.transport->drain(k_sync_read_timeout_ms, k_max_drain_reads);
    if (!drain_res.has_value()) {
        return std::unexpected(
            map_hal_error(drain_res.error(), *ctx.transport, "failed to drain after 0x87"));
    }
    return {};
}

[[nodiscard]] std::expected<proto::McuVersionReply, CaptureError>
handshake_mcu(const LinkIo& ctx) noexcept {
    const auto send_ver = send_mcu_cmd(ctx, proto::k_mcu_op_version, {});
    if (!send_ver.has_value()) {
        return std::unexpected(send_ver.error());
    }

    // MCU 应答是 512 字节满包：按帧长读取，避免同步读等到超时（DL16_PROTOCOL.md §5.1）。
    const auto mcu_rx =
        std::span<std::uint8_t>{ctx.io_buffers->rx_wire}.first(proto::k_mcu_frame_size);
    const auto read_res = ctx.transport->read(mcu_rx, k_sync_read_timeout_ms);
    if (!read_res.has_value()) {
        return std::unexpected(
            map_hal_error(read_res.error(), *ctx.transport, "failed to read MCU version reply"));
    }
    const auto reply_span = std::span<const std::uint8_t>{ctx.io_buffers->rx_wire}.first(*read_res);
    if (proto::is_mcu_bootloader_heuristic_packet(reply_span)) {
        return std::unexpected(make_error(cli::ErrorCode::no_device,
                                          "device appears to be in bootloader recovery state",
                                          "recover firmware with official ATK-Logic GUI"));
    }
    const auto mcu_ver = proto::decode_mcu_version_reply(reply_span);
    if (!mcu_ver.has_value() || mcu_ver->is_bootloader() || !mcu_ver->is_normal_app()) {
        return std::unexpected(make_error(cli::ErrorCode::no_device,
                                          "device MCU not in normal APP mode (or 0x62 bootloader)",
                                          "recover firmware with official ATK-Logic GUI"));
    }

    // 上游连接时序第 3 步（DL16_PROTOCOL.md §5.3、§12）：0x87 0 → 0x87 1 让 FPGA 经历一次唤醒，
    // 否则已唤醒的 FPGA 不回应 0x10。实测该休眠/唤醒不影响 PWM 输出（V6）。
    for (const std::uint8_t state : {proto::k_mcu_reset_dormant, proto::k_mcu_reset_active}) {
        const auto set_res = set_reset_state(ctx, state);
        if (!set_res.has_value()) {
            return std::unexpected(set_res.error());
        }
    }
    return *mcu_ver;
}

[[nodiscard]] std::expected<proto::DeviceInfoReply, CaptureError>
validate_fpga_device_info(const proto::DeviceInfoReply& info) noexcept {
    if (info.fpga_status != proto::k_fpga_status_ok ||
        info.fpga_version < proto::k_fpga_min_version) {
        return std::unexpected(make_error(cli::ErrorCode::no_device,
                                          "FPGA status abnormal or version below 115",
                                          "update/recover firmware with official ATK-Logic GUI"));
    }
    if (!info.is_supported_dl16()) {
        return std::unexpected(
            make_error(cli::ErrorCode::unknown_model, "device model does not match ATK-DL16"));
    }
    return info;
}

[[nodiscard]] std::expected<proto::DeviceInfoReply, CaptureError>
handshake_fpga_info(const LinkIo& ctx) noexcept {
    const auto send_info = send_fpga_cmd(ctx, proto::k_fpga_op_device_info, {});
    if (!send_info.has_value()) {
        return std::unexpected(send_info.error());
    }

    ctx.parser->reset();
    bool got_order2 = false;
    bool decode_failed = false;
    proto::DeviceInfoReply info{};

    const auto on_frame = [&](proto::UpstreamFrame frame) noexcept -> bool {
        if (frame.order != proto::k_order_device_info) {
            return true;
        }
        const auto decoded = proto::decode_order2_device_info(frame.payload);
        if (!decoded.has_value()) {
            decode_failed = true;
            return false;
        }
        info = *decoded;
        got_order2 = true;
        return false;
    };

    for (std::size_t attempt = 0U; attempt < k_max_handshake_reads && !got_order2; ++attempt) {
        const auto step_res =
            read_and_dispatch(ctx, k_sync_read_timeout_ms, "failed to read FPGA device info",
                              on_frame, proto::k_fpga_block_size);
        if (!step_res.has_value()) {
            return std::unexpected(step_res.error());
        }
        if (decode_failed) {
            return std::unexpected(
                make_error(cli::ErrorCode::no_device, "malformed order=2 frame"));
        }
    }

    ctx.parser->reset();
    if (!got_order2) {
        return std::unexpected(
            make_error(cli::ErrorCode::no_device, "FPGA did not answer 0x10 after wake-up"));
    }
    // 设备会把 order=2 重复发送约 0.5 MB（约 65 ms 内结束），读掉以免干扰后续指令。
    const auto drain_res = ctx.transport->drain(k_sync_read_timeout_ms, k_max_drain_reads);
    if (!drain_res.has_value()) {
        return std::unexpected(
            map_hal_error(drain_res.error(), *ctx.transport, "failed to drain after order=2"));
    }
    return validate_fpga_device_info(info);
}

} // namespace

[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
perform_handshake(const LinkIo& ctx) noexcept {
    // 上游连接时序第 2 步（DL16_PROTOCOL.md §5.3）：先排空 IN 端点中前一进程残留的数据，
    // 否则 0x81 应答前可能先读到旧的 FPGA 数据块。
    const auto pre_drain = ctx.transport->drain(k_sync_read_timeout_ms, k_max_drain_reads);
    if (!pre_drain.has_value()) {
        return std::unexpected(
            map_hal_error(pre_drain.error(), *ctx.transport, "failed to drain before 0x81"));
    }
    const auto mcu_ver = handshake_mcu(ctx);
    if (!mcu_ver.has_value()) {
        return std::unexpected(mcu_ver.error());
    }
    const auto fpga_info = handshake_fpga_info(ctx);
    if (!fpga_info.has_value()) {
        return std::unexpected(fpga_info.error());
    }

    DeviceIdentity id{};
    id.model_len = copy_text(id.model, fpga_info->model_view());
    id.level = mcu_ver->level;
    id.mcu_fw_len = format_dotted_version(mcu_ver->ver_hi, mcu_ver->ver_lo, id.mcu_fw);
    id.fpga_fw_len =
        format_dotted_version(fpga_info->fpga_ver_hi, fpga_info->fpga_ver_lo, id.fpga_fw);
    const std::string_view speed_text =
        (fpga_info->usb_speed_code == proto::k_usb_speed_3_0) ? "3.0" : "2.0";
    id.usb_speed_len = copy_text(id.usb_speed, speed_text);
    id.usb_path_len = copy_text(id.usb_path, ctx.transport->device_usb_path());
    return id;
}

} // namespace atk::capture::detail
