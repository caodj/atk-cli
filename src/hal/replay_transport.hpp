#pragma once

// ============================================================================
// 离线回放 Transport（SPEC REQ-ARCH-07、tests/replay/fixtures/README.md §3）
//
// - 支持从 .frames 文本文件预加载并完整校验，或由内存记录表 / 生成器回调驱动；
// - 在采集热路径（SealGuard）内零堆分配：OUT 写记录与诊断文本均使用预分配固定容量缓冲；
// - 严格检查 OUT 线上字节匹配与关闭时全量消费，粘滞记录任何不匹配。
// ============================================================================

#include "hal/clock.hpp"
#include "hal/transport.hpp"
#include "proto/constants.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace atk::hal {

enum class Direction : std::uint8_t {
    out = 0U,
    in = 1U,
};

struct ReplayRecord {
    std::uint64_t t_us{0ULL};
    Direction direction{Direction::in};
    std::uint8_t endpoint{0U};
    std::int32_t status{0};
    std::vector<std::uint8_t> payload;
};

struct ReplayParseError {
    static constexpr std::size_t k_max_message_len = 192U;

    std::size_t line_number{0U};
    std::array<char, k_max_message_len> message{};
    std::size_t message_len{0U};

    [[nodiscard]] std::string_view message_view() const noexcept {
        return std::string_view{message.data(), message_len};
    }
};

// 解析与校验整个 .frames 文本（在采集启动前执行）。
[[nodiscard]] std::expected<std::vector<ReplayRecord>, ReplayParseError>
parse_frames_text(std::string_view content) noexcept;

// 从文件加载并校验全部 .frames 记录（在采集启动前执行）。
[[nodiscard]] std::expected<std::vector<ReplayRecord>, ReplayParseError>
load_frames_file(const char* path) noexcept;

struct RecordedOut {
    std::array<std::uint8_t, proto::k_fpga_block_size> bytes{};
    std::size_t size{0U};

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return std::span<const std::uint8_t>{bytes}.first(size);
    }
};

// 内存动态生成器接口（用于大样本/信号/超时场景，热路径零堆分配）。
class ReplayGenerator {
public:
    virtual ~ReplayGenerator() = default;

    ReplayGenerator(const ReplayGenerator&) = delete;
    ReplayGenerator& operator=(const ReplayGenerator&) = delete;
    ReplayGenerator(ReplayGenerator&&) = delete;
    ReplayGenerator& operator=(ReplayGenerator&&) = delete;

    [[nodiscard]] virtual std::expected<void, HalError>
    on_write(std::span<const std::uint8_t> data) noexcept = 0;

    [[nodiscard]] virtual std::expected<std::size_t, HalError>
    on_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept = 0;

    [[nodiscard]] virtual std::expected<void, HalError> on_close() noexcept {
        return {};
    }

protected:
    ReplayGenerator() = default;
};

class ReplayTransport final : public Transport {
public:
    static constexpr std::size_t k_max_recorded_outs = 32U;
    static constexpr std::size_t k_max_detail_len = 256U;

    ReplayTransport(std::vector<ReplayRecord> records, VirtualClock& clock) noexcept;
    ReplayTransport(ReplayGenerator& generator, VirtualClock& clock) noexcept;

    [[nodiscard]] std::expected<void, HalError> open() noexcept override;
    [[nodiscard]] std::expected<void, HalError> close() noexcept override;

    [[nodiscard]] std::expected<void, HalError>
    write(std::span<const std::uint8_t> data, std::uint32_t timeout_ms) noexcept override;

    [[nodiscard]] std::expected<std::size_t, HalError>
    read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept override;

    void cancel_all() noexcept override;

    [[nodiscard]] std::expected<void, HalError>
    drain(std::uint32_t read_timeout_ms, std::size_t max_reads) noexcept override;

    [[nodiscard]] std::string_view device_usb_path() const noexcept override;
    [[nodiscard]] std::string_view last_error_detail() const noexcept override;

    [[nodiscard]] std::span<const RecordedOut> recorded_outs() const noexcept {
        return recorded_outs_;
    }

    [[nodiscard]] std::size_t out_write_count() const noexcept {
        return out_write_count_;
    }

    [[nodiscard]] std::size_t consumed_records() const noexcept {
        return cursor_;
    }

    [[nodiscard]] std::size_t total_records() const noexcept {
        return records_.size();
    }

    [[nodiscard]] bool has_mismatch() const noexcept {
        return mismatch_;
    }

    [[nodiscard]] bool was_opened() const noexcept {
        return opened_once_;
    }

private:
    void set_detail(std::string_view text) noexcept;
    void record_out_write(std::span<const std::uint8_t> data) noexcept;

    std::vector<ReplayRecord> records_;
    ReplayGenerator* generator_{nullptr};
    VirtualClock* clock_{nullptr};
    std::vector<RecordedOut> recorded_outs_;
    std::vector<std::uint8_t> drain_scratch_;
    std::size_t cursor_{0U};
    std::size_t out_write_count_{0U};
    bool is_open_{false};
    bool opened_once_{false};
    bool mismatch_{false};
    std::array<char, k_max_detail_len> detail_{};
    std::size_t detail_len_{0U};
};

// --- 测试辅助：检查已录制的 OUT 帧 ---

// 检查录制的 OUT 序列中是否包含指定 FPGA 指令码（2048 字节交织帧反交织后匹配）。
[[nodiscard]] bool recorded_contains_fpga_opcode(std::span<const RecordedOut> outs,
                                                 std::uint8_t opcode) noexcept;

// 检查录制的 OUT 序列中是否包含指定 MCU 原始指令（可选匹配首个参数字节 args[0]）。
[[nodiscard]] bool recorded_contains_mcu_cmd(std::span<const RecordedOut> outs,
                                             std::uint8_t opcode,
                                             std::optional<std::uint8_t> arg0 = std::nullopt) noexcept;

// 从单条 FPGA OUT 录制帧中反交织并提取指定指令码的载荷（返回写入 out_payload 的长度）。
[[nodiscard]] std::optional<std::size_t>
extract_fpga_out_payload(const RecordedOut& record, std::uint8_t expected_opcode,
                         std::span<std::uint8_t> out_payload) noexcept;

} // namespace atk::hal
