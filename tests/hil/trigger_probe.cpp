// ============================================================================
// Gate 2 触发编码黑盒实验探针（独立可执行目标，不注册 CTest）
//
// 目的：在真机上系统探测 0x12 触发帧的设备端编码（docs/DL16_PROTOCOL.md §12）。
// 时序（DL16_PROTOCOL.md §7.6）：握手 → begin_acquisition → 0x11 → 30 ms → 0x12
// → 读 order 3/4/5/6（记录应答、等待、进度、trig_off、t=0 ±16 采样电平与边沿）
// → 0x15 → 取消在途传输 → 有界排空（REQ-HAL-01；不发 0x87 0、不发 0x18）。
//
// 用法：
//   hil_trigger_probe --payload <hex> [--config <hex13>] [--rate <hz>]
//                     [--samples <n>] [--pre-trigger <pct>] [--threshold <V>]
//                     [--timeout-ms <ms>] [--device <usb-path>]
//
// 安全（SPEC REQ-PROTO-07）：
// - 探针主动下发的每条指令组帧前必须通过 opcode 白名单（见 is_opcode_allowed，
//   仅放行 0x10 / 0x11 / 0x12 / 0x15 / 0x17 / 0x81 / 0x87）；
// - 握手复用 src/capture/link，仅使用白名单内的 0x81 / 0x87 / 0x10
//   （DL16_PROTOCOL.md §5.3）；本文件不含任何禁用指令码字面量。
// ============================================================================

#include "capture/link.hpp"
#include "core/sys_posix.hpp"
#include "hal/clock.hpp"
#include "hal/usb_transport.hpp"
#include "proto/channel_sink.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame_parser.hpp"

#include <algorithm>
#include <array>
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

constexpr std::uint64_t k_max_probe_samples = 2'000'000ULL; // 探针内存上限（CH0/CH1 各约 250 KiB）
constexpr std::uint64_t k_window_radius = 16ULL;            // t=0 ± 16 采样
constexpr std::uint64_t k_window_samples = (2ULL * k_window_radius) + 2ULL; // 含边沿检测回看 1 个
constexpr std::uint32_t k_step_read_ms = 100U;              // 单次读步进超时
constexpr std::uint64_t k_stop_ack_max_us = 200'000ULL;     // REQ-HAL-01（0x15 应答上限）
constexpr std::size_t k_max_drain_reads = 1000U;            // REQ-HAL-01
constexpr std::uint64_t k_max_loop_iterations = 1'000'000ULL; // 读循环绝对上限
constexpr std::size_t k_ack_log_limit = 4U;                 // 重复应答只记录前几次
constexpr std::uint16_t k_all_channels_mask = 0xFFFFU;

struct ProbeOptions {
    std::string payload_hex;
    std::string config_hex;
    std::uint64_t rate_hz{20'000'000ULL};
    std::uint64_t samples{1'000'000ULL};
    std::uint8_t pre_pct{10U};
    std::int64_t threshold_uv{1'600'000};
    std::uint32_t timeout_ms{5000U};
    std::string device_path;
};

struct ProbePayloads {
    std::array<std::uint8_t, proto::k_config_payload_len> config{};
    std::vector<std::uint8_t> trigger;
    std::uint64_t depth{0ULL};
    std::uint64_t pre{0ULL};
    std::uint64_t rate_hz{0ULL};
};

struct ProbeCounters {
    std::array<std::uint64_t, proto::k_channel_count> order1_bytes{};
};

