// ============================================================================
// Gate 3 C2 硬件 Stream 溢出判定探针（独立可执行目标，不注册 CTest）
//
// 目的：在不经过 atk-cli 任何主机侧守卫（2 s 空窗守卫、Stream 总时长守卫）的
// 前提下，直接观测设备在 Stream 采集 + 主机长时间停读 IN 端点后是否上报
// order=6 payload[2]==1（上游"采集的数据超出硬件容量上限"，
// reference/atk-logic/pv/thread/thread_work.cpp:L338-L343, L563）。
//
// 时序（DL16_PROTOCOL.md §7.6）：握手 → begin_acquisition(Stream 池 32×16 KiB)
// → 0x11（byte0=0x00 Stream）→ 30 ms → 0x12（立即采集）→ 持续读 order=1 并按
// 通道计数 → 收到首批数据后按 --stall-ms 停读一次（期间不调用 read，池内
// 32 个 URB 用尽后设备被 NAK 反压）→ 恢复读至完成/超时 → 记录全部
// order=4/5/6 帧（含载荷字节，前 k_frame_log_limit 帧逐帧打印，其余按 order
// 计数并在结束时报总数与末帧载荷）→ 0x15 → 等应答 → cancel_all → 有界排空
// （REQ-HAL-01；不发 0x87 0、不发 0x18）。
//
// 用法：
//   hil_stream_overflow_probe [--rate <hz>] [--samples <n>] [--mask <mask>]
//       [--stall-ms <ms>] [--stall-after-bytes <n>] [--max-seconds <s>]
//       [--threshold <V>] [--config <hex13>] [--device <usb-path>]
//
// 安全（SPEC REQ-PROTO-07）：
// - 主动下发的每条指令组帧前必须通过 opcode 白名单（is_opcode_allowed，
//   仅放行 0x10 / 0x11 / 0x12 / 0x15 / 0x17 / 0x81 / 0x87）；
// - 握手复用 src/capture/link，仅使用白名单内的 0x81 / 0x87 / 0x10；
//   本文件不含任何禁用指令码字面量。
// ============================================================================

