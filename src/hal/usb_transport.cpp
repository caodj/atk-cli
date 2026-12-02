#include "hal/usb_transport.hpp"

#include "hal/transport.hpp"
#include "hal/usb_path.hpp"
#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <libusb.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/time.h>
#include <thread>
#include <utility>
#include <vector>

namespace atk::hal {
namespace {

constexpr unsigned int k_async_transfer_timeout_ms = 500U; // REQ-HAL-04（500–1200 ms）
constexpr std::chrono::milliseconds k_cancel_wait{1000};   // REQ-HAL-01（1 s 内回调完成）
constexpr long k_event_poll_us = 100'000L;                 // 事件线程退出响应 ≤ 100 ms
constexpr std::size_t k_max_detail_len = 256U;
constexpr std::size_t k_max_serial_len = 64U;
constexpr std::size_t k_max_pool_waits = 4096U; // 单次 read 内空超时重提交的上限

[[nodiscard]] HalError map_libusb_error(int code) noexcept {
    switch (code) {
    case LIBUSB_ERROR_TIMEOUT:
        return HalError::timeout;
    case LIBUSB_ERROR_NO_DEVICE:
    case LIBUSB_ERROR_NOT_FOUND:
        return HalError::no_device;
    case LIBUSB_ERROR_BUSY:
        return HalError::device_busy;
    case LIBUSB_ERROR_ACCESS:
        return HalError::access_denied;
    default:
        return HalError::io_error;
    }
}

[[nodiscard]] HalError map_transfer_status(int status) noexcept {
    if (status == LIBUSB_TRANSFER_NO_DEVICE) {
        return HalError::no_device;
    }
    return HalError::io_error;
}

[[nodiscard]] int clamp_to_int(std::size_t value) noexcept {
    return static_cast<int>(
        std::min<std::size_t>(value, static_cast<std::size_t>(std::numeric_limits<int>::max())));
}

struct DeviceListGuard {
    libusb_device** list{nullptr};

    DeviceListGuard() = default;
    DeviceListGuard(const DeviceListGuard&) = delete;
    DeviceListGuard& operator=(const DeviceListGuard&) = delete;
    DeviceListGuard(DeviceListGuard&&) = delete;
    DeviceListGuard& operator=(DeviceListGuard&&) = delete;
    ~DeviceListGuard() {
        if (list != nullptr) {
            libusb_free_device_list(list, 1);
        }
    }
};

struct ContextGuard {
    libusb_context* context{nullptr};

    ContextGuard() = default;
    ContextGuard(const ContextGuard&) = delete;
    ContextGuard& operator=(const ContextGuard&) = delete;
    ContextGuard(ContextGuard&&) = delete;
    ContextGuard& operator=(ContextGuard&&) = delete;
    ~ContextGuard() {
        if (context != nullptr) {
            libusb_exit(context);
        }
    }
};

[[nodiscard]] bool is_dl16(libusb_device* device) noexcept {
    libusb_device_descriptor desc{};
    if (libusb_get_device_descriptor(device, &desc) != 0) {
        return false;
    }
    return desc.idVendor == proto::k_usb_vid && desc.idProduct == proto::k_usb_pid;
}

[[nodiscard]] std::optional<UsbPath> path_of(libusb_device* device) noexcept {
    std::array<std::uint8_t, k_max_usb_port_depth> ports{};
    const int depth = libusb_get_port_numbers(device, ports.data(), clamp_to_int(ports.size()));
    if (depth <= 0) {
        return std::nullopt;
    }
    return format_usb_path(
        libusb_get_bus_number(device),
        std::span<const std::uint8_t>{ports}.first(static_cast<std::size_t>(depth)));
}

[[nodiscard]] std::span<libusb_device*> as_span(libusb_device** list, ssize_t count) noexcept {
    if (list == nullptr || count <= 0) {
        return {};
    }
    return std::span<libusb_device*>{list, static_cast<std::size_t>(count)};
}

struct PoolSlot {
    libusb_transfer* transfer{nullptr};
    std::vector<std::uint8_t> buffer;
    UsbTransport::Impl* owner{nullptr};
    bool in_flight{false};
    bool done{false};
    int status{0};
    int actual_length{0};
};

} // namespace

struct UsbTransport::Impl {
    std::string path;
    std::string serial;
    std::array<char, k_max_detail_len> detail{};
    std::size_t detail_len{0U};
    libusb_context* context{nullptr};
    libusb_device_handle* handle{nullptr};
    bool interface_claimed{false};
    std::vector<PoolSlot> slots;
    std::vector<std::uint8_t> drain_scratch;
    std::size_t head{0U};
    bool pool_active{false};
    std::mutex mutex;
    std::condition_variable completion;
    std::atomic<bool> stop_events{false};
    std::thread event_thread;