struct ProbeRunState {
    std::uint64_t depth{0ULL};
    std::uint64_t pre{0ULL};
    std::uint64_t t0_us{0ULL};
    std::uint64_t armed_timeout_us{0ULL};
    std::uint64_t readout_budget_us{0ULL};
    std::uint64_t evidence_us{0ULL};
    std::uint64_t progress_first{0ULL};
    std::uint64_t progress_last{0ULL};
    std::size_t progress_count{0U};
    std::size_t progress_waiting_count{0U};
    std::size_t ack_count{0U};
    bool in_readout{false};
    bool timed_out{false};
    bool completed{false};
    bool trig_ack_bad{false};
    bool order3_seen{false};
    bool saw_data_before_order3{false};
    bool progress_exceeded_pre{false};
    bool has_error{false};
    proto::TriggerOffsetReply order3{};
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

void append_int(std::string& dst, std::int64_t value) noexcept {
    if (value < 0) {
        dst.push_back('-');
        append_uint(dst, static_cast<std::uint64_t>(-(value + 1)) + 1ULL);
        return;
    }
    append_uint(dst, static_cast<std::uint64_t>(value));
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

void report_identity(const DeviceIdentity& identity) noexcept {
    std::string line{"probe: device model="};
    line.append(std::string_view{identity.model.data(), identity.model_len});
    line.append(" level=");
    append_uint(line, identity.level);
    line.append(" mcu_fw=");
    line.append(std::string_view{identity.mcu_fw.data(), identity.mcu_fw_len});
    line.append(" fpga_fw=");
    line.append(std::string_view{identity.fpga_fw.data(), identity.fpga_fw_len});
    line.append(" usb=");
    line.append(std::string_view{identity.usb_speed.data(), identity.usb_speed_len});
    line.append(" path=");
    line.append(std::string_view{identity.usb_path.data(), identity.usb_path_len});
    put_line(line);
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

[[nodiscard]] bool parse_u32(std::string_view text, std::uint32_t& out) noexcept {
    std::uint64_t parsed = 0ULL;
    if (!parse_u64(text, parsed) || (parsed > 0xFFFF'FFFFULL)) {
        return false;
    }
    out = static_cast<std::uint32_t>(parsed);
    return true;
}

[[nodiscard]] bool parse_pre_pct(std::string_view text, std::uint8_t& out) noexcept {
    std::uint64_t parsed = 0ULL;
    if (!parse_u64(text, parsed) || (parsed < capture::k_min_pre_trigger_pct) ||
        (parsed > capture::k_max_pre_trigger_pct)) {
        return false;
    }
    out = static_cast<std::uint8_t>(parsed);
    return true;
}

struct DecimalParts {
    bool negative{false};
    std::uint64_t whole{0ULL};
    std::uint64_t tenth{0ULL};
};

[[nodiscard]] std::optional<DecimalParts> parse_decimal_body(std::string_view text) noexcept {
    DecimalParts parts{};
    bool saw_dot = false;
    bool saw_digit = false;
    for (const char ch : text) {
        if (ch == '.') {
            if (saw_dot) {
                return std::nullopt;
            }
            saw_dot = true;
            continue;
        }
        if ((ch < '0') || (ch > '9')) {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        saw_digit = true;
        if (!saw_dot) {
            parts.whole = (parts.whole * 10ULL) + digit;
            continue;
        }
        if (parts.tenth > 0ULL) {
            return std::nullopt; // 仅允许 0.1 V 步进的一位小数
        }
        parts.tenth = digit;
    }
    if (!saw_digit || (parts.whole > 100'000'000ULL)) {
        return std::nullopt;
    }
    return parts;
}

[[nodiscard]] std::optional<DecimalParts> parse_decimal_parts(std::string_view text) noexcept {
    std::string_view body = text;
    bool negative = false;
    if (!body.empty() && (body.front() == '-' || body.front() == '+')) {
        negative = body.front() == '-';
        body.remove_prefix(1U);
    }
    auto parts = parse_decimal_body(body);
    if (!parts.has_value()) {
        return std::nullopt;
    }
    parts->negative = negative;
    return parts;
}

[[nodiscard]] std::expected<std::int64_t, bool> parse_threshold_uv(std::string_view text) noexcept {
    const auto parts = parse_decimal_parts(text);
    if (!parts.has_value()) {
        return std::unexpected(false);
    }
    const std::int64_t uv = (static_cast<std::int64_t>(parts->whole) * 1'000'000) +
                            (static_cast<std::int64_t>(parts->tenth) * 100'000);
    return parts->negative ? -uv : uv;
}

[[nodiscard]] bool apply_option(std::string_view name, std::string_view value, ProbeOptions& opts,
                                bool& has_payload) noexcept {
    if (name == "--payload") {
        opts.payload_hex = std::string{value};
        has_payload = true;
        return true;
    }
    if (name == "--config") {
        opts.config_hex = std::string{value};
        return true;
    }
    if (name == "--device") {
        opts.device_path = std::string{value};
        return true;
    }
    if (name == "--rate") {
        return parse_u64(value, opts.rate_hz);
    }
    if (name == "--samples") {
        return parse_u64(value, opts.samples);
    }
    if (name == "--timeout-ms") {
        return parse_u32(value, opts.timeout_ms);
    }
    if (name == "--pre-trigger") {
        return parse_pre_pct(value, opts.pre_pct);
    }
    if (name == "--threshold") {
        const auto parsed = parse_threshold_uv(value);
        if (!parsed.has_value()) {
            return false;
        }
        opts.threshold_uv = *parsed;
        return true;
    }
    return false;
}

[[nodiscard]] std::expected<ProbeOptions, std::string>
parse_args(std::span<const std::string_view> args) noexcept {
    ProbeOptions opts{};
    bool has_payload = false;
    std::size_t index = 0U;
    while (index < args.size()) {
        const std::string_view name = args.subspan(index, 1U).front();
        index += 1U;
        const auto value = take_value(args, index);
        if (!value.has_value()) {
            return std::unexpected(std::string{"missing value for "} + std::string{name});
        }
        if (!apply_option(name, *value, opts, has_payload)) {
            return std::unexpected(std::string{"unknown option or bad value: "} +
                                   std::string{name});
        }
    }
    if (!has_payload) {
        return std::unexpected(std::string{"missing required --payload <hex>"});
    }
    return opts;
}

void print_usage(std::FILE* stream) noexcept {
    static_cast<void>(std::fputs(
        "usage: hil_trigger_probe --payload <hex> [options]\n"
        "  --payload <hex>       raw 0x12 trigger payload, 1..254 bytes (required)\n"
        "  --config <hex>        override 0x11 payload (exactly 13 bytes)\n"
        "  --rate <hz>           sample rate (default 20000000)\n"
        "  --samples <n>         depth per channel (default 1000000, max 2000000)\n"
        "  --pre-trigger <pct>   1..90 (default 10)\n"
        "  --threshold <V>       decimal volts with <=1 fraction digit (default 1.6)\n"
        "  --timeout-ms <ms>     armed-phase timeout (default 5000)\n"
        "  --device <usb-path>   USB port path (default: the only present device)\n",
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
decode_hex_bytes(std::string_view text, std::size_t min_len, std::size_t max_len,
                 std::string_view label) noexcept {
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
    if ((bytes.size() < min_len) || (bytes.size() > max_len)) {
        return std::unexpected(std::string{label} + ": length out of range");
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

[[nodiscard]] std::expected<ProbePayloads, std::string>
build_payloads(const ProbeOptions& opts) noexcept {
    if ((opts.samples < capture::k_min_samples) || (opts.samples > k_max_probe_samples)) {
        return std::unexpected(std::string{"--samples out of probe range [100, 2000000]"});
    }
    if (opts.timeout_ms == 0U) {
        return std::unexpected(std::string{"--timeout-ms must be > 0"});
    }
    ProbePayloads payloads{};
    payloads.depth = opts.samples;
    payloads.rate_hz = opts.rate_hz;
    payloads.pre = (opts.samples / 100ULL) * static_cast<std::uint64_t>(opts.pre_pct);
    const auto trigger =
        decode_hex_bytes(opts.payload_hex, 1U, proto::k_fpga_max_payload_len, "--payload");
    if (!trigger.has_value()) {
        return std::unexpected(trigger.error());
    }
    payloads.trigger = *trigger;
    if (!opts.config_hex.empty()) {
        const auto config = decode_hex_bytes(opts.config_hex, proto::k_config_payload_len,
                                             proto::k_config_payload_len, "--config");
        if (!config.has_value()) {
            return std::unexpected(config.error());
        }
        std::ranges::copy(*config, payloads.config.begin());
        return payloads;
    }
    const proto::CaptureConfigParams params{
        .mode = proto::CaptureMode::buffer,
        .rle_enabled = false,
        .threshold_uv = opts.threshold_uv,
        .sample_rate_hz = opts.rate_hz,
        .depth = opts.samples,
        .pre_trigger_pct = opts.pre_pct,
        .enabled_channel_count = 2U,
    };
    const auto encoded = proto::encode_config_payload(params);
    if (!encoded.has_value()) {
        return std::unexpected(
            std::string{"encode_config_payload failed (threshold/rate out of range?)"});
    }
    payloads.config = encoded->payload;
    payloads.pre = encoded->pre_trigger_depth;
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
    const auto pool_res = transport.begin_acquisition(hal::k_pool_transfer_count_buffer);
    if (!pool_res.has_value()) {
        return std::unexpected(capture::detail::map_hal_error(pool_res.error(), transport,
                                                             "failed to start USB transfer pool"));
    }
    return identity;
}

// --- 采集循环与帧处理 ---
void note_progress(const LinkIo& link, ProbeRunState& state, std::uint64_t progress) noexcept {
    state.progress_count += 1U;
    if (state.progress_count == 1U) {
        state.progress_first = progress;
    }
    state.progress_last = progress;
    if (state.in_readout) {
        return;
    }
    if (progress <= state.pre) {
        state.progress_waiting_count += 1U;
        return;
    }
    state.progress_exceeded_pre = true;
    state.in_readout = true;
    state.evidence_us = link.clock->now_us();
}

void enter_readout(const LinkIo& link, ProbeRunState& state) noexcept {
    if (state.in_readout) {
        return;
    }
    state.in_readout = true;
    state.evidence_us = link.clock->now_us();
}

[[nodiscard]] bool handle_order4(const LinkIo& link, ProbeRunState& state,
                                 std::span<const std::uint8_t> payload) noexcept {
    state.ack_count += 1U;
    if (state.ack_count <= k_ack_log_limit) {
        const auto ack = proto::decode_order4_ack(payload);
        std::string line{"probe:"};
        append_ms_since(line, state.t0_us, link.clock->now_us());
        line.append(" order=4 ack");
        if (ack.has_value()) {
            line.append(" opcode=0x");
            append_hex_byte(line, ack->opcode);
            if (ack->has_status) {
                line.append(" status=");
                append_uint(line, ack->status);
            }
        } else {
            line.append(" (malformed)");
        }
        put_line(line);
    }
    if (state.ack_count != 1U) {
        return true; // 只有首个应答参与合法性判定（设备会重复发送应答段）
    }
    const auto ack = proto::decode_order4_ack(payload);
    if (ack.has_value() && (ack->opcode == proto::k_fpga_op_trigger) &&
        ((!ack->has_status) || (ack->status != proto::k_trigger_ack_accepted))) {
        state.trig_ack_bad = true;
        return false;
    }
    return true;
}

[[nodiscard]] bool handle_order3(const LinkIo& link, ProbeRunState& state,
                                 proto::ChannelDataSink& sink,
                                 std::span<const std::uint8_t> payload) noexcept {
    if (state.order3_seen) {
        return true; // 重复 order=3 忽略（设备会重复发送应答段）
    }
    const auto decoded =
        proto::decode_order3_trigger_offset(payload, proto::CaptureMode::buffer, false);
    if (!decoded.has_value()) {
        state.has_error = true;
        state.error = capture::detail::make_error(cli::ErrorCode::usb_io,
                                                  "malformed order=3 frame in probe");
        return false;
    }
    const auto skip_bits = proto::compute_buffer_skip_bits(*decoded, k_all_channels_mask,
                                                           state.depth, state.pre);
    if (!skip_bits.has_value()) {
        state.has_error = true;
        state.error = capture::detail::make_error(cli::ErrorCode::usb_io,
                                                  "invalid order=3 skip_bits in probe");
        return false;
    }
    state.saw_data_before_order3 =
        ((sink.written_bytes(0U) > 0U) || (sink.written_bytes(1U) > 0U));
    if (!sink.apply_order3_skip_bits(*skip_bits).has_value()) {
        state.has_error = true;
        state.error = capture::detail::make_error(cli::ErrorCode::usb_io,
                                                  "failed to apply order=3 skip_bits in probe");
        return false;
    }
    state.order3_seen = true;
    state.order3 = *decoded;
    std::string line{"probe:"};
    append_ms_since(line, state.t0_us, link.clock->now_us());
    line.append(" order=3 trig_off=");
    append_uint(line, decoded->trigger_offset);
    put_line(line);
    return true;
}

[[nodiscard]] bool handle_order1(const LinkIo& link, ProbeRunState& state,
                                 proto::ChannelDataSink& sink, ProbeCounters& counters,
                                 std::span<const std::uint8_t> payload) noexcept {
    enter_readout(link, state);
    if (payload.size() < proto::k_order1_header_len) {
        state.has_error = true;
        state.error =
            capture::detail::make_error(cli::ErrorCode::usb_io, "short order=1 frame in probe");
        return false;
    }
    const std::uint8_t channel = payload.front();
    if (channel < proto::k_channel_count) {
        counters.order1_bytes.at(channel) += payload.size() - proto::k_order1_header_len;
    }
    if (!sink.feed_order1(payload, false).has_value()) {
        state.has_error = true;
        state.error = capture::detail::make_error(cli::ErrorCode::usb_io,
                                                  "order=1 feed failed in probe");
        return false;
    }
    return true;
}

[[nodiscard]] bool handle_frame(const LinkIo& link, ProbeRunState& state,
                                proto::ChannelDataSink& sink, ProbeCounters& counters,
                                proto::UpstreamFrame frame) noexcept {
    switch (frame.order) {
    case proto::k_order_ack:
        return handle_order4(link, state, frame.payload);
    case proto::k_order_trigger_offset:
        return handle_order3(link, state, sink, frame.payload);
    case proto::k_order_progress: {
        const auto progress = proto::decode_order5_progress(frame.payload);
        if (progress.has_value()) {
            note_progress(link, state, progress->samples_progress);
        }
        return true;
    }
    case proto::k_order_channel_data:
        return handle_order1(link, state, sink, counters, frame.payload);
    case proto::k_order_complete:
        enter_readout(link, state);
        state.completed = true;
        return false;
    default:
        return true;
    }
}

[[nodiscard]] std::expected<std::uint32_t, CaptureError>
probe_step_ms(const ProbeRunState& state, std::uint64_t now_us) noexcept {
    if (!state.in_readout) {
        const std::uint64_t elapsed = now_us - state.t0_us;
        if (elapsed >= state.armed_timeout_us) {
            return 0U; // 等待触发阶段到点（对探针而言是合法观测结果）
        }
        const std::uint64_t remaining_ms = ((state.armed_timeout_us - elapsed) + 999ULL) / 1000ULL;
        return static_cast<std::uint32_t>(
            std::clamp<std::uint64_t>(remaining_ms, 1ULL, k_step_read_ms));
    }
    const std::uint64_t elapsed = now_us - state.evidence_us;
    if (elapsed >= state.readout_budget_us) {
        return 0U;
    }
    const std::uint64_t remaining_ms = ((state.readout_budget_us - elapsed) + 999ULL) / 1000ULL;
    return static_cast<std::uint32_t>(
        std::clamp<std::uint64_t>(remaining_ms, 1ULL, k_step_read_ms));
}

[[nodiscard]] std::expected<void, CaptureError>
run_capture_loop(const LinkIo& link, ProbeRunState& state, proto::ChannelDataSink& sink,
                 ProbeCounters& counters) noexcept {
    const auto on_frame = [&](proto::UpstreamFrame frame) noexcept {
        return handle_frame(link, state, sink, counters, frame);
    };
    for (std::uint64_t iteration = 0U; iteration < k_max_loop_iterations; ++iteration) {
        if (core::interrupt_requested()) {
            return std::unexpected(capture::detail::make_error(cli::ErrorCode::interrupted,
                                                              "probe interrupted by signal"));
        }
        const auto step = probe_step_ms(state, link.clock->now_us());
        if (!step.has_value()) {
            return std::unexpected(step.error());
        }
        if (*step == 0U) {
            state.timed_out = true;
            break;
        }
        const auto step_res = capture::detail::read_and_dispatch(
            link, *step, "USB read failed in trigger probe", on_frame);
        if (!step_res.has_value()) {
            return std::unexpected(step_res.error());
        }
        if (state.has_error) {
            return std::unexpected(state.error);
        }
        if (state.completed || state.trig_ack_bad) {
            break;
        }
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
void append_levels(std::string& line, std::span<const std::uint16_t> window,
                   std::uint16_t mask) noexcept {
    for (const std::uint16_t sample : window) {
        line.push_back(((sample & mask) != 0U) ? '1' : '0');
    }
}

void append_edges(std::string& line, std::span<const std::uint16_t> window, std::uint16_t mask,
                  std::int64_t start_offset) noexcept {
    bool found = false;
    for (std::size_t sample_idx = 1U; sample_idx < window.size(); ++sample_idx) {
        const bool now_high = (window.subspan(sample_idx, 1U).front() & mask) != 0U;
        const bool prev_high = (window.subspan(sample_idx - 1U, 1U).front() & mask) != 0U;
        if (now_high == prev_high) {
            continue;
        }
        if (found) {
            line.append(", ");
        }
        found = true;
        line.append("t=");
        append_int(line, start_offset + static_cast<std::int64_t>(sample_idx));
        line.append(now_high ? " rising" : " falling");
    }
    if (!found) {
        line.append("none");
    }
}

void report_channel_window(std::span<const std::uint16_t> window, std::uint16_t channel,
                           std::int64_t start_offset) noexcept {
    const auto mask = static_cast<std::uint16_t>(1U << channel);
    std::string levels{"probe: ch"};
    append_uint(levels, channel);
    levels.append(" levels[t=");
    append_int(levels, start_offset);
    levels.append("..");
    append_int(levels, start_offset + static_cast<std::int64_t>(window.size()) - 1);
    levels.append("]=");
    append_levels(levels, window, mask);
    put_line(levels);
    std::string edges{"probe: ch"};
    append_uint(edges, channel);
    edges.append(" edges: ");
    append_edges(edges, window, mask, start_offset);
    put_line(edges);
}

// 仅保留已收到数据的通道位流（0x12 使能位决定设备回传哪些通道）。
[[nodiscard]] std::array<proto::ChannelBitStream, proto::k_channel_count>
active_streams(const proto::ChannelDataSink& sink) noexcept {
    auto streams = sink.all_channel_streams();
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (sink.written_bytes(static_cast<std::uint8_t>(channel)) == 0U) {
            streams.at(channel).enabled = false;
        }
    }
    return streams;
}

[[nodiscard]] std::uint64_t min_captured_samples(const proto::ChannelDataSink& sink,
                                                 std::uint64_t depth) noexcept {
    std::uint64_t min_samples = depth;
    bool has_data = false;
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (sink.written_bytes(static_cast<std::uint8_t>(channel)) == 0U) {
            continue;
        }
        has_data = true;
        min_samples = std::min(min_samples, sink.available_samples(static_cast<std::uint8_t>(channel)));
    }
    return has_data ? min_samples : 0ULL;
}

void report_window(const ProbeRunState& state, const proto::ChannelDataSink& sink) noexcept {
    if (!state.order3_seen) {
        put_line("probe: window skipped (no order=3)");
        return;
    }
    const auto skip_bits = proto::compute_buffer_skip_bits(state.order3, k_all_channels_mask,
                                                           state.depth, state.pre);
    if (!skip_bits.has_value()) {
        put_line("probe: window skipped (skip_bits failed)");
        return;
    }
    const std::uint64_t raw_bits0 = state.order3.channel_bytes.at(0U) * 8ULL;
    std::string phys{"probe: physical bytes0_bits="};
    append_uint(phys, raw_bits0);
    phys.append(" trig_off=");
    append_uint(phys, state.order3.trigger_offset);
    phys.append(" skip_bits0=");
    append_uint(phys, skip_bits->at(0U));
    const std::uint64_t trim_bits = state.order3.trigger_offset + skip_bits->at(0U);
    if (raw_bits0 >= trim_bits) {
        phys.append(" trigger_sink_sample=");
        append_uint(phys, raw_bits0 - trim_bits);
    }
    phys.append(" pre=");
    append_uint(phys, state.pre);
    put_line(phys);

    const std::uint64_t captured = min_captured_samples(sink, state.depth);
    const auto streams = active_streams(sink);
    const std::uint64_t window_start =
        (state.pre > (k_window_radius + 1ULL)) ? (state.pre - k_window_radius - 1ULL) : 0ULL;
    if (captured <= window_start) {
        put_line("probe: window skipped (insufficient samples)");
        return;
    }
    const auto count = static_cast<std::size_t>(
        std::min<std::uint64_t>(captured - window_start, k_window_samples));
    std::array<std::uint16_t, k_window_samples> window{};
    const auto transposed = proto::transpose_chunk(streams, window_start,
                                                   std::span<std::uint16_t>{window}.first(count));
    if (!transposed.has_value()) {
        put_line("probe: window skipped (transpose bounds)");
        return;
    }
    const std::int64_t start_offset =
        static_cast<std::int64_t>(window_start) - static_cast<std::int64_t>(state.pre);
    report_channel_window(std::span{window}.first(count), std::uint16_t{0U}, start_offset);
    report_channel_window(std::span{window}.first(count), std::uint16_t{1U}, start_offset);
}

void report_frame_stats(const ProbeRunState& state, const proto::ChannelDataSink& sink,
                        const ProbeCounters& counters) noexcept {
    if (!state.order3_seen) {
        put_line("probe: order3 none");
        return;
    }
    std::string line{"probe: order3 bytes=["};
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (channel != 0U) {
            line.push_back(',');
        }
        append_uint(line, state.order3.channel_bytes.at(channel));
    }
    line.append("]");
    put_line(line);
    std::string rx{"probe: order1 rx_bytes=["};
    for (std::size_t channel = 0U; channel < proto::k_channel_count; ++channel) {
        if (channel != 0U) {
            rx.push_back(',');
        }
        append_uint(rx, counters.order1_bytes.at(channel));
    }
    rx.append("]");
    put_line(rx);
    const std::uint64_t expected_bytes = (state.depth + 7ULL) / 8ULL;
    for (const std::uint8_t channel : {std::uint8_t{0U}, std::uint8_t{1U}}) {
        std::string sink_line{"probe: sink ch"};
        append_uint(sink_line, channel);
        sink_line.append(" written=");
        append_uint(sink_line, sink.written_bytes(channel));
        sink_line.append("/");
        append_uint(sink_line, expected_bytes);
        sink_line.append(" bit_offset=");
        append_uint(sink_line, sink.bit_offset(channel));
        put_line(sink_line);
    }
    if (state.saw_data_before_order3) {
        put_line("probe: WARNING channel data arrived before order=3 (trim may be misaligned)");
    }
}

void report_outcome(const LinkIo& link, const ProbeRunState& state,
                    const proto::ChannelDataSink& sink, const ProbeCounters& counters) noexcept {
    std::string line{"probe: result completed="};
    line.append(state.completed ? "1" : "0");
    line.append(" deadline_reached=");
    line.append(state.timed_out ? "1" : "0");
    line.append(" trig_ack_bad=");
    line.append(state.trig_ack_bad ? "1" : "0");
    line.append(" waiting=");
    line.append(state.in_readout ? "0" : "1");
    line.append(" armed_ms=");
    if (state.in_readout) {
        append_uint(line, (state.evidence_us - state.t0_us) / 1000ULL);
    } else {
        line.append("none");
    }
    append_ms_since(line, state.t0_us, link.clock->now_us());
    put_line(line);
    std::string progress{"probe: progress frames="};
    append_uint(progress, state.progress_count);
    progress.append(" le_pre=");
    append_uint(progress, state.progress_waiting_count);
    progress.append(" first=");
    append_uint(progress, state.progress_first);
    progress.append(" last=");
    append_uint(progress, state.progress_last);
    progress.append(" exceeded_pre=");
    progress.append(state.progress_exceeded_pre ? "1" : "0");
    put_line(progress);
    report_frame_stats(state, sink, counters);
    report_window(state, sink);
    static_cast<void>(std::fflush(stdout));
}

[[nodiscard]] std::expected<void, CaptureError>
send_config_and_trigger(const LinkIo& link, ProbeRunState& state,
                        const ProbePayloads& payloads) noexcept {
    const auto config_res =
        probe_send_fpga(link, proto::k_fpga_op_config,
                        std::span<const std::uint8_t>{payloads.config});
    if (!config_res.has_value()) {
        return config_res;
    }
    link.clock->sleep_ms(proto::k_config_settle_ms);
    if (core::interrupt_requested()) {
        return std::unexpected(capture::detail::make_error(cli::ErrorCode::interrupted,
                                                          "probe interrupted during settle"));
    }
    state.t0_us = link.clock->now_us();
    return probe_send_fpga(link, proto::k_fpga_op_trigger, payloads.trigger);
}

void report_arguments(const ProbeOptions& opts, const ProbePayloads& payloads,
                      const std::string& usb_path) noexcept {
    std::string line{"probe: args rate="};
    append_uint(line, opts.rate_hz);
    line.append(" samples=");
    append_uint(line, opts.samples);
    line.append(" pre=");
    append_uint(line, payloads.pre);
    line.append(" threshold_uv=");
    append_int(line, opts.threshold_uv);
    line.append(" timeout_ms=");
    append_uint(line, opts.timeout_ms);
    line.append(" device=");
    line.append(usb_path);
    put_line(line);
}

void prepare_run_state(const ProbeOptions& opts, const ProbePayloads& payloads,
                       ProbeRunState& state) noexcept {
    state.depth = payloads.depth;
    state.pre = payloads.pre;
    state.armed_timeout_us = static_cast<std::uint64_t>(opts.timeout_ms) * 1000ULL;
    const double readout_s =
        proto::compute_readout_timeout_s(payloads.depth, payloads.pre, payloads.rate_hz);
    state.readout_budget_us = static_cast<std::uint64_t>(readout_s * 1'000'000.0) + 500'000ULL;
}

[[nodiscard]] int run_probe(const ProbeOptions& opts) noexcept {
    static_cast<void>(core::install_interrupt_handlers());
    const auto usb_path = resolve_device_path(opts.device_path);
    if (!usb_path.has_value()) {
        static_cast<void>(std::fputs(("trigger_probe: " + usb_path.error() + "\n").c_str(), stderr));
        return 2;
    }
    const auto payloads = build_payloads(opts);
    if (!payloads.has_value()) {
        static_cast<void>(std::fputs(("trigger_probe: " + payloads.error() + "\n").c_str(), stderr));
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
    report_identity(*identity);
    report_payload("payload0x11", payloads->config);
    report_payload("payload0x12", payloads->trigger);

    // 探针只缓存 CH0/CH1 的位流（其余通道仅计数，不落缓冲）。
    std::array<std::vector<std::uint8_t>, 2U> storage{};
    proto::ChannelDataSink sink{};
    for (const std::uint8_t channel : {std::uint8_t{0U}, std::uint8_t{1U}}) {
        storage.at(channel).resize(proto::channel_buffer_capacity(payloads->depth));
        const bool configured = sink.configure_channel(channel, storage.at(channel)).has_value();
        static_cast<void>(configured);
    }
    ProbeRunState state{};
    prepare_run_state(opts, *payloads, state);
    ProbeCounters counters{};

    int exit_code = 0;
    const auto start_res = send_config_and_trigger(link, state, *payloads);
    if (!start_res.has_value()) {
        report_probe_error(start_res.error());
        exit_code = 1;
    }
    if (exit_code == 0) {
        const auto loop_res = run_capture_loop(link, state, sink, counters);
        if (!loop_res.has_value()) {
            report_probe_error(loop_res.error());
            exit_code = 1;
        }
    }
    report_outcome(link, state, sink, counters);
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
        static_cast<void>(std::fputs(("trigger_probe: " + opts.error() + "\n").c_str(), stderr));
        atk::hil::print_usage(stderr);
        return 2;
    }
    return atk::hil::run_probe(*opts);
}
