# atk-cli

正点原子 **ATK-DL16** 逻辑分析仪的无头命令行工具（C++23，零 GUI / 零 Qt），面向 AI Coding Agent（Codex / Claude Code）与嵌入式开发者，完成"配置触发 → 捕获 → 统计 / 钻取 → 定位故障"的自动化闭环。

协议逻辑翻译自官方上位机 [alientek-openedv/atk-logic](https://github.com/alientek-openedv/atk-logic)（GPL-3.0），故本项目整体以 GPL-3.0 发布。

## 状态

| Gate | 内容 | 状态 |
| :--- | :--- | :--- |
| 0 | 协议考古：`docs/DL16_PROTOCOL.md`、udev 规则、抓包规程 | 完成（抓包 fixture 待补） |
| 1 | 离线实现与单测（proto / capture 状态机 / storage / analyze） | 未开始 |
| 2 | DL16 真机 Buffer 模式 HIL | 未开始 |
| 3 | Stream 模式与导出 | 未开始 |

当前可执行文件只是骨架，仅支持 `--help` / `--version`。

## 文档

- [`docs/SPEC.md`](docs/SPEC.md)：需求、CLI / JSON 契约、退出码、分阶段验收
- [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md)：USB 协议真值表（逐条带上游源码行号）
- [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md)：真机抓包规程
- [`AGENTS.md`](AGENTS.md)：AI Agent 全局约束、构建命令与按任务加载的指引入口

## 环境要求

- Linux x86_64 / arm64（v1 不支持 Windows）
- Clang 19+ 或 GCC 13+（需要 C++23 `<expected>`）
- CMake 3.25+、Ninja、clang-tidy、clang-format
- libusb-1.0（Gate 1 起需要）

## 构建与测试

```bash
cmake --workflow --preset debug     # 日常：ASan/UBSan + clang-tidy + ctest
cmake --workflow --preset release   # 生产：O2 + 有符号溢出 trap + clang-tidy + ctest
cmake --workflow --preset maxperf   # 分发：O3 + LTO + -march=native
./build/debug/atk-cli --version
```

格式化：

```bash
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format -i            # 格式化
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format --dry-run --Werror   # 检查（CI 同款）
```

## 设备访问（Linux）

```bash
sudo install -m 0644 packaging/99-atk-dl16.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
lsusb -d 1a86:ffcc    # 重新插拔后确认
```

使用 atk-cli 前请关闭官方 ATK-Logic 上位机（同一时刻只能有一个进程占用设备）。

## 上游参考源码

`reference/` 不纳入版本控制，按 SPEC 锁定的 commit 克隆：

```bash
git clone https://github.com/alientek-openedv/atk-logic reference/atk-logic
git -C reference/atk-logic checkout 0dff562
```

## 许可证

GPL-3.0，见 [`LICENSE`](LICENSE)、[`NOTICE`](NOTICE) 与 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