    void set_detail(std::string_view what, int code) noexcept;
    [[nodiscard]] std::expected<void, HalError> open_device() noexcept;
    [[nodiscard]] std::expected<libusb_device*, HalError> find_device(libusb_device** list,
                                                                      ssize_t count) noexcept;
    void read_serial() noexcept;
    [[nodiscard]] std::expected<void, HalError> start_pool(std::size_t transfer_count) noexcept;
    [[nodiscard]] int submit(PoolSlot& slot) noexcept;
    void run_events() const noexcept;
    [[nodiscard]] std::expected<std::size_t, HalError> pool_read(std::span<std::uint8_t> buffer,
                                                                 std::uint32_t timeout_ms) noexcept;
    [[nodiscard]] std::expected<std::size_t, HalError> sync_read(std::span<std::uint8_t> buffer,
                                                                 std::uint32_t timeout_ms) noexcept;
    void cancel_pool() noexcept;
    void release_all() noexcept;
};

namespace {

// 签名由 libusb_transfer_cb_fn 固定，参数不能声明为 const。
// NOLINTNEXTLINE(misc-const-correctness)
void LIBUSB_CALL on_transfer_complete(libusb_transfer* transfer) {
    auto* slot = static_cast<PoolSlot*>(transfer->user_data);
    UsbTransport::Impl* owner = slot->owner;
    {
        const std::scoped_lock lock{owner->mutex};
        slot->in_flight = false;
        slot->done = true;
        slot->status = static_cast<int>(transfer->status);
        slot->actual_length = transfer->actual_length;
    }
    owner->completion.notify_all();
}

} // namespace

void UsbTransport::Impl::set_detail(std::string_view what, int code) noexcept {
    std::size_t pos = 0U;
    const auto append = [&](std::string_view text) noexcept {
        const std::size_t count = std::min(text.size(), detail.size() - pos);
        std::ranges::copy(text.substr(0U, count), std::span<char>{detail}.subspan(pos).begin());
        pos += count;
    };
    append(what);
    if (code != 0) {
        append(": ");
        append(libusb_error_name(code));
    }
    detail_len = pos;
}

std::expected<libusb_device*, HalError> UsbTransport::Impl::find_device(libusb_device** list,
                                                                        ssize_t count) noexcept {
    for (libusb_device* device : as_span(list, count)) {
        if (!is_dl16(device)) {
            continue;
        }
        const auto dev_path = path_of(device);
        if (dev_path.has_value() && dev_path->view() == path) {
            return device;
        }
    }
    set_detail("no ATK-DL16 found at the requested USB path", 0);
    return std::unexpected(HalError::no_device);
}

void UsbTransport::Impl::read_serial() noexcept {
    libusb_device_descriptor desc{};
    if (libusb_get_device_descriptor(libusb_get_device(handle), &desc) != 0 ||
        desc.iSerialNumber == 0U) {
        return;
    }
    std::array<unsigned char, k_max_serial_len> text{};
    const int len = libusb_get_string_descriptor_ascii(handle, desc.iSerialNumber, text.data(),
                                                       clamp_to_int(text.size()));
    if (len > 0) {
        const auto bytes =
            std::span<const unsigned char>{text}.first(static_cast<std::size_t>(len));
        serial.assign(bytes.begin(), bytes.end());
    }
}

std::expected<void, HalError> UsbTransport::Impl::open_device() noexcept {
    const int init_rc = libusb_init(&context);
    if (init_rc != 0) {
        context = nullptr;
        set_detail("libusb_init failed", init_rc);
        return std::unexpected(HalError::io_error);
    }
    DeviceListGuard guard{};
    const ssize_t count = libusb_get_device_list(context, &guard.list);
    if (count < 0) {
        set_detail("libusb_get_device_list failed", static_cast<int>(count));
        return std::unexpected(HalError::io_error);
    }
    const auto device = find_device(guard.list, count);
    if (!device.has_value()) {
        return std::unexpected(device.error());
    }
    const int open_rc = libusb_open(*device, &handle);
    if (open_rc != 0) {
        handle = nullptr;
        set_detail(open_rc == LIBUSB_ERROR_ACCESS
                       ? "permission denied opening ATK-DL16 (udev rule not applied?)"
                       : "libusb_open failed",
                   open_rc);
        return std::unexpected(map_libusb_error(open_rc));
    }
    read_serial();
    static_cast<void>(libusb_set_auto_detach_kernel_driver(handle, 1));
    const int claim_rc = libusb_claim_interface(handle, proto::k_usb_interface);
    if (claim_rc != 0) {
        set_detail(claim_rc == LIBUSB_ERROR_BUSY
                       ? "ATK-DL16 interface is busy (another process holds the device)"
                       : "libusb_claim_interface failed",
                   claim_rc);
        return std::unexpected(map_libusb_error(claim_rc));
    }
    interface_claimed = true;
    return {};
}

int UsbTransport::Impl::submit(PoolSlot& slot) noexcept {
    {
        const std::scoped_lock lock{mutex};
        slot.in_flight = true;
        slot.done = false;
    }
    const int submit_rc = libusb_submit_transfer(slot.transfer);
    if (submit_rc != 0) {
        const std::scoped_lock lock{mutex};
        slot.in_flight = false;
    }
    return submit_rc;
}

void UsbTransport::Impl::run_events() const noexcept {
    // 事件循环无固定迭代上限：由 stop_events 结束，每轮最多阻塞 k_event_poll_us。
    while (!stop_events.load(std::memory_order_acquire)) {
        timeval poll_tv{.tv_sec = 0, .tv_usec = k_event_poll_us};
        static_cast<void>(libusb_handle_events_timeout_completed(context, &poll_tv, nullptr));
    }
}

std::expected<void, HalError> UsbTransport::Impl::start_pool(std::size_t transfer_count) noexcept {
    if (!slots.empty()) {
        set_detail("acquisition transfer pool can only be started once per open", 0);
        return std::unexpected(HalError::io_error);
    }
    if (transfer_count == 0U) {
        set_detail("acquisition transfer pool size must be positive", 0);
        return std::unexpected(HalError::io_error);
    }
    slots.resize(transfer_count);
    for (PoolSlot& slot : slots) {
        slot.owner = this;
        slot.buffer.resize(proto::k_async_transfer_size);
        slot.transfer = libusb_alloc_transfer(0);
        if (slot.transfer == nullptr) {
            set_detail("libusb_alloc_transfer failed", 0);
            return std::unexpected(HalError::io_error);
        }
        libusb_fill_bulk_transfer(slot.transfer, handle, proto::k_endpoint_in, slot.buffer.data(),
                                  clamp_to_int(slot.buffer.size()), on_transfer_complete, &slot,
                                  k_async_transfer_timeout_ms);
    }
    stop_events.store(false, std::memory_order_release);
    event_thread = std::thread{[this] noexcept { run_events(); }};
    head = 0U;
    for (PoolSlot& slot : slots) {
        const int submit_rc = submit(slot);
        if (submit_rc != 0) {
            set_detail("libusb_submit_transfer failed", submit_rc);
            pool_active = true; // 让 cancel_pool 回收已提交的传输
            return std::unexpected(map_libusb_error(submit_rc));
        }
    }
    pool_active = true;
    return {};
}

std::expected<std::size_t, HalError>
UsbTransport::Impl::pool_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms};
    for (std::size_t wait = 0U; wait < k_max_pool_waits; ++wait) {
        PoolSlot& slot = slots.at(head);
        {
            std::unique_lock lock{mutex};
            if (!completion.wait_until(lock, deadline, [&slot] { return slot.done; })) {
                return std::unexpected(HalError::timeout);
            }
        }
        // 已完成的槽不在途，事件线程不会再写它，可在锁外读取。
        const int status = slot.status;
        const auto actual = static_cast<std::size_t>(std::max(slot.actual_length, 0));
        if (status != LIBUSB_TRANSFER_COMPLETED && status != LIBUSB_TRANSFER_TIMED_OUT) {
            set_detail("asynchronous bulk IN transfer failed", 0);
            return std::unexpected(map_transfer_status(status));
        }
        std::ranges::copy(std::span<const std::uint8_t>{slot.buffer}.first(actual), buffer.begin());
        const int submit_rc = submit(slot);
        head = (head + 1U) % slots.size();
        if (submit_rc != 0) {
            set_detail("libusb_submit_transfer failed", submit_rc);
            return std::unexpected(map_libusb_error(submit_rc));
        }
        // 超时且无数据：继续等下一个槽；完成态的 0 长度包按"空包"返回。
        if (actual > 0U || status == LIBUSB_TRANSFER_COMPLETED) {
            return actual;
        }
    }
    return std::unexpected(HalError::timeout);
}

