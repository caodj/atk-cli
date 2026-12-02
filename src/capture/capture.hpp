#pragma once

// ============================================================================
// 采集状态机（Buffer / Stream）、预校验与 REQ-ARCH-06 内存/落盘预算
//
// - 仅依赖 hal::Transport 与 hal::Clock（SPEC REQ-ARCH-07）；
// - 预分配全部采集缓冲后，[CONFIGURE] 至 [READOUT]/[STREAMING] 结束全程在
//   core::SealGuard 封印热路径内运行，零堆分配；
// - 所有退出路径均执行有界 ABORT_AND_FLUSH（REQ-HAL-01），清理流程不发 0x87 0 与 0x18。
// ============================================================================

#include "cli/exit_code.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/frame_parser.hpp"
#include "proto/provisional.hpp"
#include "storage/capture_writer.hpp"
#include "storage/sha256.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::capture {

inline constexpr std::uint64_t k_default_max_bytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr std::uint64_t k_min_samples = 100ULL;
inline constexpr std::uint8_t k_min_pre_trigger_pct = 1U;
inline constexpr std::uint8_t k_max_pre_trigger_pct = 90U;
inline constexpr std::uint32_t k_default_timeout_ms = 5000U;

// REQ-ARCH-06 固定缓冲开销分项（REQ-HAL-03、DL16_PROTOCOL.md §3.1/§6、REQ-STOR-03）
inline constexpr std::uint64_t k_transfer_pool_bytes_buffer =
    16ULL * proto::k_async_transfer_size; // 256 KiB（Buffer >= 16 x 16 KiB）
inline constexpr std::uint64_t k_transfer_pool_bytes_stream =
    32ULL * proto::k_async_transfer_size; // 512 KiB（Stream >= 32 x 16 KiB）
inline constexpr std::uint64_t k_residual_overhead_bytes =
    proto::FrameParser::k_required_buffer_size + (2ULL * proto::k_async_transfer_size);
inline constexpr std::uint64_t k_rle_expansion_overhead_bytes = 512ULL * 1024ULL;
inline constexpr std::uint64_t k_transpose_chunk_overhead_bytes = storage::k_transpose_chunk_bytes;

struct MemoryBudget {
    std::uint64_t disk_bytes{0ULL};
    std::uint64_t channel_buffer_bytes{0ULL};
    std::uint64_t fixed_overhead_bytes{0ULL};
    std::uint64_t capture_memory_bytes{0ULL};
};

// 纯函数：计算 REQ-ARCH-06 落盘预算（samples*2）与采集内存预算。
[[nodiscard]] std::expected<MemoryBudget, cli::ErrorCode>
compute_memory_budget(std::uint64_t samples, std::uint8_t enabled_channel_count,
                      proto::CaptureMode mode) noexcept;

enum class RleMode : std::uint8_t {
    auto_select = 0U,
    on = 1U,
    off = 2U,
};

struct CaptureRequest {
    proto::CaptureMode mode{proto::CaptureMode::buffer};
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t samples{0ULL};
    std::uint16_t enabled_channel_mask{0xFFFFU};
    std::int64_t threshold_uv{proto::provisional::k_default_threshold_uv};
    std::array<proto::TriggerTerm, proto::k_channel_count> trigger_terms{};
    std::size_t trigger_term_count{0U};
    bool immediate_trigger{true};
    std::uint8_t pre_trigger_pct{10U};
    bool pre_trigger_specified{false};
    RleMode rle_mode{RleMode::auto_select};
    std::uint32_t timeout_ms{k_default_timeout_ms};
    std::uint64_t max_bytes{k_default_max_bytes};
    // Gate 3 C2 硬件 Stream 溢出注入（隐藏选项，默认关）：跳过 §4.6 的
    // rate×channels ≤ 320e6 带宽校验，让设备自身上报 order=6 溢出。
    bool stream_bandwidth_oversubscribe{false};
    // Gate 3 C2 硬件 Stream 溢出注入（隐藏选项，默认 0 = 不停读）：收到首批 order=1
    // 数据后停止读 IN 端点指定毫秒（绕开 2 s 空窗守卫），复现设备侧 order=6
    // payload[2]==1（DL16_PROTOCOL.md §12.3）。仅限 --mode stream。
    std::uint32_t stream_host_stall_ms{0U};
    std::string_view output_bin_path;
    std::string_view atk_cli_version{"0.1.0"};
    std::string_view timestamp_utc; // 为空时自动取当前 UTC 时间
};

struct CaptureError {
    static constexpr std::size_t k_max_text_len = 256U;

    cli::ErrorCode code{cli::ErrorCode::internal};
    std::array<char, k_max_text_len> message{};
    std::size_t message_len{0U};
    std::array<char, k_max_text_len> hint{};
    std::size_t hint_len{0U};

