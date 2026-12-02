#pragma once

// ============================================================================
// 最小测试断言（无第三方测试框架、无异常）
// 断言失败即打印位置并 std::abort()，由 CTest 记为失败。
// ============================================================================

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace atk::test {

inline void check(bool condition, const char* message,
                  std::source_location location = std::source_location::current()) noexcept {
    if (condition) {
        return;
    }
    std::array<char, 16> line_text{};
    // 末尾保留 1 字节给 '\0'
    const auto result = std::to_chars(&line_text.front(), &line_text.back(), location.line());
    *result.ptr = '\0';

    static_cast<void>(std::fputs("CHECK FAILED: ", stderr));
    static_cast<void>(std::fputs(message, stderr));
    static_cast<void>(std::fputs("\n  at ", stderr));
    static_cast<void>(std::fputs(location.file_name(), stderr));
    static_cast<void>(std::fputs(":", stderr));
    static_cast<void>(std::fputs(line_text.data(), stderr));
    static_cast<void>(std::fputs("\n", stderr));
    std::abort();
}

} // namespace atk::test
