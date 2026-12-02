#pragma once

// ============================================================================
// 受限 .meta.json 读取器与流式采集输入校验器（SPEC REQ-ARCH-03、REQ-STOR-02/03/04）
//
// - 仅手写解析 capture_writer 写出的受限 .meta.json 格式（无第三方 JSON 库、无递归）；
// - 打开 <bin> 前后依次校验：伴随 .meta.json 存在且格式合法、trigger_sample_index 合法、
//   <bin> 文件长度严格等于 captured_samples * 2、以及流式 SHA-256（--no-verify 可跳过）；
// - 按固定分块流式读取 u16 LE 采样，绝不将整个大 .bin 文件一次性载入内存。
// ============================================================================

#include "proto/codec.hpp"
#include "proto/constants.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace atk::storage {

inline constexpr std::size_t k_stream_read_chunk_samples = 32768U; // 64 KiB 固定读块
inline constexpr std::size_t k_max_meta_file_bytes = 65536U;       // 64 KiB .meta.json 上限

enum class ReadError : std::uint8_t {
    invalid_argument,
    bin_open_failed,
    bin_read_failed,
    meta_missing,
    meta_read_failed,
    meta_malformed,
    size_mismatch,
    trigger_index_out_of_range,
    sha256_mismatch,
};

[[nodiscard]] constexpr std::string_view to_string(ReadError err) noexcept {
    switch (err) {
    case ReadError::invalid_argument:
        return "invalid_argument";
    case ReadError::bin_open_failed:
        return "bin_open_failed";
    case ReadError::bin_read_failed:
        return "bin_read_failed";
    case ReadError::meta_missing:
        return "meta_missing";
    case ReadError::meta_read_failed:
        return "meta_read_failed";
    case ReadError::meta_malformed:
        return "meta_malformed";
    case ReadError::size_mismatch:
        return "size_mismatch";
    case ReadError::trigger_index_out_of_range:
        return "trigger_index_out_of_range";
    case ReadError::sha256_mismatch:
        return "sha256_mismatch";
    }
    return "unknown_read_error";
}

[[nodiscard]] constexpr std::string_view describe_read_error(ReadError err) noexcept {
    switch (err) {
    case ReadError::invalid_argument:
        return "invalid input path";
    case ReadError::bin_open_failed:
        return "failed to open input .bin file";
    case ReadError::bin_read_failed:
        return "failed to read input .bin file";
    case ReadError::meta_missing:
        return "missing companion .meta.json file";
    case ReadError::meta_read_failed:
        return "failed to read companion .meta.json file";
    case ReadError::meta_malformed:
        return "malformed or invalid .meta.json file";
    case ReadError::size_mismatch:
        return "input .bin file size does not equal captured_samples * 2";
    case ReadError::trigger_index_out_of_range:
        return "trigger_sample_index is out of range for captured_samples";
    case ReadError::sha256_mismatch:
        return "input .bin SHA-256 digest does not match bin_sha256 in .meta.json";
    }
    return "corrupt input capture";
}

struct DeviceMetadata {
    std::string model;
    std::uint8_t level{0U};
    std::string mcu_fw;
    std::string fpga_fw;
    std::string usb;
    std::string usb_path;
};

struct CaptureMetadata {
    std::string format;
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t period_ns{0ULL};
    std::uint64_t captured_samples{0ULL};
    std::uint64_t trigger_sample_index{0ULL};
    bool triggered{false};
    std::array<std::uint8_t, proto::k_channel_count> enabled_channels{};
    std::uint8_t enabled_channel_count{0U};
    std::uint16_t enabled_channel_mask{0U};
    double threshold_v{0.0};
    double actual_threshold_v{0.0};
    proto::CaptureMode mode{proto::CaptureMode::buffer};
    bool rle_enabled{false};
    bool overflow{false};
    DeviceMetadata device{};
    std::string timestamp_utc;
    std::string bin_sha256;
    std::string atk_cli_version;

    [[nodiscard]] std::span<const std::uint8_t> enabled_channels_span() const noexcept {
        return std::span<const std::uint8_t>{enabled_channels}.first(enabled_channel_count);
    }
};

// 解析受限格式的 .meta.json 文本（不含文件系统校验）。
[[nodiscard]] std::expected<CaptureMetadata, ReadError>
parse_meta_json(std::string_view json_text) noexcept;

// 已校验并打开的流式采样输入句柄（RAII 持有 FILE*）。
class CaptureInput {
  public:
    CaptureInput() noexcept = default;
    ~CaptureInput() noexcept;

    CaptureInput(const CaptureInput&) = delete;
    CaptureInput& operator=(const CaptureInput&) = delete;
    CaptureInput(CaptureInput&& other) noexcept;
    CaptureInput& operator=(CaptureInput&& other) noexcept;

    [[nodiscard]] const CaptureMetadata& metadata() const noexcept {
        return meta_;
    }

    // 定位到指定采样序号（允许等于 captured_samples 表示 EOF）。
    [[nodiscard]] std::expected<void, ReadError> seek_sample(std::uint64_t sample_index) noexcept;

    // 从当前游标顺序读取最多 dst.size() 个采样到 dst（自动处理主机字节序）。
    [[nodiscard]] std::expected<std::size_t, ReadError>
    read_samples(std::span<std::uint16_t> dst) noexcept;

    // 定位并读取单个采样。
    [[nodiscard]] std::expected<std::uint16_t, ReadError>
    read_sample_at(std::uint64_t sample_index) noexcept;

  private:
    friend std::expected<CaptureInput, ReadError>
    open_capture_input(std::string_view bin_path, bool verify_sha256) noexcept;

    CaptureMetadata meta_{};
    std::FILE* file_{nullptr};
    std::uint64_t cursor_sample_{0ULL};
};

// 打开并按 REQ-STOR-03/04 校验 <bin_path> 与 <bin_path>.meta.json。
[[nodiscard]] std::expected<CaptureInput, ReadError>
open_capture_input(std::string_view bin_path, bool verify_sha256 = true) noexcept;

} // namespace atk::storage
