#pragma once

// ============================================================================
// 流式分块转置与双文件原子落盘（SPEC REQ-STOR-01/02/03）
//
// - 复用调用方预分配的固定 1 MiB 转置分块缓冲，调用 proto::transpose_chunk
//   逐块写入 <bin>.tmp 并流式计算 SHA-256；
// - 校验总字节数 == captured_samples * 2 -> 经 core::sync_file 同步落盘 -> rename 为 <bin>；
// - 随后写 <bin>.meta.json.tmp -> 经 core::sync_file 同步落盘 -> rename 为 <bin>.meta.json；
// - 任何失败或中断均清理 .tmp，且绝不残留无 .meta.json 伴随的 .bin 文件。
// ============================================================================

#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/sha256.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

namespace atk::storage {

inline constexpr std::size_t k_transpose_chunk_bytes =
    std::size_t{1024U} * std::size_t{1024U}; // 1 MiB (REQ-ARCH-06)
inline constexpr std::size_t k_transpose_chunk_samples =
    k_transpose_chunk_bytes / sizeof(std::uint16_t);

enum class StorageError : std::uint8_t {
    invalid_argument,
    transpose_failed,
    open_failed,
    write_failed,
    sync_failed,
    rename_failed,
    size_mismatch,
    json_failed,
    interrupted,
};

[[nodiscard]] constexpr std::string_view to_string(StorageError err) noexcept {
    switch (err) {
    case StorageError::invalid_argument:
        return "invalid_argument";
    case StorageError::transpose_failed:
        return "transpose_failed";
    case StorageError::open_failed:
        return "open_failed";
    case StorageError::write_failed:
        return "write_failed";
    case StorageError::sync_failed:
        return "sync_failed";
    case StorageError::rename_failed:
        return "rename_failed";
    case StorageError::size_mismatch:
        return "size_mismatch";
    case StorageError::json_failed:
        return "json_failed";
    case StorageError::interrupted:
        return "interrupted";
    }
    return "unknown_storage_error";
}

struct DeviceMetadataView {
    std::string_view model;
    std::uint8_t level{0U};
    std::string_view mcu_fw;
    std::string_view fpga_fw;
    std::string_view usb;
    std::string_view usb_path;
};

struct CaptureMetaParams {
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t captured_samples{0ULL};
    std::uint64_t trigger_sample_index{0ULL};
    bool triggered{false};
    std::span<const std::uint8_t> enabled_channels;
    double threshold_v{0.0};
    double actual_threshold_v{0.0};
    proto::CaptureMode mode{proto::CaptureMode::buffer};
    bool rle_enabled{false};
    bool overflow{false};
    DeviceMetadataView device{};
    std::string_view timestamp_utc; // 为空时自动取当前 UTC ISO-8601 时间
    std::string_view atk_cli_version;
};

// 可选观察/故障注入钩子（默认 nullptr；测试用于验证写入顺序与原子性清理）。
// 回调返回 false 表示模拟该阶段失败。
struct WriteHooks {
    bool (*before_bin_rename)(void* context) noexcept{nullptr};
    bool (*after_bin_rename)(void* context) noexcept{nullptr};
    bool (*before_meta_rename)(void* context) noexcept{nullptr};
    void* context{nullptr};
};

struct WriteResult {
    std::array<char, Sha256::k_hex_len> bin_sha256_hex{};
    std::uint64_t bin_bytes_written{0ULL};

    [[nodiscard]] std::string_view sha256_view() const noexcept {
        return std::string_view{bin_sha256_hex.data(), bin_sha256_hex.size()};
    }
};

// 生成当前 UTC ISO-8601 时间戳（"YYYY-MM-DDTHH:MM:SSZ"，固定 20 字节）。
[[nodiscard]] std::array<char, 20U> format_current_utc_iso8601() noexcept;

// 执行流式分块转置 + SHA-256 + 双文件原子落盘（REQ-STOR-01/02/03）。
[[nodiscard]] std::expected<WriteResult, StorageError>
write_capture_files(std::string_view bin_path,
                    const std::array<proto::ChannelBitStream, proto::k_channel_count>& streams,
                    const CaptureMetaParams& meta, std::span<std::uint16_t> chunk_buffer,
                    const WriteHooks* hooks = nullptr) noexcept;

} // namespace atk::storage
