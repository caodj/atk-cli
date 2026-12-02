// ============================================================================
// cli/json_writer 单测：缓冲与 FILE* 写出、转义、数值/布尔/null、零堆分配与溢出检测
// ============================================================================

#include "check.hpp"
#include "cli/json_writer.hpp"
#include "core/alloc_guard.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <memory>
#include <string_view>

namespace {

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

void test_buffer_writer_and_escaping() {
    std::array<char, 512U> out_buf{};
    {
        // 验证 JSON 写出过程零堆分配
        const atk::core::SealGuard guard;
        atk::cli::JsonWriter writer{out_buf};
        writer.begin_object();
        writer.field_string("schema_version", "1.0");
        writer.field_bool("ok", true);
        writer.field_int("neg", -42);
        writer.field_uint("big", 1'000'000ULL);
        writer.field_double("val", 1.7);
        writer.field_double("nan_as_null", std::numeric_limits<double>::quiet_NaN());
        writer.field_null("empty");
        writer.key("arr");
        writer.begin_array();
        writer.int_value(0);
        writer.bool_value(false);
        writer.null_value();
        writer.string_value("a\"b\\c\n\t\x01");
        writer.end_array();
        writer.end_object();
        writer.newline();

        atk::test::check(writer.ok(), "JsonWriter must succeed");
        constexpr std::string_view k_expected =
            "{\"schema_version\":\"1.0\",\"ok\":true,\"neg\":-42,\"big\":1000000,"
            "\"val\":1.7,\"nan_as_null\":null,\"empty\":null,"
            "\"arr\":[0,false,null,\"a\\\"b\\\\c\\n\\t\\u0001\"]}\n";
        atk::test::check(writer.written_view() == k_expected,
                         "JSON output must match expected canonical string");
    }
}

void test_buffer_overflow_and_file_writer() {
    // 缓冲太小时置位失败，不越界
    std::array<char, 8U> tiny{};
    atk::cli::JsonWriter small_writer{tiny};
    small_writer.begin_object();
    small_writer.field_string("key", "value_too_long");
    small_writer.end_object();
    atk::test::check(!small_writer.ok(), "overflowing tiny buffer must mark writer failed");

    // 写入 FILE* 并回读验证
    const UniqueFile tmp{std::tmpfile()};
    atk::test::check(tmp != nullptr, "tmpfile must succeed");
    atk::cli::JsonWriter file_writer{tmp.get()};
    file_writer.begin_object();
    file_writer.field_string("cmd", "capture");
    file_writer.field_bool("ok", false);
    file_writer.end_object();
    file_writer.newline();
    atk::test::check(file_writer.ok(), "FILE* JsonWriter must succeed");

    atk::test::check(std::fseek(tmp.get(), 0L, SEEK_SET) == 0, "fseek must succeed");
    std::array<char, 128U> read_back{};
    const std::size_t read_len = std::fread(read_back.data(), 1U, read_back.size(), tmp.get());

    const std::string_view got{read_back.data(), read_len};
    atk::test::check(got == "{\"cmd\":\"capture\",\"ok\":false}\n",
                     "FILE* JSON output must match");
}

} // namespace

int main() {
    test_buffer_writer_and_escaping();
    test_buffer_overflow_and_file_writer();
    static_cast<void>(std::puts("test_cli_json: ok"));
    return 0;
}
