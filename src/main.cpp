// ============================================================================
// atk-cli 入口（SPEC 第 5 节）
//
// 当前为 Gate 1 之前的骨架：仅支持 --help / --version，其余子命令尚未实现，
// 按 SPEC 5.1 视为参数非法返回 EXIT_INVALID_ARGS。
// 生命周期约定（SPEC REQ-ARCH-06）：参数解析 → 预分配 → seal_allocator() → 执行。
// ============================================================================

#include "cli/exit_code.hpp"
#include "core/alloc_guard.hpp"

#include <cstddef>
#include <cstdio>
#include <span>
#include <string_view>

namespace {

constexpr std::string_view k_usage =
    "usage: atk-cli <command> [options]\n"
    "\n"
    "commands (docs/SPEC.md section 5.2):\n"
    "  list | reset | pwm | capture | stats | inspect | export   (not implemented yet)\n"
    "\n"
    "options:\n"
    "  --help       show this message\n"
    "  --version    show version\n";

void write_out(std::string_view text, std::FILE* stream) noexcept {
    static_cast<void>(std::fwrite(text.data(), 1, text.size(), stream));
}

[[nodiscard]] atk::cli::ExitCode run(std::span<char* const> args) noexcept {
    if (args.size() < 2) {
        write_out(k_usage, stdout);
        return atk::cli::ExitCode::ok;
    }

    const std::string_view command{args.subspan(1).front()};
    if (command == "--help" || command == "-h") {
        write_out(k_usage, stdout);
        return atk::cli::ExitCode::ok;
    }
    if (command == "--version") {
        write_out("atk-cli " ATK_CLI_VERSION "\n", stdout);
        return atk::cli::ExitCode::ok;
    }

    write_out("atk-cli: unknown or not yet implemented command: ", stderr);
    write_out(command, stderr);
    write_out("\n", stderr);
    return atk::cli::ExitCode::invalid_args;
}

} // namespace

int main(int argc, char* argv[]) {
    const std::span<char* const> args{argv, static_cast<std::size_t>(argc)};

    // 当前无需预分配；启动阶段结束即封印
    atk::core::seal_allocator();

    return atk::cli::to_int(run(args));
}