std::expected<std::size_t, HalError>
UsbTransport::Impl::sync_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) noexcept {
    int transferred = 0;
    const int read_rc = libusb_bulk_transfer(handle, proto::k_endpoint_in, buffer.data(),
                                             clamp_to_int(buffer.size()), &transferred, timeout_ms);
    if (read_rc == 0 || (read_rc == LIBUSB_ERROR_TIMEOUT && transferred > 0)) {
        return static_cast<std::size_t>(std::max(transferred, 0));
    }
    if (read_rc != LIBUSB_ERROR_TIMEOUT) {
        set_detail("synchronous bulk IN transfer failed", read_rc);
    }
    return std::unexpected(map_libusb_error(read_rc));
}

void UsbTransport::Impl::cancel_pool() noexcept {
    if (!pool_active) {
        return;
    }
    pool_active = false;
    for (const PoolSlot& slot : slots) {
        bool in_flight = false;
        {
            const std::scoped_lock lock{mutex};
            in_flight = slot.in_flight;
        }
        if (in_flight) {
            static_cast<void>(libusb_cancel_transfer(slot.transfer));
        }
    }
    std::unique_lock lock{mutex};
    const bool settled = completion.wait_for(lock, k_cancel_wait, [this] {
        return std::ranges::none_of(slots, [](const PoolSlot& slot) { return slot.in_flight; });
    });
    if (!settled) {
        set_detail("timed out waiting for cancelled transfers", 0);
    }
}

