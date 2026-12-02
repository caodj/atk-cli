// ============================================================================
// atk-cli 入口（SPEC 第 5 节）
//
// 仅转发 argv 至 atk::cli::run_cli()，所有子命令分发与参数校验在 src/cli/ 中实现；
// 堆分配封印（SPEC REQ-ARCH-06）通过 SealGuard 仅包裹采集热路径，不在进程入口全局封印。
// ============================================================================

#include "cli/app.hpp"
#include "cli/exit_code.hpp"

#include <cstddef>
#include <cstdio>
#include <span>

int main(int argc, char* argv[]) {
    const std::span<char* const> args{argv, static_cast<std::size_t>(argc)};
    atk::cli::DefaultTransportFactory factory{};
    const atk::cli::CliContext ctx{
        .factory = &factory,
        .out = stdout,
        .err = stderr,
        .version = ATK_CLI_VERSION,
        .install_signal_handlers = true,
    };
    return atk::cli::to_int(atk::cli::run_cli(args, ctx));
}
