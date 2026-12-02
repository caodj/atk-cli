#include "cli/json_writer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <system_error>

namespace atk::cli {
namespace {

constexpr std::string_view k_hex_digits = "0123456789abcdef";

} // namespace

JsonWriter::JsonWriter(std::FILE* stream) noexcept : stream_(stream) {
    if (stream_ == nullptr) {
        failed_ = true;
    }
}

JsonWriter::JsonWriter(std::span<char> buffer) noexcept : buffer_(buffer) {}

void JsonWriter::write_raw(std::string_view text) noexcept {
    if (failed_ || text.empty()) {
        return;
    }
    if (stream_ != nullptr) {
        const std::size_t count = std::fwrite(text.data(), 1U, text.size(), stream_);
        written_ += count;
        if (count != text.size()) {
            failed_ = true;
        }
        return;
    }

    if (text.size() > buffer_.size() - written_) {
        failed_ = true;
        return;
    }
    std::ranges::copy(text, buffer_.subspan(written_).begin());
    written_ += text.size();
}

void JsonWriter::write_char(char ch) noexcept {
    write_raw(std::string_view{&ch, 1U});
}

void JsonWriter::write_escaped_string(std::string_view text) noexcept {
    write_char('"');
    for (const char ch : text) {
        const auto byte = static_cast<unsigned>(static_cast<std::uint8_t>(ch));
        switch (ch) {
        case '"':
            write_raw("\\\"");
            break;
        case '\\':
            write_raw("\\\\");
            break;
        case '\b':
            write_raw("\\b");
            break;
        case '\f':
            write_raw("\\f");
            break;
        case '\n':
            write_raw("\\n");
            break;
        case '\r':
            write_raw("\\r");
            break;
        case '\t':
            write_raw("\\t");
            break;
        default:
            if (byte < 0x20U) {
                const std::array<char, 6U> escaped = {
                    '\\',
                    'u',
                    '0',
                    '0',
                    k_hex_digits.at((byte >> 4U) & 0x0FU),
                    k_hex_digits.at(byte & 0x0FU),
                };
                write_raw(std::string_view{escaped.data(), escaped.size()});
            } else {
                write_char(ch);
            }
            break;
        }
    }
    write_char('"');
}

void JsonWriter::prepare_value() noexcept {
    if (failed_) {
        return;
    }
    if (depth_ == 0U) {
        if (root_written_) {
            failed_ = true;
            return;
        }
        root_written_ = true;
        return;
    }
    Frame& top = stack_.at(depth_ - 1U);
    if (top.kind == ContainerKind::object) {
        if (!top.expect_value) {
            failed_ = true;
            return;
        }
        top.expect_value = false;
        top.has_items = true;
        return;
    }
    if (top.has_items) {
        write_char(',');
    }
    top.has_items = true;
}

void JsonWriter::begin_object() noexcept {
    prepare_value();
    if (failed_ || depth_ >= k_max_nesting) {
        failed_ = true;
        return;
    }
    write_char('{');
    stack_.at(depth_) =
        Frame{.kind = ContainerKind::object, .has_items = false, .expect_value = false};
    ++depth_;
}

void JsonWriter::end_object() noexcept {
    if (failed_ || depth_ == 0U) {
        failed_ = true;
        return;
    }
    const Frame& top = stack_.at(depth_ - 1U);
    if (top.kind != ContainerKind::object || top.expect_value) {
        failed_ = true;
        return;
    }
    --depth_;
    write_char('}');
}

void JsonWriter::begin_array() noexcept {
    prepare_value();
    if (failed_ || depth_ >= k_max_nesting) {
        failed_ = true;
        return;
    }
    write_char('[');
    stack_.at(depth_) =
        Frame{.kind = ContainerKind::array, .has_items = false, .expect_value = false};
    ++depth_;
}

void JsonWriter::end_array() noexcept {
    if (failed_ || depth_ == 0U) {
        failed_ = true;
        return;
    }
    const Frame& top = stack_.at(depth_ - 1U);
    if (top.kind != ContainerKind::array) {
        failed_ = true;
        return;
    }
    --depth_;
    write_char(']');
}

void JsonWriter::key(std::string_view name) noexcept {
    if (failed_ || depth_ == 0U) {
        failed_ = true;
        return;
    }
    Frame& top = stack_.at(depth_ - 1U);
    if (top.kind != ContainerKind::object || top.expect_value) {
        failed_ = true;
        return;
    }
    if (top.has_items) {
        write_char(',');
    }
    write_escaped_string(name);
    write_char(':');
    top.expect_value = true;
}

void JsonWriter::null_value() noexcept {
    prepare_value();
    write_raw("null");
}

void JsonWriter::bool_value(bool value) noexcept {
    prepare_value();
    write_raw(value ? "true" : "false");
}

void JsonWriter::int_value(std::int64_t value) noexcept {
    prepare_value();
    std::array<char, 32U> num_buf{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(num_buf.data(), num_buf.data() + num_buf.size(), value);
    if (res.ec != std::errc{}) {
        failed_ = true;
        return;
    }
    write_raw(std::string_view{num_buf.data(), static_cast<std::size_t>(res.ptr - num_buf.data())});
}

void JsonWriter::uint_value(std::uint64_t value) noexcept {
    prepare_value();
    std::array<char, 32U> num_buf{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(num_buf.data(), num_buf.data() + num_buf.size(), value);
    if (res.ec != std::errc{}) {
        failed_ = true;
        return;
    }
    write_raw(std::string_view{num_buf.data(), static_cast<std::size_t>(res.ptr - num_buf.data())});
}

void JsonWriter::double_value(double value) noexcept {
    if (!std::isfinite(value)) {
        null_value();
        return;
    }
    prepare_value();
    const double normalized = (value == 0.0) ? 0.0 : value;
    std::array<char, 64U> num_buf{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto res = std::to_chars(num_buf.data(), num_buf.data() + num_buf.size(), normalized);
    if (res.ec != std::errc{}) {
        failed_ = true;
        return;
    }
    write_raw(std::string_view{num_buf.data(), static_cast<std::size_t>(res.ptr - num_buf.data())});
}

void JsonWriter::string_value(std::string_view value) noexcept {
    prepare_value();
    write_escaped_string(value);
}

void JsonWriter::field_null(std::string_view name) noexcept {
    key(name);
    null_value();
}

void JsonWriter::field_bool(std::string_view name, bool value) noexcept {
    key(name);
    bool_value(value);
}

void JsonWriter::field_int(std::string_view name, std::int64_t value) noexcept {
    key(name);
    int_value(value);
}

void JsonWriter::field_uint(std::string_view name, std::uint64_t value) noexcept {
    key(name);
    uint_value(value);
}

void JsonWriter::field_double(std::string_view name, double value) noexcept {
    key(name);
    double_value(value);
}

void JsonWriter::field_string(std::string_view name, std::string_view value) noexcept {
    key(name);
    string_value(value);
}

void JsonWriter::newline() noexcept {
    write_char('\n');
}

} // namespace atk::cli