    [[nodiscard]] cli::ExitCode exit_code() const noexcept {
        return cli::exit_code_of(code);
    }

    [[nodiscard]] std::string_view message_view() const noexcept {
        return std::string_view{message.data(), message_len};
    }

    [[nodiscard]] std::string_view hint_view() const noexcept {
        return std::string_view{hint.data(), hint_len};
    }
};

struct ValidatedCaptureConfig {
    proto::CaptureMode mode{proto::CaptureMode::buffer};
    bool rle_enabled{false};
    bool immediate_trigger{true};
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t period_ns{0ULL};
    std::uint64_t samples{0ULL};
    std::uint64_t pre_trigger_depth{0ULL};
    std::uint8_t pre_trigger_pct{10U};
    std::uint16_t enabled_channel_mask{0U};
    std::array<std::uint8_t, proto::k_channel_count> enabled_channels{};
    std::uint8_t enabled_channel_count{0U};
    std::int64_t threshold_uv{0};
    std::int64_t actual_threshold_uv{0};
    double actual_threshold_v{0.0};
    std::array<std::uint8_t, proto::k_config_payload_len> config_payload{};
    std::array<std::uint8_t, proto::k_trigger_payload_len> trigger_payload{};
    std::uint32_t timeout_ms{k_default_timeout_ms};
    std::uint64_t max_bytes{k_default_max_bytes};
    // 隐藏选项透传（仅 Stream 热路径使用；见 CaptureRequest::stream_host_stall_ms）。
    std::uint32_t stream_host_stall_ms{0U};
    MemoryBudget budget{};
    std::string_view output_bin_path;
    std::string_view atk_cli_version;
    std::string_view timestamp_utc;

    [[nodiscard]] std::span<const std::uint8_t> enabled_channels_span() const noexcept {
        return std::span<const std::uint8_t>{enabled_channels}.first(enabled_channel_count);
    }
};

struct DeviceIdentity {
    static constexpr std::size_t k_max_fw_len = 16U;
    static constexpr std::size_t k_max_usb_len = 8U;
    static constexpr std::size_t k_max_path_len = 64U;

    std::array<char, proto::DeviceInfoReply::k_max_model_len> model{};
    std::size_t model_len{0U};
    std::uint8_t level{0U};
    std::array<char, k_max_fw_len> mcu_fw{};
    std::size_t mcu_fw_len{0U};
    std::array<char, k_max_fw_len> fpga_fw{};
    std::size_t fpga_fw_len{0U};
    std::array<char, k_max_usb_len> usb_speed{};
    std::size_t usb_speed_len{0U};
    std::array<char, k_max_path_len> usb_path{};
    std::size_t usb_path_len{0U};

    [[nodiscard]] std::string_view model_view() const noexcept {
        return std::string_view{model.data(), model_len};
    }
    [[nodiscard]] std::string_view mcu_fw_view() const noexcept {
        return std::string_view{mcu_fw.data(), mcu_fw_len};
    }
    [[nodiscard]] std::string_view fpga_fw_view() const noexcept {
        return std::string_view{fpga_fw.data(), fpga_fw_len};
    }
    [[nodiscard]] std::string_view usb_speed_view() const noexcept {
        return std::string_view{usb_speed.data(), usb_speed_len};
    }
    [[nodiscard]] std::string_view usb_path_view() const noexcept {
        return std::string_view{usb_path.data(), usb_path_len};
    }
};

struct CaptureResult {
    DeviceIdentity device{};
    bool triggered{false};
    std::uint64_t trigger_sample_index{0ULL};
    std::uint64_t captured_samples{0ULL};
    bool overflow{false};
    bool rle_enabled{false};
    std::uint64_t elapsed_ms{0ULL};
    double actual_threshold_v{0.0};
    std::array<char, storage::Sha256::k_hex_len> bin_sha256_hex{};
    bool files_written{false};
};

// [VALIDATE] 预校验采集参数与预算（不触碰任何 Transport）。
[[nodiscard]] std::expected<ValidatedCaptureConfig, CaptureError>
validate_capture_request(const CaptureRequest& request) noexcept;

// 计算 Stream 模式总超时（微秒）：max(--timeout-ms, ceil(samples/rate) + 2 s)。
[[nodiscard]] std::uint64_t compute_stream_total_timeout_us(std::uint64_t samples,
                                                            std::uint64_t rate_hz,
                                                            std::uint32_t timeout_ms) noexcept;

// 驱动完整采集流程：[VALIDATE] -> 预分配 -> [OPEN] -> SealGuard([CONFIGURE]..[READOUT]/[STREAMING])
// -> ABORT_AND_FLUSH -> [FINALIZE]（若 output_bin_path 非空则原子落盘）。
[[nodiscard]] std::expected<CaptureResult, CaptureError>
run_capture(const CaptureRequest& request, hal::Transport& transport, hal::Clock& clock) noexcept;

} // namespace atk::capture