void UsbTransport::Impl::release_all() noexcept {
    cancel_pool();
    if (event_thread.joinable()) {
        stop_events.store(true, std::memory_order_release);
        event_thread.join();
    }
    for (PoolSlot& slot : slots) {
        // 取消超时仍在途的传输不能释放（回调可能稍后访问），宁可泄漏。
        if (slot.transfer != nullptr && !slot.in_flight) {
            libusb_free_transfer(slot.transfer);
        }
        slot.transfer = nullptr;
    }
    slots.clear();
    head = 0U;
    if (interface_claimed) {
        static_cast<void>(libusb_release_interface(handle, proto::k_usb_interface));
        interface_claimed = false;
    }
    if (handle != nullptr) {
        libusb_close(handle);
        handle = nullptr;
    }
    if (context != nullptr) {
        libusb_exit(context);
        context = nullptr;
    }
}

UsbTransport::UsbTransport(std::string_view usb_path) noexcept : impl_{std::make_unique<Impl>()} {
    impl_->path.assign(usb_path);
}

UsbTransport::~UsbTransport() {
    impl_->release_all();
}

std::expected<void, HalError> UsbTransport::open() noexcept {
    if (impl_->handle != nullptr) {
        return {};
    }
    auto res = impl_->open_device();
    if (res.has_value()) {
        impl_->drain_scratch.resize(proto::k_async_transfer_size);
    } else {
        impl_->release_all();
    }
    return res;
}

std::expected<void, HalError> UsbTransport::close() noexcept {
    impl_->release_all();
    return {};
}

std::expected<void, HalError> UsbTransport::write(std::span<const std::uint8_t> data,
                                                  std::uint32_t timeout_ms) noexcept {
    if (impl_->handle == nullptr) {
        return std::unexpected(HalError::not_open);
    }
    int transferred = 0;
    // libusb 的 OUT 缓冲参数不是 const，但批量 OUT 只读不写。
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    auto* bytes = const_cast<std::uint8_t*>(data.data());
    const int write_rc = libusb_bulk_transfer(impl_->handle, proto::k_endpoint_out, bytes,
                                              clamp_to_int(data.size()), &transferred, timeout_ms);
    if (write_rc != 0) {
        impl_->set_detail("bulk OUT transfer failed", write_rc);
        return std::unexpected(map_libusb_error(write_rc));
    }
    if (static_cast<std::size_t>(transferred) != data.size()) {
        impl_->set_detail("short bulk OUT transfer", 0);
        return std::unexpected(HalError::io_error);
    }
    return {};
}

