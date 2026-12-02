# Replay fixture：抓包规程

本目录存放从真机录下的 USB 帧，用途有两个：

1. Gate 1 的 `hal/replay` 回放测试（SPEC `REQ-ARCH-07`）；
2. 冻结 `docs/DL16_PROTOCOL.md` 第 11 节中的 `[HIL-VERIFY]` 项（V1–V11）。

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
| S8（Gate 3 用，可选） | Stream 模式，3 通道 @ 20 MHz，采集 1 s | Stream 帧格式、order 6 | `S8_stream.pcapng` |

每个场景录完后，在本目录的 `scenarios.md` 中补一行：日期、上位机版本、MCU/FPGA 版本（GUI 的设备信息中可以看到）、设备地址 `D`，以及肉眼观察到的现象（例如 S2 中 PWM 是否持续输出）。

## 3. 文件约定

- 原始抓包文件（`.pcapng`）放在 `raw/` 下，**不提交到 git**（体积大，而且包含整条总线的数据）。只提交从中提取出的 `.frames` 文件和 `scenarios.md`。
- `.frames` 是 Gate 1 中 `tools/pcap2frames` 的输出格式，纯文本，每行一个 URB 的完成事件：
  ```
  <t_us> <OUT|IN> <ep_hex> <status> <len> <hex payload>
  ```
  - 只保留 `usb.device_address == D` 且端点为 `0x02` 或 `0x81` 的 Bulk 完成事件。
  - `hex payload` 是**原始的线上字节**（OUT 方向是交织后的数据），反交织由回放测试负责。
- 文件大小：单个 `.frames` 文件超过 5 MiB 时，S7、S8 可以只截取前 N 个 IN 包，并在 `scenarios.md` 中注明截取方式。

## 4. 设备安全

- 抓包期间**不要**在 GUI 中执行固件升级。
- GUI 弹出升级提示时，选择取消，并把这个现象记录到 `scenarios.md`（这表示设备可能处于 `0x62` 状态，见 `DL16_PROTOCOL.md` 5.1）。
