# atk-cli

[English](README.md) | 简体中文

正点原子 **ATK-DL16** 逻辑分析仪的无头命令行工具（C++23，零 GUI / 零 Qt），面向 AI Coding Agent（Codex / Claude Code）与嵌入式开发者，完成"配置触发 → 捕获 → 统计 / 钻取 → 定位故障"的自动化闭环。

协议逻辑翻译自官方上位机 [alientek-openedv/atk-logic](https://github.com/alientek-openedv/atk-logic)（GPL-3.0），故本项目整体以 GPL-3.0 发布。

## 状态

| Gate | 内容 | 状态 |
| :--- | :--- | :--- |
| 0 | 协议考古：`docs/DL16_PROTOCOL.md`、udev 规则、抓包规程 | 完成（抓包 fixture 待补） |
| 1 | 离线实现与单测（proto / capture 状态机 / storage / analyze / cli） | 完成（仅离线实现与合成 fixture 回放；真机抓包 fixture 待补） |
| 2 | DL16 真机 Buffer 模式 HIL | 完成（HIL-01..09 于 2026-12-02 第二轮全部通过，`tests/hil/run_gate2.sh`） |
| 3 | Stream 模式与导出 | 完成（唯一挂起项：真实 UART/I2C/SPI 信号解码需外部激励源；其余全部通过——`tests/hil/run_gate3.sh` 7/7，2026-12-03，含 Stream 无损采集、真机溢出判定（退出 5 `STREAM_OVERFLOW`）、真实采集导出链逐边沿比对、默认阈值与 V10 阈值边界冻结） |

当前已完成 Gate 1 离线实现：支持协议编解码、经 `capture --replay` 驱动的 Buffer/Stream 完整采集状态机与原子落盘、`stats` / `inspect` 分析、以及 `export`（VCD / sigrok `.sr`），各子命令均带 CLI 预校验、`--json` 输出与退出码契约。Gate 2 已接入 `hal/usb` 的 libusb 真机后端并于 2026-12-02 完成 HIL-01..09 真机回归（`tests/hil/run_gate2.sh`；2026-12-03 复跑 9/9）。Gate 3 已完成：Stream 真机无损采集、真机硬件溢出判定（隐藏入口 `--stream-host-stall-ms` 完全停读 IN ≥5 s → 设备 order=6 超容上报 → 退出 5 `STREAM_OVERFLOW`，设备紧接恢复；超订阅注入 + 正常读取不触发溢出）、真实采集的 vcd/sr 导出链经 sigrok-cli 读回与 inspect 逐边沿 1:1 全等、默认阈值 1.6 V 与 V10（±5 V 边界 + 0.1 V 步进）真机冻结（`tests/hil/run_gate3.sh` 最终轮 7/7，2026-12-03；详见 `docs/DL16_PROTOCOL.md` §12.3–§12.6）。唯一挂起项：真实 UART/I2C/SPI 信号解码需外部激励源或目标板（离线合成波形解码已有 `tests/sigrok` 覆盖）；`tools/pcap2frames` 推迟至有真机抓包时实现。

## 文档

- [`docs/AGENT_CHEATSHEET.md`](docs/AGENT_CHEATSHEET.md)：面向 AI Agent 的安装、接线、采集、分析、导出、协议解码与退出码恢复速查
- [`docs/SPEC.md`](docs/SPEC.md)：需求、CLI / JSON 契约、退出码、分阶段验收
- [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md)：USB 协议真值表（逐条带上游源码行号）
- [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md)：真机抓包规程、`.frames` 回放语义与合成 fixture 说明
- [`AGENTS.md`](AGENTS.md)：AI Agent 全局约束、构建命令与按任务加载的指引入口
- [`CONTRIBUTING.zh-CN.md`](CONTRIBUTING.zh-CN.md)：构建、格式化与设备安全方面的修改规则

## 环境要求

- Linux x86_64 / arm64（v1 不支持 Windows）。持续集成只跑 ubuntu-24.04 x86_64。
- Clang 19+ 或 GCC 13+（需要 C++23 `<expected>`）
- CMake 3.25+、Ninja、clang-tidy、clang-format
- libusb-1.0 ≥ 1.0.16 及其 pkg-config 文件（构建期必需）
- `sigrok-cli`（仅测试期：`tests/sigrok` 读回/解码测试需要；configure 期用 `find_program` 定位，未安装时该测试以退出码 125 标记 Skipped，不影响其余测试）

## 构建与测试

```bash
cmake --workflow --preset debug     # 日常：ASan/UBSan + clang-tidy + ctest
cmake --workflow --preset release   # 生产：O2 + 有符号溢出 trap + clang-tidy + ctest
cmake --workflow --preset maxperf   # 仅本机：O3 + LTO + -march=native；只能在编译它的 CPU 上运行
./build/debug/atk-cli --version
```

`atk-cli --version` 打印的是工程版本，当前为 0.1.0。[`docs/SPEC.md`](docs/SPEC.md) 里的 v1.7.x 是规格修订号，不是发布标签。发布源码或 `release` 构建；`maxperf` 二进制不能再分发。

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

## 隐藏入口：Stream 带宽超额注入（研究 / HIL 专用）

`capture` 支持一个**不出现在任何 --help 中、默认关闭**的隐藏选项：

```bash
./build/debug/atk-cli capture --out /tmp/x.bin --mode stream --rate 100M \
  --samples 100M --channels 0-15 --timeout-ms 20000 \
  --allow-stream-bandwidth-oversubscribe --json
```

- **用途**：跳过 SPEC §4.6 的 Stream `rate × channels ≤ 320e6` 校验（档位上限放开到普通版档位 11 = 250 MHz），用于 Gate 3 C2 硬件溢出注入与设备上限研究（`tests/hil/run_gate3.sh`）。
- **风险**：超订阅下设备以节流/缓冲方式交付（交付机制的确切微架构未定，墙钟不可按 rate 换算），高于 GUI 认可上限的行为未经官方固件验收；**不得用于常规采集**。仅允许与 `--mode stream` 组合，Buffer 模式或 Plus 专有档位 12/13 下传入一律退出 2；不带该入口时全部校验行为与原契约完全一致。
- 2026-12-03 实测（MCU 1.9 / FPGA 2.22）：该路径下设备交付无损数据、不回溢出帧；真正的溢出上报需完全停读 IN 端点 ≥5 s（见下一个隐藏入口）——详见 [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md) §12.3/§12.4。

### 隐藏入口：Stream 主机停读注入（研究 / HIL 专用）

`capture` 支持第二个**不出现在任何 --help 中、默认关闭（0）**的隐藏选项：

```bash
./build/debug/atk-cli capture --out /tmp/x.bin --mode stream --rate 100M \
  --samples 500M --channels 0-15 --timeout-ms 60000 --max-bytes 2GiB \
  --allow-stream-bandwidth-oversubscribe --stream-host-stall-ms 10000 --json
```

- **用途**：收到首批 order=1 数据后停读 IN 端点指定毫秒并重置 2 s 空窗计时，复现设备侧 `order=6 payload[2]==1`（上游“采集的数据超出硬件容量上限”）→ atk-cli 退出 5 `STREAM_OVERFLOW`（Gate 3 C2 真机判据，`tests/hil/run_gate3.sh` G3-4）。
- **风险**：实测 MCU 1.9 / FPGA 2.22 对完全停读 ≥5 s 在恢复后立即上报超容并丢弃缓冲数据（本次采集失败退出）；停读 3 s 无损。该行为未经官方固件验收，**不得用于常规采集**。仅允许与 `--mode stream` 组合，Buffer 模式下传入退出 2；不带该入口时全部守卫与校验行为与原契约完全一致。
- 2026-12-03 实测：`--stream-host-stall-ms 10000` 3/3 次退出 5 `STREAM_OVERFLOW`、无输出残留，每次紧接的正常采集退出 0、无损——详见 [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md) §12.4。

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
