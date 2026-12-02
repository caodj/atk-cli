#pragma once

// ============================================================================
// CLI 子命令共享内部工具（仅限 src/cli/*.cpp 包含）
// ============================================================================

#include "analyze/analyze.hpp"
#include "capture/capture.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
#include "cli/json_writer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace atk::cli::detail {

struct OutputConfig {
    bool json{false};
    LogLevel log_level{LogLevel::warn};
    std::FILE* out{stdout};
    std::FILE* err{stderr};
};

[[nodiscard]] inline std::string_view arg_at(std::span<const std::string_view> args,
                                             std::size_t idx) noexcept {
    return args.subspan(idx, 1U).front();
}

void write_text(std::string_view text, std::FILE* stream) noexcept;

[[nodiscard]] capture::CaptureError make_error(ErrorCode code, std::string_view message,
                                               std::string_view hint = {}) noexcept;

void log_line(const OutputConfig& cfg, LogLevel level, std::string_view message) noexcept;

void emit_error(const OutputConfig& cfg, std::string_view command,
                const capture::CaptureError& error) noexcept;

[[nodiscard]] std::expected<LogLevel, capture::CaptureError>
parse_log_level(std::string_view value) noexcept;

void scan_common_flags(std::span<const std::string_view> args, bool& has_json,
                       bool& has_help) noexcept;

void split_option(std::string_view arg, std::string_view& name,
                  std::optional<std::string_view>& inline_val) noexcept;

[[nodiscard]] std::expected<std::string_view, capture::CaptureError>
consume_option_value(std::span<const std::string_view> args, std::size_t& idx,
                     std::optional<std::string_view> inline_val,
                     std::string_view opt_name) noexcept;

[[nodiscard]] std::expected<void, capture::CaptureError>
reject_flag_value(std::optional<std::string_view> inline_val, std::string_view opt_name) noexcept;

void append_int(std::string& dst, std::int64_t value) noexcept;
void append_uint(std::string& dst, std::uint64_t value) noexcept;
void append_double(std::string& dst, double value) noexcept;

void write_device_json(JsonWriter& writer, const capture::DeviceIdentity& device) noexcept;

void write_channel_stats_map_json(JsonWriter& writer, std::string_view field_name,
                                  std::span<const analyze::ChannelStats> channels) noexcept;

void write_channel_stats_text(const OutputConfig& cfg,
                              std::span<const analyze::ChannelStats> channels) noexcept;

[[nodiscard]] ExitCode run_capture_command(std::span<const std::string_view> args,
                                           const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_stats_command(std::span<const std::string_view> args,
                                         const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_inspect_command(std::span<const std::string_view> args,
                                           const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_export_command(std::span<const std::string_view> args,
                                          const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_list_command(std::span<const std::string_view> args,
                                        const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_reset_command(std::span<const std::string_view> args,
                                         const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_pwm_command(std::span<const std::string_view> args,
                                       const CliContext& ctx) noexcept;

} // namespace atk::cli::detail
