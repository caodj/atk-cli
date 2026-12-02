# atk-cli

正点原子 **ATK-DL16** 逻辑分析仪的无头命令行工具（C++23，零 GUI / 零 Qt），面向 AI Coding Agent（Codex / Claude Code）与嵌入式开发者，完成"配置触发 → 捕获 → 统计 / 钻取 → 定位故障"的自动化闭环。

协议逻辑翻译自官方上位机 [alientek-openedv/atk-logic](https://github.com/alientek-openedv/atk-logic)（GPL-3.0），故本项目整体以 GPL-3.0 发布。

## 状态

| Gate | 内容 | 状态 |
| :--- | :--- | :--- |
| 0 | 协议考古：`docs/DL16_PROTOCOL.md`、udev 规则、抓包规程 | 完成（抓包 fixture 待补） |
| 1 | 离线实现与单测（proto / capture 状态机 / storage / analyze / cli） | 完成（仅离线实现与合成 fixture 回放；真机抓包 fixture 待补） |
| 2 | DL16 真机 Buffer 模式 HIL | 进行中（libusb 后端已接入；HIL-01..09 未跑） |
| 3 | Stream 模式与导出 | 未开始 |

当前已完成 Gate 1 离线实现：支持协议编解码、经 `capture --replay` 驱动的 Buffer/Stream 完整采集状态机与原子落盘、`stats` / `inspect` 分析，以及各子命令的 CLI 预校验、`--json` 输出与退出码契约。Gate 2 已接入 `hal/usb` 的 libusb 真机后端，`list` / `reset` / `pwm` / `capture` 可访问真实设备，但 HIL 用例尚未验收；`export` 推迟至 Gate 3，`tools/pcap2frames` 推迟至有真机抓包时实现。

## 文档

- [`docs/SPEC.md`](docs/SPEC.md)：需求、CLI / JSON 契约、退出码、分阶段验收
- [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md)：USB 协议真值表（逐条带上游源码行号）
- [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md)：真机抓包规程、`.frames` 回放语义与合成 fixture 说明
- [`AGENTS.md`](AGENTS.md)：AI Agent 全局约束、构建命令与按任务加载的指引入口

## 环境要求

- Linux x86_64 / arm64（v1 不支持 Windows）
- Clang 19+ 或 GCC 13+（需要 C++23 `<expected>`）
- CMake 3.25+、Ninja、clang-tidy、clang-format
- libusb-1.0 ≥ 1.0.16 及其 pkg-config 文件（构建期必需）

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

## 离线回放测试（`--replay`）

Gate 1 离线验收提供非默认入口 `capture --replay <file.frames>`，以符合 [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md) 第 3 节格式的 `.frames` 文件驱动完整 `capture` 状态机与原子落盘流程（不访问真实 USB 设备；若实际下发 OUT 字节与 fixture 不一致则以非 0 退出码 `USB_IO` 失败）：

```bash
./build/debug/atk-cli capture \
  --replay tests/replay/fixtures/synth_buffer_non_rle_offset.frames \
  --out /tmp/replay_cap.bin \
  --mode buffer --rate 20M --samples 400 --channels 0,3,8,15 \
  --threshold 1.65 --trigger 0:rising --pre-trigger 10 --rle off --json
```

## 设备访问（Linux）

```bash
sudo install -m 0644 packaging/70-atk-dl16.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=1a86
./build/release/atk-cli list    # accessible=true 即生效，无需重新插拔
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