std::expected<std::size_t, HalError> UsbTransport::read(std::span<std::uint8_t> buffer,
                                                        std::uint32_t timeout_ms) noexcept {
    if (impl_->handle == nullptr) {
        return std::unexpected(HalError::not_open);
    }
    if (impl_->pool_active) {
        if (buffer.size() < proto::k_async_transfer_size) {
            impl_->set_detail("read buffer smaller than one transfer (16 KiB)", 0);
            return std::unexpected(HalError::buffer_too_small);
        }
        return impl_->pool_read(buffer, timeout_ms);
    }
    return impl_->sync_read(buffer, timeout_ms);
}

void UsbTransport::cancel_all() noexcept {
    impl_->cancel_pool();
}

std::expected<void, HalError> UsbTransport::drain(std::uint32_t read_timeout_ms,
                                                  std::size_t max_reads) noexcept {
    for (std::size_t iter = 0U; iter < max_reads; ++iter) {
        const auto res = read(impl_->drain_scratch, read_timeout_ms);
        if (!res.has_value()) {
            if (res.error() == HalError::timeout) {
                return {};
            }
            return std::unexpected(res.error());
        }
        if (*res == 0U) {
            return {};
        }
    }
    return {};
}

std::expected<void, HalError> UsbTransport::begin_acquisition(std::size_t transfer_count) noexcept {
    if (impl_->handle == nullptr) {
        return std::unexpected(HalError::not_open);
    }
    if (impl_->pool_active) {
        return {};
    }
    return impl_->start_pool(transfer_count);
}

std::expected<void, HalError> UsbTransport::clear_halt() noexcept {
    if (impl_->handle == nullptr) {
        return std::unexpected(HalError::not_open);
    }
    impl_->cancel_pool();
    for (const std::uint8_t endpoint : {proto::k_endpoint_in, proto::k_endpoint_out}) {
        const int halt_rc = libusb_clear_halt(impl_->handle, endpoint);
        if (halt_rc != 0) {
            impl_->set_detail("libusb_clear_halt failed", halt_rc);
            return std::unexpected(map_libusb_error(halt_rc));
        }
    }
    return {};
}

std::expected<void, HalError> UsbTransport::usb_reset() noexcept {
    if (impl_->handle == nullptr) {
        return std::unexpected(HalError::not_open);
    }
    impl_->cancel_pool();
    const int reset_rc = libusb_reset_device(impl_->handle);
    // NOT_FOUND 表示复位后设备重新枚举，句柄失效但复位本身已生效。
    if (reset_rc != 0 && reset_rc != LIBUSB_ERROR_NOT_FOUND) {
        impl_->set_detail("libusb_reset_device failed", reset_rc);
        return std::unexpected(map_libusb_error(reset_rc));
    }
    return {};
}

std::string_view UsbTransport::device_usb_path() const noexcept {
    return impl_->path;
}

std::string_view UsbTransport::last_error_detail() const noexcept {
    return std::string_view{impl_->detail.data(), impl_->detail_len};
}

std::string_view UsbTransport::usb_serial() const noexcept {
    return impl_->serial;
}

std::expected<std::vector<UsbDeviceEntry>, HalError> enumerate_usb_devices() noexcept {
    ContextGuard ctx_guard{};
    if (libusb_init(&ctx_guard.context) != 0) {
        ctx_guard.context = nullptr;
        return std::unexpected(HalError::io_error);
    }
    DeviceListGuard list_guard{};
    const ssize_t count = libusb_get_device_list(ctx_guard.context, &list_guard.list);
    if (count < 0) {
        return std::unexpected(HalError::io_error);
    }
    std::vector<UsbDeviceEntry> entries;
    for (libusb_device* device : as_span(list_guard.list, count)) {
        const auto dev_path = is_dl16(device) ? path_of(device) : std::nullopt;
        if (!dev_path.has_value()) {
            continue;
        }
        entries.push_back(UsbDeviceEntry{
            .usb_path = std::string{dev_path->view()},
            .bus = libusb_get_bus_number(device),
            .address = libusb_get_device_address(device),
        });
    }
    std::ranges::sort(entries, {}, &UsbDeviceEntry::usb_path);
    return entries;
}

} // namespace atk::hal
