# Vulcan-Style C++23 Project Template

极度严格、性能优先的 C++23 工程模板。灵感源自 [TigerStyle](https://github.com/tigerbeetle/tigerbeetle/blob/main/docs/TIGER_STYLE.md) 与 Rust 生态的 [Vulcan](https://github.com/deltartificial/vulcan)，专为金融交易系统、低延迟引擎、基础架构以及 AI 辅助编程场景设计。

核心优先级：**安全性 (Safety) > 性能 (Performance) > 开发体验 (DX)**。

## 特性概览

- **零容忍静态检查**：`-Wall -Wextra -Wpedantic -Werror -Wconversion -Wshadow`，并全量启用 `.clang-tidy`（所有警告直接转为编译错误）。
- **TigerStyle 复杂度阈值**：函数不超过 70 行、参数不超过 5 个、嵌套不超过 4 层、认知复杂度不超过 15、禁止递归、禁止单字母变量名。
- **零异常 / 零 RTTI**：默认开启 `-fno-exceptions -fno-rtti`，推荐使用 `std::expected` 显式处理错误。
- **热路径封印堆分配**：示例 `src/main.cpp` 内置全局 `operator new` 拦截机制，启动完成调用 `seal_allocator()` 后，任何热路径动态堆分配都会立即 `std::abort()`。
- **一键构建预设**：通过 `CMakePresets.json` 统一管理 `debug`（ASan/UBSan）、`release`（带整数溢出陷阱）和 `maxperf`（O3 + LTO + `-march=native`）。
- **AI 协作就绪**：内置 `AGENTS.md`，为 Cursor / Claude Code / Codex 等工具提供明确的构建验证命令与编码铁律。

## 环境要求

- **编译器**：Clang 18+ 或 GCC 13+（支持 C++23）
- **构建工具**：CMake 3.25+、Ninja
- **代码检查**：`clang-tidy`、`clang-format`

## 目录结构

```text
.
├── .clang-format            # 代码格式规范（100 列行宽、强制花括号）
├── .clang-tidy              # 严格静态分析与复杂度阈值
├── .github/
│   └── workflows/
│       └── ci.yml           # GitHub Actions CI（格式检查 + Debug/Release 构建）
├── .gitignore
├── AGENTS.md                # AI 编程助手规范指南
├── CMakeLists.txt           # 目标隔离的现代 CMake 配置
├── CMakePresets.json        # Debug / Release / MaxPerf 一键预设
├── README.md
└── src/
    └── main.cpp             # 启动后封印全局 operator new 的示例
```

## 快速开始

使用 CMake Workflow Presets 一键完成配置与构建：

```bash
# 1. 日常开发（Debug + ASan/UBSan + clang-tidy）
cmake --workflow --preset debug

# 2. 生产验证（Release + O2 + 有符号整数溢出保护 + clang-tidy）
cmake --workflow --preset release

# 3. 极致性能分发（MaxPerf + O3 + LTO + -march=native）
cmake --workflow --preset maxperf
```

运行示例程序：

```bash
./build/debug/app
```

## 代码格式化

```bash
# 格式化所有源码
git ls-files -- '*.cpp' '*.hpp' '*.h' '*.cc' '*.hh' | xargs -r clang-format -i

# 仅检查格式（CI 同款）
git ls-files -- '*.cpp' '*.hpp' '*.h' '*.cc' '*.hh' | xargs -r clang-format --dry-run --Werror
```