#include "capture/link.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/usb_transport.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame.hpp"
#include "proto/frame_parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace atk::hil {
namespace {

namespace capture = ::atk::capture;
namespace cli = ::atk::cli;
namespace core = ::atk::core;
namespace hal = ::atk::hal;
namespace proto = ::atk::proto;

using capture::CaptureError;
using capture::DeviceIdentity;
using capture::detail::LinkIo;
using hal::SteadyClock;
using hal::UsbTransport;

constexpr std::uint32_t k_step_read_ms = 500U;             // 单次读步进超时（同 [STREAMING]）
constexpr std::uint64_t k_stop_ack_max_us = 200'000ULL;    // REQ-HAL-01（0x15 应答上限）
constexpr std::size_t k_max_drain_reads = 1000U;           // REQ-HAL-01
constexpr std::uint64_t k_max_loop_iterations = 10'000'000ULL; // 读循环绝对上限
constexpr std::size_t k_frame_log_limit = 128U;            // order=4/5/6 逐帧打印上限
constexpr std::uint32_t k_stall_slice_ms = 100U;           // 停读期间的睡眠分片

struct ProbeOptions {
    std::uint64_t rate_hz{100'000'000ULL};
    std::uint64_t samples{500'000'000ULL};
    std::uint16_t channel_mask{0xFFFFU};
    std::uint64_t stall_ms{0ULL};
    std::uint64_t stall_after_bytes{65'536ULL};
    std::uint64_t max_seconds{900ULL};
    std::int64_t threshold_uv{1'600'000};
    std::string config_hex;
    std::string device_path;
};

struct ProbeState {
    std::uint64_t t0_us{0ULL};
    std::array<std::uint64_t, proto::k_channel_count> order1_bytes{};
    std::uint64_t total_order1_bytes{0ULL};
    std::uint64_t total_in_bytes{0ULL}; // 含帧头/帧尾/CRC 的 IN 端点原始字节
    std::array<std::uint64_t, 7U> order_counts{}; // 0..6 号 order 帧计数
    std::array<std::vector<std::uint8_t>, 7U> last_payload{}; // 各 order 末帧载荷
    std::size_t ctl_log_count{0U};                            // 已逐帧打印的 order=4/5/6 帧数
    bool overflow_seen{false};
    bool completed_samples{false};
    bool order6_seen{false};
    bool deadline_reached{false};
    bool stall_done{false};
    bool has_error{false};
    CaptureError error{};
};

// --- 下行指令码白名单（SPEC REQ-PROTO-07）---
[[nodiscard]] bool is_opcode_allowed(std::uint8_t opcode) noexcept {
    switch (opcode) {
    case proto::k_fpga_op_device_info:
    case proto::k_fpga_op_config:
    case proto::k_fpga_op_trigger:
    case proto::k_fpga_op_stop:
    case proto::k_fpga_op_pwm:
    case proto::k_mcu_op_version:
    case proto::k_mcu_op_reset_state:
        return true;
    default:
        return false;
    }
}

// --- 输出助手（不使用标准流库，使用 std::fwrite / std::fputs）---
template <typename Integer>
[[nodiscard]] std::size_t format_number(std::span<char> out, Integer value) noexcept {
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto* begin = out.data();
    auto* end = begin + out.size();
    const auto result = std::to_chars(begin, end, value);
    if (result.ec != std::errc{}) {
        return 0U;
    }
    return static_cast<std::size_t>(result.ptr - begin);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

void put_line(const std::string& line) noexcept {
    static_cast<void>(std::fwrite(line.data(), 1U, line.size(), stdout));
    static_cast<void>(std::fputc('\n', stdout));
}

void append_uint(std::string& dst, std::uint64_t value) noexcept {
    std::array<char, 24U> text{};
    const std::size_t len = format_number(std::span<char>{text}, value);
    dst.append(text.data(), len);
}

void append_hex_byte(std::string& dst, std::uint8_t value) noexcept {
    static constexpr std::array<char, 16U> k_digits = {
        '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',};
    dst.push_back(k_digits.at(static_cast<std::size_t>(value >> 4U)));
    dst.push_back(k_digits.at(static_cast<std::size_t>(value & 0x0FU)));
}

void append_ms_since(std::string& dst, std::uint64_t t0_us, std::uint64_t now_us) noexcept {
    dst.append(" t=+");
    append_uint(dst, (now_us - t0_us) / 1000ULL);
    dst.append("ms");
}

void report_payload(std::string_view label, std::span<const std::uint8_t> bytes) noexcept {
    std::string line{"probe: "};
    line.append(label);
    line.append("[");
    append_uint(line, bytes.size());
    line.append("B]=");
    for (const std::uint8_t value : bytes) {
        line.push_back(' ');
        append_hex_byte(line, value);
    }
    put_line(line);
}

void report_probe_error(const CaptureError& error) noexcept {
    std::string line{"probe: error "};
    line.append(error.message_view());
    if (!error.hint_view().empty()) {
        line.append(" (hint: ");
        line.append(error.hint_view());
        line.append(")");
    }
    put_line(line);
}

// --- 参数解析 ---
[[nodiscard]] std::optional<std::string_view> take_value(std::span<const std::string_view> args,
                                                         std::size_t& index) noexcept {
    if (index >= args.size()) {
        return std::nullopt;
    }
    const std::string_view value = args.subspan(index, 1U).front();
    index += 1U;
    return value;
}

[[nodiscard]] bool parse_u64(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto* begin = text.data();
    const auto result = std::from_chars(begin, begin + text.size(), out);
    const bool ok = result.ec == std::errc{} && result.ptr == begin + text.size();
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    return ok;
}

[[nodiscard]] bool apply_option(std::string_view name, std::string_view value,
                                ProbeOptions& opts) noexcept {
    if (name == "--rate") {
        return parse_u64(value, opts.rate_hz);
    }
    if (name == "--samples") {
        return parse_u64(value, opts.samples);
    }
    if (name == "--mask") {
        std::uint64_t parsed = 0ULL;
        if (!parse_u64(value, parsed) || (parsed > 0xFFFFULL)) {
            return false;
        }
        opts.channel_mask = static_cast<std::uint16_t>(parsed);
        return true;
    }
    if (name == "--stall-ms") {
        return parse_u64(value, opts.stall_ms);
    }
    if (name == "--stall-after-bytes") {
        return parse_u64(value, opts.stall_after_bytes);
    }
    if (name == "--max-seconds") {
        return parse_u64(value, opts.max_seconds) && (opts.max_seconds > 0ULL);
    }
    if (name == "--config") {
        opts.config_hex = std::string{value};
        return true;
    }
    if (name == "--device") {
        opts.device_path = std::string{value};
        return true;
    }
    return false;
}

[[nodiscard]] std::expected<ProbeOptions, std::string>
parse_args(std::span<const std::string_view> args) noexcept {
    ProbeOptions opts{};
    std::size_t index = 0U;
    while (index < args.size()) {
        const std::string_view name = args.subspan(index, 1U).front();
        index += 1U;
        const auto value = take_value(args, index);
        if (!value.has_value()) {
            return std::unexpected(std::string{"missing value for "} + std::string{name});
        }
        if (!apply_option(name, *value, opts)) {
            return std::unexpected(std::string{"unknown option or bad value: "} +
                                   std::string{name});
        }
    }
    if ((opts.rate_hz == 0ULL) || (opts.samples < capture::k_min_samples)) {
        return std::unexpected{std::string{"--rate must be > 0 and --samples >= 100"}};
    }
    if ((opts.channel_mask == 0U) || (opts.stall_after_bytes == 0ULL)) {
        return std::unexpected{std::string{"--mask must be non-zero and --stall-after-bytes > 0"}};
    }
    return opts;
}

void print_usage(std::FILE* stream) noexcept {
    static_cast<void>(std::fputs(
        "usage: hil_stream_overflow_probe [options]\n"
        "  --rate <hz>            sample rate (default 100000000)\n"
        "  --samples <n>          per-channel depth (default 500000000)\n"
        "  --mask <mask>          enabled channel mask (default 65535)\n"
        "  --stall-ms <ms>        stop reading IN endpoint once data starts (default 0)\n"
        "  --stall-after-bytes <n>  min order=1 payload bytes before stall (default 65536)\n"
        "  --max-seconds <s>      overall wall deadline (default 900)\n"
        "  --config <hex>         override 0x11 payload (exactly 13 bytes)\n"
        "  --device <usb-path>    USB port path (default: the only present device)\n",
        stream));
}

[[nodiscard]] std::optional<std::uint8_t> hex_digit_value(char digit) noexcept {
    if ((digit >= '0') && (digit <= '9')) {
        return static_cast<std::uint8_t>(digit - '0');
    }
    if ((digit >= 'a') && (digit <= 'f')) {
        return static_cast<std::uint8_t>((digit - 'a') + 10);
    }
    if ((digit >= 'A') && (digit <= 'F')) {
        return static_cast<std::uint8_t>((digit - 'A') + 10);
    }
    return std::nullopt;
}

[[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string>
decode_hex_bytes(std::string_view text, std::size_t exact_len, std::string_view label) noexcept {
    std::vector<std::uint8_t> bytes{};
    bytes.reserve(text.size() / 2U);
    std::size_t digit_count = 0U;
    std::uint8_t current = 0U;
    for (const char digit : text) {
        const auto value = hex_digit_value(digit);
        if (!value.has_value()) {
            continue; // 允许空格 / 冒号等分隔符
        }
        if (digit_count == 0U) {
            current = *value;
            digit_count = 1U;
        } else {
            const std::uint32_t combined = (static_cast<std::uint32_t>(current) << 4U) |
                                           static_cast<std::uint32_t>(*value);
            bytes.push_back(static_cast<std::uint8_t>(combined));
            digit_count = 0U;
        }
    }
    if (digit_count != 0U) {
        return std::unexpected(std::string{label} + ": odd hex digit count");
    }
    if (bytes.size() != exact_len) {
        return std::unexpected(std::string{label} + ": length must be exactly " +
                               std::to_string(exact_len));
    }
    return bytes;
}

[[nodiscard]] std::expected<std::string, std::string>
resolve_device_path(const std::string& requested) noexcept {
    if (!requested.empty()) {
        return requested;
    }
    const auto entries = hal::enumerate_usb_devices();
    if (!entries.has_value()) {
        return std::unexpected(std::string{"failed to enumerate USB devices"});
    }
    if (entries->empty()) {
        return std::unexpected(std::string{"no ATK-DL16 device present"});
    }
    if (entries->size() > 1U) {
        return std::unexpected(std::string{"multiple ATK-DL16 devices, pass --device"});
    }
    return entries->front().usb_path;
}

struct ProbePayloads {
    std::array<std::uint8_t, proto::k_config_payload_len> config{};
    std::array<std::uint8_t, proto::k_trigger_payload_len> trigger{};
    std::size_t config_wire_bytes{0U};
    std::size_t trigger_wire_bytes{0U};
};

[[nodiscard]] std::expected<ProbePayloads, std::string>
build_payloads(const ProbeOptions& opts) noexcept {
    ProbePayloads payloads{};
    if (opts.config_hex.empty()) {
        const auto enabled_count =
            static_cast<std::uint8_t>(std::popcount(opts.channel_mask));
        const auto encoded = proto::encode_config_payload({.mode = proto::CaptureMode::stream,
                                                           .rle_enabled = false,
                                                           .threshold_uv = opts.threshold_uv,
                                                           .sample_rate_hz = opts.rate_hz,
                                                           .depth = opts.samples,
                                                           .pre_trigger_pct = 0U,
                                                           .enabled_channel_count = enabled_count,
                                                           .allow_oversubscribed_bandwidth = true,
        });
        if (!encoded.has_value()) {
            return std::unexpected{std::string{"encode_config_payload failed"}};
        }
        payloads.config = encoded->payload;
    } else {
        const auto config = decode_hex_bytes(opts.config_hex, proto::k_config_payload_len,
                                             "--config");
        if (!config.has_value()) {
            return std::unexpected(config.error());
        }
        std::ranges::copy(*config, payloads.config.begin());
    }
    const auto trigger = proto::encode_trigger_payload(opts.channel_mask, {}, true);
    if (!trigger.has_value()) {
        return std::unexpected{std::string{"encode_trigger_payload failed"}};
    }
    payloads.trigger = *trigger;

    std::array<std::uint8_t, proto::k_fpga_block_size> wire_buf{};
    const auto config_wire = proto::build_fpga_wire_frame(proto::k_fpga_op_config, payloads.config,
                                                          wire_buf);
    if (!config_wire.has_value()) {
        return std::unexpected{std::string{"build_fpga_wire_frame(0x11) failed"}};
    }
    payloads.config_wire_bytes = *config_wire;
    const auto trigger_wire =
        proto::build_fpga_wire_frame(proto::k_fpga_op_trigger, payloads.trigger, wire_buf);
    if (!trigger_wire.has_value()) {
        return std::unexpected{std::string{"build_fpga_wire_frame(0x12) failed"}};
    }
    payloads.trigger_wire_bytes = *trigger_wire;
    return payloads;
}

[[nodiscard]] std::expected<void, CaptureError>
probe_send_fpga(const LinkIo& link, std::uint8_t opcode,
                std::span<const std::uint8_t> payload) noexcept {
    if (!is_opcode_allowed(opcode)) {
        return std::unexpected(
            capture::detail::make_error(cli::ErrorCode::internal,
                                        "opcode rejected by probe whitelist"));
    }
    return capture::detail::send_fpga_cmd(link, opcode, payload);
}

[[nodiscard]] std::expected<DeviceIdentity, CaptureError>
open_and_handshake(UsbTransport& transport, const LinkIo& link) noexcept {
    const auto open_res = transport.open();
    if (!open_res.has_value()) {
        return std::unexpected(capture::detail::map_hal_error(open_res.error(), transport,
                                                             "failed to open transport"));
    }
    auto identity = capture::detail::perform_handshake(link);
    if (!identity.has_value()) {
        return identity;
    }
    const auto pool_res = transport.begin_acquisition(hal::k_pool_transfer_count_stream);
    if (!pool_res.has_value()) {
        return std::unexpected(capture::detail::map_hal_error(pool_res.error(), transport,
                                                             "failed to start USB transfer pool"));
    }
    return identity;
}

// --- 采集循环与帧处理 ---
void note_control_frame(const LinkIo& link, ProbeState& state, proto::UpstreamFrame frame) noexcept {
    state.order_counts.at(frame.order) += 1U;
    state.last_payload.at(frame.order).assign(frame.payload.begin(), frame.payload.end());
    if (state.ctl_log_count >= k_frame_log_limit) {
        return; // 超出逐帧打印上限：只计数，结束时报告总数与末帧载荷
    }
    state.ctl_log_count += 1U;
    std::string line{"probe:"};
    append_ms_since(line, state.t0_us, link.clock->now_us());
    line.append(" order=");
    append_uint(line, frame.order);
    line.append(" payload[");
    append_uint(line, frame.payload.size());
    line.append("B]");
    if (!frame.payload.empty()) {
        line.append("=");
        for (const std::uint8_t value : frame.payload) {
            line.push_back(' ');
            append_hex_byte(line, value);
        }
    }
    put_line(line);
}

[[nodiscard]] bool handle_frame(const LinkIo& link, ProbeState& state,
                                proto::UpstreamFrame frame) noexcept {
    switch (frame.order) {
    case proto::k_order_channel_data: {
        if (frame.payload.size() < proto::k_order1_header_len) {
            state.has_error = true;
            state.error = capture::detail::make_error(cli::ErrorCode::usb_io,
                                                      "short order=1 frame in probe");
            return false;
        }
        const std::uint8_t channel = frame.payload.front();
        if (channel < proto::k_channel_count) {
            const std::uint64_t data_bytes = frame.payload.size() - proto::k_order1_header_len;
            state.order1_bytes.at(channel) += data_bytes;
            state.total_order1_bytes += data_bytes;
        }
        return true;
    }
    case proto::k_order_complete: {
        note_control_frame(link, state, frame);
        state.order6_seen = true;
        const auto done = proto::decode_order6_complete(frame.payload);
        if (done.has_value() && done->is_stream_overflow()) {
            state.overflow_seen = true;
            put_line("probe: *** ORDER=6 payload[2]==1 (device-reported stream overflow) ***");
            return false;
        }
        return false;
    }
    case proto::k_order_ack:
    case proto::k_order_progress:
        note_control_frame(link, state, frame);
        return true;
    default:
        return true;
    }
}

// 统计读步进：与 capture::detail::read_and_dispatch 相同的语义（超时容忍、去交织、
// 帧分发），仅额外累计 IN 端点原始字节数供线速核算。
template <typename Callback>
[[nodiscard]] std::expected<void, CaptureError>
probe_read_step(const LinkIo& link, ProbeState& state, const Callback& on_frame) noexcept {
    const auto rx = std::span<std::uint8_t>{link.io_buffers->rx_wire}.first(
        std::min(proto::k_async_transfer_size, link.io_buffers->rx_wire.size()));
    const auto read_res = link.transport->read(rx, k_step_read_ms);
    if (core::interrupt_requested()) {
        return std::unexpected(
            capture::detail::make_error(cli::ErrorCode::interrupted,
                                        "probe interrupted by signal"));
    }
    if (!read_res.has_value()) {
        if (read_res.error() == hal::HalError::timeout) {
            return {};
        }
        return std::unexpected(
            capture::detail::map_hal_error(read_res.error(), *link.transport,
                                           "USB read failed in stream overflow probe"));
    }
    state.total_in_bytes += *read_res;
    return capture::detail::feed_in_transfer(link, *read_res, on_frame);
}

// 停读 IN 端点 stall_ms：期间不调用 transport->read()，池内 32 个 16 KiB URB
// 在数十毫秒内全部完成后设备被 NAK 反压（等效于外部 SIGSTOP 但不经过 atk-cli
// 的任何主机侧守卫）。
void host_stall(const LinkIo& link, ProbeState& state, std::uint64_t stall_ms) noexcept {
    std::string line{"probe:"};
    append_ms_since(line, state.t0_us, link.clock->now_us());
    line.append(" STALL begin not-reading for ");
    append_uint(line, stall_ms);
    line.append("ms");
    put_line(line);
    const std::uint64_t start_us = link.clock->now_us();
    while (((link.clock->now_us() - start_us) / 1000ULL) < stall_ms) {
        if (core::interrupt_requested()) {
            break;
        }
        link.clock->sleep_ms(k_stall_slice_ms);
    }
    line = "probe:";
    append_ms_since(line, state.t0_us, link.clock->now_us());
    line.append(" STALL end resuming reads");
    put_line(line);
    state.stall_done = true;
}

[[nodiscard]] bool all_channels_have_samples(const ProbeState& state, std::uint32_t mask,
                                             std::uint64_t expected_bytes) noexcept {
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (((mask >> channel) & 1U) == 0U) {
            continue;
        }
        if (state.order1_bytes.at(channel) < expected_bytes) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::expected<void, CaptureError>
run_capture_loop(const LinkIo& link, ProbeState& state, const ProbeOptions& opts,
                 std::uint64_t expected_bytes) noexcept {
    const auto on_frame = [&](proto::UpstreamFrame frame) noexcept {
        return handle_frame(link, state, frame);
    };
    const std::uint64_t deadline_us = state.t0_us + (opts.max_seconds * 1'000'000ULL);
    for (std::uint64_t iteration = 0U; iteration < k_max_loop_iterations; ++iteration) {
        if (core::interrupt_requested()) {
            return std::unexpected(capture::detail::make_error(cli::ErrorCode::interrupted,
                                                              "probe interrupted by signal"));
        }
        if (link.clock->now_us() >= deadline_us) {
            state.deadline_reached = true;
            return {};
        }
        if (!state.stall_done && (state.total_order1_bytes >= opts.stall_after_bytes) &&
            (opts.stall_ms > 0ULL)) {
            host_stall(link, state, opts.stall_ms);
        }
        const auto step_res = probe_read_step(link, state, on_frame);
        if (!step_res.has_value()) {
            return std::unexpected(step_res.error());
        }
        if (state.has_error) {
            return std::unexpected(state.error);
        }
        if (state.order6_seen || state.completed_samples) {
            return {};
        }
        state.completed_samples =
            all_channels_have_samples(state, opts.channel_mask, expected_bytes);
    }
    return {};
}

// --- 清理（REQ-HAL-01：0x15 → 等应答 → cancel_all → 有界排空；不发 0x87 0）---
[[nodiscard]] bool is_stop_ack_frame(proto::UpstreamFrame frame) noexcept {
    if (frame.order != proto::k_order_ack) {
        return false;
    }
    const auto ack = proto::decode_order4_ack(frame.payload);
    return ack.has_value() && (ack->opcode == proto::k_fpga_op_stop);
}

struct StopWaitState {
    bool stop_acked{false};
};

[[nodiscard]] bool handle_wait_frame(StopWaitState& wait, proto::UpstreamFrame frame) noexcept {
    if (!is_stop_ack_frame(frame)) {
        return true;
    }
    wait.stop_acked = true;
    return false;
}

void wait_stop_ack(const LinkIo& link) noexcept {
    link.parser->reset();
    StopWaitState wait{};
    const auto on_frame = [&wait](proto::UpstreamFrame frame) noexcept -> bool {
        return handle_wait_frame(wait, frame);
    };
    const std::uint64_t start_us = link.clock->now_us();
    for (std::size_t attempt = 0U; (attempt < k_max_drain_reads) && (!wait.stop_acked); ++attempt) {
        const std::uint64_t elapsed = link.clock->now_us() - start_us;
        if (elapsed >= k_stop_ack_max_us) {
            break;
        }
        const auto step_ms = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
            ((k_stop_ack_max_us - elapsed) + 999ULL) / 1000ULL, 1ULL, 50ULL));
        const auto read_res = link.transport->read(link.io_buffers->rx_wire, step_ms);
        if (!read_res.has_value()) {
            if (read_res.error() != hal::HalError::timeout) {
                break;
            }
            continue;
        }
        if (*read_res == 0U) {
            break; // 0 字节空包：无更多数据
        }
        if (!capture::detail::feed_in_transfer(link, *read_res, on_frame).has_value()) {
            break;
        }
    }
    std::string line{"probe: cleanup stop_ack="};
    line.append(wait.stop_acked ? "1" : "0");
    put_line(line);
}

void stop_and_cleanup(const LinkIo& link, hal::Transport& transport) noexcept {
    const auto stop_res = probe_send_fpga(link, proto::k_fpga_op_stop, {});
    if (!stop_res.has_value()) {
        put_line("probe: cleanup failed to send stop command");
    }
    wait_stop_ack(link);
    transport.cancel_all();
    const auto drain_res = transport.drain(capture::detail::k_sync_read_timeout_ms,
                                           capture::detail::k_max_drain_reads);
    std::string line{"probe: cleanup drain_ok="};
    line.append(drain_res.has_value() ? "1" : "0");
    put_line(line);
}

// --- 结果输出 ---
void report_outcome(const LinkIo& link, const ProbeState& state, const ProbeOptions& opts,
                    std::uint64_t expected_bytes) noexcept {
    const auto mask_u = static_cast<std::uint32_t>(opts.channel_mask);
    put_line("probe: ===== outcome =====");
    std::string line{"probe: completed_samples="};
    line.append(state.completed_samples ? "1" : "0");
    line.append(" order6_seen=");
    line.append(state.order6_seen ? "1" : "0");
    line.append(" overflow_order6_p2_eq_1=");
    line.append(state.overflow_seen ? "1" : "0");
    line.append(" deadline_reached=");
    line.append(state.deadline_reached ? "1" : "0");
    line.append(" stall_done=");
    line.append(state.stall_done ? "1" : "0");
    line.append(" total_in_bytes=");
    append_uint(line, state.total_in_bytes);
    append_ms_since(line, state.t0_us, link.clock->now_us());
    put_line(line);
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (((mask_u >> channel) & 1U) == 0U) {
            continue;
        }
        line = "probe: ch";
        append_uint(line, channel);
        line.append(" order1_bytes=");
        append_uint(line, state.order1_bytes.at(channel));
        line.append(" approx_samples=");
        append_uint(line, state.order1_bytes.at(channel) * 8ULL);
        line.append(" expected_bytes=");
        append_uint(line, expected_bytes);
        put_line(line);
    }
    static constexpr std::array<std::uint8_t, 3U> k_reported_orders = {
        proto::k_order_ack, proto::k_order_progress, proto::k_order_complete,
    };
    for (const std::uint8_t order : k_reported_orders) {
        line = "probe: order=";
        append_uint(line, order);
        line.append(" count=");
        append_uint(line, state.order_counts.at(order));
        if (!state.last_payload.at(order).empty()) {
            line.append(" last_payload=");
            for (const std::uint8_t value : state.last_payload.at(order)) {
                line.push_back(' ');
                append_hex_byte(line, value);
            }
        }
        put_line(line);
    }
    static_cast<void>(std::fflush(stdout));
}

void report_arguments(const ProbeOptions& opts, const ProbePayloads& payloads,
                      const std::string& usb_path) noexcept {
    std::string line{"probe: args rate="};
    append_uint(line, opts.rate_hz);
    line.append(" samples=");
    append_uint(line, opts.samples);
    line.append(" mask=0x");
    {
        std::array<char, 8U> text{};
        const std::size_t len = format_number(std::span<char>{text}, opts.channel_mask);
        line.append(text.data(), len);
    }
    line.append(" stall_ms=");
    append_uint(line, opts.stall_ms);
    line.append(" stall_after_bytes=");
    append_uint(line, opts.stall_after_bytes);
    line.append(" max_seconds=");
    append_uint(line, opts.max_seconds);
    line.append(" device=");
    line.append(usb_path);
    put_line(line);
    line = "probe: wire bytes 0x11=";
    append_uint(line, payloads.config_wire_bytes);
    line.append(" 0x12=");
    append_uint(line, payloads.trigger_wire_bytes);
    put_line(line);
}

[[nodiscard]] int run_probe(const ProbeOptions& opts) noexcept {
    static_cast<void>(core::install_interrupt_handlers());
    const auto usb_path = resolve_device_path(opts.device_path);
    if (!usb_path.has_value()) {
        static_cast<void>(
            std::fputs(("stream_overflow_probe: " + usb_path.error() + "\n").c_str(), stderr));
        return 2;
    }
    const auto payloads = build_payloads(opts);
    if (!payloads.has_value()) {
        static_cast<void>(
            std::fputs(("stream_overflow_probe: " + payloads.error() + "\n").c_str(), stderr));
        return 2;
    }
    report_arguments(opts, *payloads, *usb_path);

    UsbTransport transport{*usb_path};
    SteadyClock clock{};
    capture::detail::LinkBuffers buffers{};
    buffers.allocate();
    proto::FrameParser parser{buffers.parser_work};
    const LinkIo link{
        .transport = &transport,
        .clock = &clock,
        .io_buffers = &buffers,
        .parser = &parser,
    };

    auto identity = open_and_handshake(transport, link);
    if (!identity.has_value()) {
        const bool closed_ok = transport.close().has_value();
        static_cast<void>(closed_ok);
        report_probe_error(identity.error());
        return 1;
    }
    report_payload("payload0x11", payloads->config);
    report_payload("payload0x12", payloads->trigger);

    ProbeState state{};
    const std::uint64_t expected_bytes = (opts.samples + 7ULL) / 8ULL;

    int exit_code = 0;
    const auto config_res =
        probe_send_fpga(link, proto::k_fpga_op_config,
                        std::span<const std::uint8_t>{payloads->config});
    if (!config_res.has_value()) {
        report_probe_error(config_res.error());
        exit_code = 1;
    } else {
        link.clock->sleep_ms(proto::k_config_settle_ms);
        state.t0_us = link.clock->now_us();
        const auto trigger_res = probe_send_fpga(
            link, proto::k_fpga_op_trigger, std::span<const std::uint8_t>{payloads->trigger});
        if (!trigger_res.has_value()) {
            report_probe_error(trigger_res.error());
            exit_code = 1;
        } else {
            const auto loop_res = run_capture_loop(link, state, opts, expected_bytes);
            if (!loop_res.has_value()) {
                report_probe_error(loop_res.error());
                exit_code = 1;
            }
        }
    }
    report_outcome(link, state, opts, expected_bytes);
    stop_and_cleanup(link, transport);
    const bool closed_ok = transport.close().has_value();
    static_cast<void>(closed_ok);
    static_cast<void>(std::fflush(stdout));
    return exit_code;
}

} // namespace
} // namespace atk::hil

int main(int argc, char* argv[]) {
    std::vector<std::string_view> args{};
    if (argc > 1) {
        const std::span<char* const> raw{argv, static_cast<std::size_t>(argc)};
        args.reserve(raw.size() - 1U);
        for (const char* const arg : raw.subspan(1U)) {
            args.emplace_back(arg);
        }
    }
    const auto opts = atk::hil::parse_args(args);
    if (!opts.has_value()) {
        static_cast<void>(
            std::fputs(("stream_overflow_probe: " + opts.error() + "\n").c_str(), stderr));
        atk::hil::print_usage(stderr);
        return 2;
    }
    return atk::hil::run_probe(*opts);
}
