# atk-cli

正点原子 **ATK-DL16** 逻辑分析仪的无头命令行工具（C++23，零 GUI / 零 Qt），面向 AI Coding Agent（Codex / Claude Code）与嵌入式开发者，完成"配置触发 → 捕获 → 统计 / 钻取 → 定位故障"的自动化闭环。

协议逻辑翻译自官方上位机 [alientek-openedv/atk-logic](https://github.com/alientek-openedv/atk-logic)（GPL-3.0），故本项目整体以 GPL-3.0 发布。

## 状态

| Gate | 内容 | 状态 |
| :--- | :--- | :--- |
| 0 | 协议考古：`docs/DL16_PROTOCOL.md`、udev 规则、抓包规程 | 完成（抓包 fixture 待补） |
| 1 | 离线实现与单测（proto / capture 状态机 / storage / analyze / cli） | 完成（仅离线实现与合成 fixture 回放；真机抓包 fixture 待补） |
| 2 | DL16 真机 Buffer 模式 HIL | 进行中（libusb 后端已接入；HIL-01..09 未跑） |
| 3 | Stream 模式与导出 | 进行中（离线 `export`（VCD / `.sr`）已实现，并经 sigrok-cli 读回与协议解码测试验证；Stream 模式与真机解码验收待做） |

当前已完成 Gate 1 离线实现：支持协议编解码、经 `capture --replay` 驱动的 Buffer/Stream 完整采集状态机与原子落盘、`stats` / `inspect` 分析、以及 Gate 3 的离线 `export`（VCD / sigrok `.sr`），各子命令均带 CLI 预校验、`--json` 输出与退出码契约。Gate 2 已接入 `hal/usb` 的 libusb 真机后端，`list` / `reset` / `pwm` / `capture` 可访问真实设备，但 HIL 用例尚未验收；`tools/pcap2frames` 推迟至有真机抓包时实现。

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
- `sigrok-cli`（仅测试期：`tests/sigrok` 读回/解码测试需要；configure 期用 `find_program` 定位，未安装时该测试以退出码 125 标记 Skipped，不影响其余测试）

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

## 导出（`export`）与 sigrok-cli 解码

`export` 将离线采集（`.bin` + `.meta.json`）的指定窗口导出为 VCD 或 sigrok `.sr`（ZIP STORE），交给 `sigrok-cli` 做协议解码；通道名保留原始编号（`D0`..`D15`，非连续子集不重排）。VCD 以 `$timescale <period_ns> ns` 写出采样周期（表 4.6 各档位均为精确整数纳秒；非 1/10/100 倍率超出 IEEE 1364，但这是 sigrok 的 VCD 输入恢复精确采样率所需的写法），时间戳为采样序号、收尾时间戳落在最后一个采样之后，`sigrok-cli` 由此逐采样还原并报告精确采样率；输出超过 `--max-bytes`（默认 256 MiB）即中止并清理临时文件。

```bash
./build/release/atk-cli export --in capture.bin --format vcd --out capture.vcd \
  --channels 0,2,9 --from -1ms --to 5ms
./build/release/atk-cli export --in capture.bin --format sr --out capture.sr
```

选项与退出码契约见 [`docs/SPEC.md`](docs/SPEC.md) §5.2 第 7 项。下面三个解码命令与 `tests/sigrok` 集成测试（ctest 注册为 `test_sigrok_roundtrip`）实际执行的命令形状完全一致（仅文件名与通道号可以不同）：

```bash
# UART（8N1）：波特率传给解码器，输出 RX 数据字节（十六进制）
sigrok-cli -i capture.vcd -P uart:rx=D2:baudrate=115200 -A uart=rx-data

# I2C：SCL=D0 / SDA=D1，输出 7 位地址（十六进制）、读写方向与数据字节
sigrok-cli -i capture.sr -P i2c:scl=D0:sda=D1 -A i2c=address-read:address-write:data-read:data-write

# SPI：模式（CPOL/CPHA）传给解码器，CS 低有效；MOSI / MISO 分别读取
sigrok-cli -i capture.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=mosi-data
sigrok-cli -i capture.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=miso-data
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
