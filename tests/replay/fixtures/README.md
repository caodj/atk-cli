# Replay fixture：抓包规程

本目录存放从真机录下的 USB 帧，用途有两个：

1. Gate 1 的 `hal/replay` 回放测试（SPEC `REQ-ARCH-07`）；
2. 冻结 `docs/DL16_PROTOCOL.md` 第 11 节中的 `[HIL-VERIFY]` 项（V1–V12）。

> **当前状态（Gate 1）**：`tools/pcap2frames` 推迟到具备真机抓包（`.pcapng`）时再实现；本目录当前已提交的 `.frames` 文件均为**合成 fixture**（见第 5 节），真机抓包 fixture 与 `scenarios.md` 待 Gate 2 硬件环境补入。

抓包时操作的是**官方 ATK-Logic 上位机**。atk-cli 此时还不存在，抓包的目的就是记录"真实的上位机和设备之间发生了什么"。

## 1. 工具准备

### Linux（推荐，DL16 已接在本机 Bus 001）
```bash
sudo pacman -S wireshark-cli          # 提供 dumpcap / tshark
sudo modprobe usbmon
lsusb -d 1a86:ffcc                    # 记下 Bus 号 N 与 Device 号 D（每次重新插拔，D 都会变）
sudo dumpcap -i usbmonN -s 0 -w <场景>.pcapng   # 例：-i usbmon1
```
- `-s 0` 表示不截断数据。千万**不要**用 `/sys/kernel/debug/usb/usbmon/*u` 的文本接口，它只保留每个 URB 的前 32 字节数据。
- 同一条总线上的其他设备也会被一起录下，后处理时按设备地址 `D` 过滤（`usb.device_address == D`）。

### Windows（如果上位机只在 Windows 上运行）
安装 Wireshark 时勾选 USBPcap。抓包时选中 DL16 所在的 Root Hub，保存为 `.pcapng`。

## 2. 场景（每个场景单独一个文件）

夹具：用杜邦线连 PWM0→CH0、PWM1→CH1，并共地。下表中"采样时长"指 GUI 里的设置项，每通道深度 = 采样率 × 时长。

| 场景 | 操作 | 覆盖的待确认项 | 文件名 |
| :--- | :--- | :--- | :--- |
| S1 | 先开始抓包，再插入设备（或在 GUI 中重连），等到 GUI 显示"连接成功" | 握手流程，V1、V2、V11 | `S1_connect.pcapng` |
| S2 | 开 PWM0 100 kHz / 30%，等 2 s；开 PWM1 1 kHz / 50%；关 PWM1；**PWM0 保持开启，用 `kill -9 <pid>` 强杀 GUI 进程**（切勿点击窗口关闭按钮，否则 `FramelessWindow::windowClose()` 会主动下发关 PWM、`0x18` 与 `0x87 0`），然后观察 PWM0 是否还在输出（可以用另一台仪器或示波器，没有的话记录"无法观察"） | V6、V7 | `S2_pwm.pcapng` |
| S3 | Buffer 模式，立即采集，CH0–CH1，20 MHz × 50 ms，阈值 1.7 V；然后把阈值分别改为 −5.0 V 和 5.0 V，各采集一次 | V1、V10，无触发路径 | `S3_instant.pcapng` |
| S4 | 开 PWM0 100 kHz / 30%；Buffer 模式，CH0 上升沿触发，预触发 10%，20 MHz × 50 ms。**采集完成后，在 GUI 中把数据导出为 CSV（及可选原始二进制）**——注意上游原始二进制导出（`pv/thread/thread_work.cpp:L1212`）为按通道平铺 1-bit 且非 RLE 下漏掉了 `skip_bits & 7` 比特移位，Replay 逐采样比对以 CSV 为准 | V1、V5、V6，HIL-02 的参考结果 | `S4_rising.pcapng`，以及 `S4_export.csv` |
| S5 | PWM0 50 kHz / 50%，PWM1 1 kHz / 50%。(a) CH0 下降沿 + CH1 高电平；(b) CH0 上升沿 + CH1 上升沿。每种各采集一次，并导出数据 | V3 | `S5a_*.pcapng`，`S5b_*.pcapng` |
| S6 | 关闭 PWM0；CH0 上升沿触发，进入等待状态，**保持 ≥ 3 s** 后在 GUI 中点击停止 | V4，超时与停止路径 | `S6_wait_stop.pcapng` |
| S7 | PWM0 1 kHz；Buffer 模式，16 通道，选一个 GUI 会自动启用 RLE 的时长（选项旁带 `*` 标记） | RLE 帧格式 | `S7_rle.pcapng` |
| S8（Gate 3 用，可选） | Stream 模式，3 通道 @ 20 MHz，采集 1 s | Stream 帧格式、order 6、V12 | `S8_stream.pcapng` |

每个场景录完后，在本目录的 `scenarios.md` 中补一行：日期、上位机版本、MCU/FPGA 版本（GUI 的设备信息中可以看到）、设备地址 `D`，以及肉眼观察到的现象（例如 S2 中 PWM 是否持续输出）。

## 3. 文件约定

