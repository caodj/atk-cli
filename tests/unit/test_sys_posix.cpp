// ============================================================================
// sys_posix 单测：SIGINT 信号标志与 FILE* / 路径持久化同步
// ============================================================================

#include "check.hpp"
#include "core/sys_posix.hpp"

#include <cstdio>
#include <memory>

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

void test_signal_handling() {
    atk::core::clear_interrupt_request();
    atk::test::check(!atk::core::interrupt_requested(), "interrupt flag starts clear");
    atk::test::check(atk::core::install_interrupt_handlers(),
                     "install_interrupt_handlers must succeed");
    atk::test::check(atk::core::raise_interrupt_signal(), "raise_interrupt_signal must succeed");
    atk::test::check(atk::core::interrupt_requested(), "SIGINT must set interrupt flag");
    atk::core::clear_interrupt_request();
    atk::test::check(!atk::core::interrupt_requested(), "clear_interrupt_request clears flag");
    atk::test::check(atk::core::raise_terminate_signal(), "raise_terminate_signal must succeed");
    atk::test::check(atk::core::interrupt_requested(), "SIGTERM must set interrupt flag");
    atk::core::clear_interrupt_request();
    atk::test::check(!atk::core::interrupt_requested(), "clear_interrupt_request clears flag");
}

void test_file_sync() {
    atk::test::check(!atk::core::sync_file(nullptr), "sync_file(nullptr) must fail");
    atk::test::check(!atk::core::sync_path(nullptr), "sync_path(nullptr) must fail");
    atk::test::check(!atk::core::sync_path(""), "sync_path(empty) must fail");
    atk::test::check(!atk::core::sync_path("/nonexistent/atk-cli-test-path-xyz"),
                     "sync_path on missing file must fail");

    const UniqueFile tmp{std::tmpfile()};
    atk::test::check(tmp != nullptr, "tmpfile must succeed");
    static_cast<void>(std::fputs("atk-cli-sync-test\n", tmp.get()));
    atk::test::check(atk::core::sync_file(tmp.get()), "sync_file on tmpfile must succeed");

    // 对当前目录执行持久化同步
    atk::test::check(atk::core::sync_path("."), "sync_path on current directory must succeed");
}

} // namespace

int main() {
    test_signal_handling();
    test_file_sync();
    static_cast<void>(std::puts("test_sys_posix: ok"));
    return 0;
}
