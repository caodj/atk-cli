#pragma once

// ============================================================================
// CLI 子命令分发与可注入设备/传输工厂（SPEC §5）
//
// - main.cpp 仅转发至 run_cli()，所有子命令均可在单测中通过注入
//   TransportFactory 与 std::FILE* 流做离线验证；
// - 默认工厂：open_usb 按 USB 端口路径解析设备（SPEC §5.2 第 0 条）并构造 libusb 传输层；
//   list_devices 逐台握手识别，失败只标记 accessible=false；open_replay 加载 .frames 文件。
// ============================================================================

#include "capture/capture.hpp"
#include "cli/exit_code.hpp"
#include "hal/clock.hpp"
#include "hal/transport.hpp"

#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace atk::cli {

enum class LogLevel : std::uint8_t {
    error = 0U,
    warn = 1U,
    info = 2U,
    debug = 3U,
};

struct ListedDevice {
    std::string usb_path;
    std::uint8_t bus{0U};
    std::uint8_t address{0U};
    std::string usb_serial;
    std::string model;
    std::uint8_t level{0U};
    std::string mcu_fw;
    std::string fpga_fw;
    std::string usb_speed;
    bool accessible{false};
    std::string reason;
};

// 成员声明顺序有意保持 clock 在前、transport 在后，确保析构时先销毁引用 clock 的 transport。
struct TransportSession {
    std::unique_ptr<hal::Clock> clock;
    std::unique_ptr<hal::Transport> transport;
};

class TransportFactory {
  public:
    virtual ~TransportFactory() = default;

    TransportFactory(const TransportFactory&) = delete;
    TransportFactory& operator=(const TransportFactory&) = delete;
    TransportFactory(TransportFactory&&) = delete;
    TransportFactory& operator=(TransportFactory&&) = delete;

    [[nodiscard]] virtual std::expected<TransportSession, capture::CaptureError>
    open_usb(std::string_view device_path) noexcept = 0;

    [[nodiscard]] virtual std::expected<TransportSession, capture::CaptureError>
    open_replay(std::string_view replay_path) noexcept = 0;

    [[nodiscard]] virtual std::expected<std::vector<ListedDevice>, capture::CaptureError>
    list_devices() noexcept = 0;

  protected:
    TransportFactory() = default;
};

class DefaultTransportFactory final : public TransportFactory {
  public:
    [[nodiscard]] std::expected<TransportSession, capture::CaptureError>
    open_usb(std::string_view device_path) noexcept override;

    [[nodiscard]] std::expected<TransportSession, capture::CaptureError>
    open_replay(std::string_view replay_path) noexcept override;

    [[nodiscard]] std::expected<std::vector<ListedDevice>, capture::CaptureError>
    list_devices() noexcept override;
};

struct CliContext {
    TransportFactory* factory{nullptr};
    std::FILE* out{stdout};
    std::FILE* err{stderr};
    std::string_view version{"0.1.0"};
    bool install_signal_handlers{true};
};

[[nodiscard]] ExitCode run_cli(std::span<const std::string_view> args,
                               const CliContext& ctx) noexcept;

[[nodiscard]] ExitCode run_cli(std::span<char* const> args, const CliContext& ctx) noexcept;

} // namespace atk::cli