- 原始抓包文件（`.pcapng`）放在 `raw/` 下，**不提交到 git**（体积大，而且包含整条总线的数据）。只提交从中提取出的 `.frames` 文件和 `scenarios.md`。
- `.frames` 是规划中 `tools/pcap2frames` 的输出格式（`tools/pcap2frames` 推迟到有真机抓包时再实现；本目录当前已提交的 `.frames` 均为合成 fixture），纯文本，每行一个 URB 的完成事件：
  ```
  <t_us> <OUT|IN> <ep_hex> <status> <len> <hex payload>
  ```
  - 仅保留目标设备（`usb.device_address == D`）且端点为 `0x02` 或 `0x81` 的 Bulk 完成事件。
  - 各字段以**单个空格**分隔，空行忽略：
    - `t_us`：十进制无符号微秒时间戳，仅作信息记录，回放时不据此做实时等待。
    - `OUT|IN`：传输方向。
    - `ep_hex`：端点十六进制号，写作 `0x02` / `0x81`（解析器也接受省略 `0x` 前缀的写法，如 `02` / `81`）。
    - `status`：十进制有符号整数（`0` 表示成功，负值表示 USB 错误，如 `-71`）。
    - `len`：十进制无符号整数，必须严格等于 `hex payload` 的字节数（单条记录上限 `16 384` 字节）。
    - `hex payload`：连续十六进制字节串（接受大写或小写），为**原始线上字节**（OUT 方向为已交织的 FPGA 帧或 512 字节 MCU 原始帧），反交织由接收路径负责。
  - 格式损坏的 `.frames` 文件会在任何采集启动前即报错返回（退出码 `2` / `INVALID_ARGS`，不会崩溃）。
- 文件大小：单个 `.frames` 文件超过 5 MiB 时，S7、S8 可以只截取前 N 个 IN 包，并在 `scenarios.md` 中注明截取方式。

## 4. `capture --replay` 回放语义

通过非默认入口 `atk-cli capture --replay <file.frames> ...` 驱动离线回放时，`ReplayTransport` 与 `capture` 路径遵循以下确定性语义（不访问真实 USB）：

- **`write(bytes)`**：下一条未消费记录必须是端点 `0x02` 的 `OUT` 记录，且其 payload 与实际写出的原始线上字节（FPGA 交织帧或 512 字节 MCU 原始帧）逐字节一致。匹配后消费该记录；若记录的 `status != 0`，则本次写返回 `USB_IO`（退出码 `5`）。若下一条是 `IN` 记录、端点不符、已达 EOF 或字节不一致，则立即置为粘滞不匹配（sticky mismatch），整个运行以退出码 `5`（`error.code == "USB_IO"`，错误信息说明 replay mismatch）失败。
- **`read(timeout)`**：若下一条未消费记录是端点 `0x81` 的 `IN` 记录，则消费并返回其 payload 作为一次已完成的传输（若 `status != 0`，返回 `USB_IO`）。否则（下一条为 `OUT` 或已达 EOF），本次读按超时无数据返回，并由虚拟时钟将时间推进 `timeout`，使超时路径快速且确定性可复现。
- **`close()`**：关闭 Transport 时必须已消费 fixture 中的全部记录；若仍有未消费记录或此前发生过粘滞不匹配，运行同样以退出码 `5`（`USB_IO`）失败。
- **IN payload 长度与反交织**：单条 IN 记录最多携带 `16 384` 字节；长度 `≤ 512` 字节视为 MCU 短包（不做反交织）；长度 `≥ 2048` 字节先截断至 `2048` 的整数倍再按每 2048 字节块调用 `convert_to_pc` 反交织；长度在 `513..2047` 字节之间的包直接丢弃。

## 5. 当前已提交的合成 Fixture（Gate 1）

在真机抓包补入前，以下 4 个合成 `.frames` 文件用于 Gate 1 的单元/进程级回放验收：

> **2026-12-02 重新生成说明**：硬件触发编码冻结（`DL16_PROTOCOL.md` §7.3 / §12.1）后，4 个 fixture 中的 `0x12` OUT 帧已按 10 字节新载荷重新生成——去交织后把 9 字节载荷补第 10 字节 `0x00`、内层长度字节 `0x0A`→`0x0B`、按 §2.3 CRC32（初值 0、异或 `0xFFFFFFFF`）重算并重新交织；上行 IN 记录与期望结果未做任何改动。生成方式：脚本读入 `.frames` → `convert_to_pc` 反交织 → 定位 `0A 12` 内层帧 → 修补载荷/长度/CRC → `convert_to_device` 重新交织 → 原地写回（各行时间戳、端点、状态与长度不变）。

| 文件名 | 场景 | 关键配置与校验点 |
| :--- | :--- | :--- |
| `synth_buffer_non_rle_offset.frames` | Buffer 非 RLE 边沿触发（非零位偏移） | `--mode buffer --rate 20M --samples 400 --channels 0,3,8,15 --threshold 1.65 --trigger 0:rising --pre-trigger 10 --rle off`；覆盖非连续通道、阈值量化 `1.7 V`、`skip_bits = 75`（`9 B + 3 bit`）移位对齐 |
| `synth_buffer_no_trigger.frames` | Buffer 非 RLE 无触发 | `--mode buffer --rate 10M --samples 200 --channels 0-1 --threshold 1.6 --trigger none --pre-trigger 10 --rle off`；验证 `triggered=false`、`trigger_sample_index=0` |
| `synth_buffer_rle_cap_overflow.frames` | Buffer RLE 超容量截断 | `--mode buffer --rate 20M --samples 400 --channels 0,2 --threshold 1.6 --trigger none --pre-trigger 10 --rle on`；覆盖 `order=3 flags.bit0=1`，按最小非零通道字节数对齐截断至 `240` 采样并置 `overflow=true` |
| `synth_stream_ok.frames` | Stream 正常结束 | `--mode stream --rate 20M --samples 256 --channels 0,1,5 --threshold 1.6 --rle auto`；验证 `rle_enabled=false`、`pre=0`（线上 `0x11` 字节 8–12 恒为 `0`）与 `256` 采样逐点一致 |

## 6. 设备安全

- 抓包期间**不要**在 GUI 中执行固件升级。
- GUI 弹出升级提示时，选择取消，并把这个现象记录到 `scenarios.md`（这表示设备可能处于 `0x62` 状态，见 `DL16_PROTOCOL.md` 5.1）。
