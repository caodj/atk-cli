#pragma once

// ============================================================================
// 最小 JSON 写出器（SPEC REQ-ARCH-03、REQ-CLI-01）
//
// 支持写入调用方固定缓冲（std::span<char>）或 std::FILE*；零堆分配，仅用 C stdio。
// 支持对象、数组、转义字符串、有符号/无符号整数、浮点、布尔与 null。
// ============================================================================

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

namespace atk::cli {

class JsonWriter {
public:
    static constexpr std::size_t k_max_nesting = 32U;

    explicit JsonWriter(std::FILE* stream) noexcept;
    explicit JsonWriter(std::span<char> buffer) noexcept;

    void begin_object() noexcept;
    void end_object() noexcept;
    void begin_array() noexcept;
    void end_array() noexcept;

    void key(std::string_view name) noexcept;

    void null_value() noexcept;
    void bool_value(bool value) noexcept;
    void int_value(std::int64_t value) noexcept;
    void uint_value(std::uint64_t value) noexcept;
    void double_value(double value) noexcept;
    void string_value(std::string_view value) noexcept;

    void field_null(std::string_view name) noexcept;
    void field_bool(std::string_view name, bool value) noexcept;
    void field_int(std::string_view name, std::int64_t value) noexcept;
    void field_uint(std::string_view name, std::uint64_t value) noexcept;
    void field_double(std::string_view name, double value) noexcept;
    void field_string(std::string_view name, std::string_view value) noexcept;

    void newline() noexcept;

    [[nodiscard]] bool ok() const noexcept {
        return !failed_;
    }

    [[nodiscard]] std::size_t bytes_written() const noexcept {
        return written_;
    }

    // 仅在写入固定缓冲模式下有效，返回已写入的视图。
    [[nodiscard]] std::string_view written_view() const noexcept {
        return std::string_view{buffer_.data(), written_};
    }

private:
    enum class ContainerKind : std::uint8_t {
        object,
        array,
    };

    struct Frame {
        ContainerKind kind{ContainerKind::object};
        bool has_items{false};
        bool expect_value{false};
    };

    void write_raw(std::string_view text) noexcept;
    void write_char(char ch) noexcept;
    void write_escaped_string(std::string_view text) noexcept;
    void prepare_value() noexcept;

    std::FILE* stream_{nullptr};
    std::span<char> buffer_;
    std::size_t written_{0U};
    std::array<Frame, k_max_nesting> stack_{};
    std::size_t depth_{0U};
    bool root_written_{false};
    bool failed_{false};
};

} // namespace atk::cli
