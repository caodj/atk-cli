// ============================================================================
// atk-cli 入口（SPEC 第 5 节）
//
// 当前仅支持 --help / -h / --version，其余子命令将在后续轮次接入；
// 堆分配封印（SPEC REQ-ARCH-06）通过 SealGuard 仅包裹采集热路径，不在进程入口全局封印。
// ============================================================================

#include "cli/exit_code.hpp"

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
    return atk::cli::to_int(run(args));
}
