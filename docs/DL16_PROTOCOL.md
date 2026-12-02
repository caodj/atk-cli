# ATK-DL16 USB 协议真值表

| 项 | 内容 |
| :--- | :--- |
| 文档编号 | `PROTO-ATK-DL16-001`，Gate 0 交付物（`docs/SPEC.md` 第 4 节与 Gate 0） |
| 上游基线 | `reference/atk-logic`，commit `0dff562`（"update 2024.5.13"），`ATK-Logic.pro:L13` 中 `APP_VERSION_NUM=1066` |
| 引用格式 | `路径:L起-L止`，路径相对 `reference/atk-logic/`；`DESC` 表示 2026-12-02 在本机用 `lsusb -v` 读到的实际描述符 |
| 状态标记 | `[SRC]`：源码可以直接确定；`[DESC]`：描述符实测确认；`[HIL-VERIFY]`：源码无法确定，必须抓包或真机冻结；`[CLI]`：atk-cli 自己的决定，上游没有对应 |

凡是与 `docs/SPEC.md` 第 4 节不一致的地方，以本文为准。差异汇总在第 10 节。

---

## 1. USB 设备

| 项 | 值 | 状态 | 依据 |
| :--- | :--- | :--- | :--- |
| VID | `0x1A86`（QinHeng / WCH 通用厂商号） | `[SRC][DESC]` | `pv/static/util.h:L26` |
| PID | `0xFFCC` | `[SRC][DESC]` | `pv/static/util.h:L25` |
| 字符串描述符 | iManufacturer=`ATK`，iProduct=`ATK-Logic-Analyzer`，iSerial=`ATK22` | `[DESC]` | — |
| 速率 | High-Speed 480 Mbps，`bcdUSB 2.00`，`bcdDevice 2.00` | `[DESC]` | — |
| 配置 / 接口 | 1 个接口，`bInterfaceNumber 0`，Class `0xFF`（Vendor） | `[SRC][DESC]` | `pv/usb/usb_base.cpp:L66-L67` |
| 内核驱动 | 打开设备后调用 `libusb_set_auto_detach_kernel_driver(h, 1)` | `[SRC]` | `pv/usb/usb_base.cpp:L66` |
| OUT 端点 | `0x02`，Bulk，wMaxPacketSize 512 | `[SRC][DESC]` | `pv/usb/usb_control.cpp:L4` |
| IN 端点 | `0x81`，Bulk，wMaxPacketSize 512 | `[SRC][DESC]` | `pv/usb/usb_control.cpp:L5` |

**设备识别规则 `[CLI]`**：先按 VID/PID 过滤，然后必须走完第 5 节的握手，并以 MCU 应答 `buf[3]==0x61` 且 FPGA 信息应答中的名称字段（去除尾部 `\0`，**已冻结（第 12 节 Gate 2 实测）**：恰为 4 字节 `DL16`，见第 11 节 V11）为准确认型号；`level==1`（Plus）在 v1 允许接入并按普通版上限采集。iSerial 很可能是所有设备共用的固定字符串（只有一台样本，`[HIL-VERIFY]`），不得用来区分设备。

---

## 2. 链路层：两种下行格式

DL16 内部有 MCU 和 FPGA 两个下行接收方，共用同一个 OUT 端点 `0x02`，但帧格式不同。

### 2.1 MCU 原始帧（`SendToMCU`）`[SRC]`
- 长度固定 **512 字节**，**不加 CRC，也不做交织**：`pv/usb/usb_control.cpp:L476-L498`。
- 格式为 `0x0A | op | args… | 不关心的字节…`。上游的 `quint8 buf[512]` 没有初始化，后部是栈上的随机残留（`L436`、`L624` 等处）。**`[CLI]` 后部必须全部填 0。**
- 提交超时 100 ms：`pv/usb/usb_control.cpp:L490`。

### 2.2 FPGA 指令帧（`Write(code, data)`）`[SRC]`
组帧分 3 步：

1. 内层（`pv/usb/usb_control.cpp:L451-L458`）：`inner = code | (payload_len + 1) | payload`。第 2 字节是 `u8`，所以 `payload_len ≤ 254`。
2. 外层（`pv/usb/usb_control.cpp:L121-L137`）：
   ```
   00 00 00 00 00 00 00 00 | 0A | inner… | 0B | CRC32(inner) 4 字节小端
   ```
3. 传输层（`pv/usb/usb_control.cpp:L506-L551`）：外层帧补 0 到 2048 的整数倍，经 `convert_to_device`（2.4 节）交织后，作为一次 Bulk OUT 提交，超时 100 ms（`L526`）。

### 2.3 CRC32 `[SRC]`
- 算法：查表法，`crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8)`，**初值 0**，结果异或 `0xFFFFFFFF`（`pv/static/util.cpp:L170-L181`）。
- 码表（`pv/static/util.cpp:L135`）已用脚本逐项比对，与标准反射多项式 `0xEDB88320` 的码表完全一致。
- 注意：标准 CRC-32（zlib）的初值是 `0xFFFFFFFF`，这里是 0，所以**不能**直接调用 zlib 的 `crc32()`。
- 长度 < 1 时返回 `0xFFFFFFFF`（`L172-L173`），实际组帧时不会出现这种情况。

**测试向量**（交织前的外层帧，由上游码表与算法计算得出，Gate 1 单测必须逐字节复现）：

| 帧 | CRC | 外层帧（hex） |
| :--- | :--- | :--- |
| `0x10` 读设备信息 | `0xC23ADD38` | `00×8 0a 10 01 0b 38 dd 3a c2` |
| `0x15` 停止 | `0xBF4D297D` | `00×8 0a 15 01 0b 7d 29 4d bf` |
| `0x18` 退出 | `0x0AE35730` | `00×8 0a 18 01 0b 30 57 e3 0a` |
| `0x17` PWM0 开 100 kHz / 30% | `0x1A2C53FD` | `00×8 0a 17 0a 11 d0 07 00 00 58 02 00 00 0b fd 53 2c 1a` |
| `0x17` PWM0 关 | `0xC91738EC` | `00×8 0a 17 02 10 0b ec 38 17 c9` |
| `0x11` HIL-02 参数（Buffer，阈值 1.7 V，20 MHz，深度 1 000 000，触发前 100 000） | `0x18B682D4` | `00×8 0a 11 0e 80 11 06 40 42 0f 00 00 a0 86 01 00 00 0b d4 82 b6 18` |
| `0x12` HIL-02 触发（CH0 上升沿，等待触发，10 字节载荷） | `0xFD568331` | `00×8 0a 12 0b 90 00 00 00 00 00 00 00 00 00 0b 31 83 56 fd` |

### 2.4 2048 字节交织 `[SRC]`
每 2048 字节为一块，把块看作 1024 个 `u16`（主机字节序，x86/arm64 上即小端）：

- `convert_to_device`（`pv/usb/usb_base.cpp:L119-L140`）：`dst_u16[q*256 + j] = src_u16[4*j + q]`，其中 `q∈0..3`、`j∈0..255`。也就是把"每 4 个 u16 一组"拆成 4 个 512 字节的平面。
- `convert_to_pc`（`pv/usb/usb_base.cpp:L96-L117`）：上面的逆变换。
- 两者互为逆运算（SPEC `REQ-PROTO-06`）。长度必须是 2048 的整数倍。上行时不足 2048 的尾部直接丢弃（`pv/usb/usb_control.cpp:L163-L164`、`L324-L326`）。

---

## 3. 链路层：上行帧

### 3.1 读取方式 `[SRC]`
- 采集期间：异步 Bulk IN 传输池，每个传输 16 384 字节，池上限 40 个（`pv/usb/usb_base.h:L20-L22`），每次读取超时 1200 ms（`pv/thread/thread_read.cpp:L31`）。Buffer 模式下的实际并发数为 `min(16, ceil(depth×nch/ceil(sec)/250e6×40))`（`pv/thread/thread_work.cpp:L89-L96`）。
- 同步读（握手、排空）：`libusb_bulk_transfer` 读 512 字节（默认值，`pv/usb/usb_control.h:L67`）或 2048 字节，超时 50 ms（`pv/usb/usb_control.cpp:L306-L333`）。
- **只有** 512 字节以内的短包（MCU 应答）不做反交织；≥ 2048 字节的数据先截断到 2048 的整数倍，再调用 `convert_to_pc`（`pv/usb/usb_control.cpp:L324-L331`）。

### 3.2 帧格式 `[SRC]`
```
0A | order(1..6) | len(u16 LE) | payload[len] | 00 | 0B
```
总长 `len + 6` 字节（`pv/data/analysis.cpp:L3-L34`）。上游解析器的行为如下，CLI 必须复刻：

- 帧头判定：`byte==0x0A` 且下一字节在 `1..6` 之间（`L3-L11`）。
- 帧尾判定：`p[len+4]==0x00 && p[len+5]==0x0B`，且帧尾必须落在剩余数据之内（`L13-L21`）。
- 长度判定：`0 < len < 剩余字节数 − 1`（`L23-L34`）。
- 判定失败时只前进 1 字节，然后重新搜索帧头（`L70-L71`），即**自同步**：payload 中出现的伪 `0x0A` 会被下一次帧尾校验过滤掉。
- 解析不完的尾部残片保留下来，与下一次 USB 读取的数据拼接后再解析（`pv/data/analysis.cpp:L77-L94`；`pv/thread/thread_work.cpp:L135-L154`、`L384`）。

`[CLI]` 加固要求（SPEC `REQ-PROTO-05`）：残片缓冲容量固定为单次传输的大小；残片超过容量即判为 `CORRUPT` 流，返回 `USB_IO`。

### 3.3 上行 order 一览 `[SRC]`
payload 中的偏移均从 payload 首字节开始计数。

| order | 名称 | payload 布局 | 依据 |
| :---: | :--- | :--- | :--- |
| 1 | 通道数据 | `[0]` 通道号（u8，上游注释说"占 2 字节"，但只读取 `[0]`）、`[1]` 未用、`[2..]` 数据（第 6 节） | `pv/thread/thread_work.cpp:L159`、`L162-L228` |
| 2 | 设备信息 | 见 5.2 | `pv/thread/connect.cpp:L117-L144` |
| 3 | 触发偏移 / 裁剪 | 见 7.2 | `pv/thread/thread_work.cpp:L230-L315` |
| 4 | 应答 | `[2]` 被应答的指令码；对 `0x12` 的应答，`[3]==3` 表示参数合法 | `pv/thread/thread_work.cpp:L316-L330` |
| 5 | 进度 | `[2..6]` 40 位小端计数（Buffer 模式下是已采集的采样数） | `pv/thread/thread_work.cpp:L347-L380` |
| 6 | 传输完成 | Stream 模式下 `[2]==1` 表示超容量；Buffer 模式下 payload 不使用 | `pv/thread/thread_work.cpp:L331-L346` |

注意：order 3–6 的有效字段也从 `[2]` 开始，`[0..1]` 的含义不明（推测同为通道号或保留位）。`[HIL-VERIFY]` 用抓包确认 `[0..1]` 的取值。

---

## 4. 指令表

### 4.1 MCU 指令（512 字节原始帧）
| op | 含义 | 参数 | atk-cli | 依据 |
| :---: | :--- | :--- | :--- | :--- |
| `0x80` | 进入 Bootloader | `BOOTLOADER_ENTER_KEY` | **禁止** | `pv/usb/usb_control.cpp:L630-L637` |
| `0x81` | 读 MCU 版本 | — | 使用 | `pv/usb/usb_control.cpp:L622-L628` |
| `0x82` / `0x83` | MCU 升级进入 / 数据 | key / 数据块 | **禁止** | `pv/usb/usb_control.cpp:L639-L670` |
| `0x84` | 重启 MCU | — | **禁止** | `pv/usb/usb_control.cpp:L672-L678` |
| `0x85` / `0x86` | FPGA 升级进入 / 数据 | key / 数据块 | **禁止** | `pv/usb/usb_control.cpp:L639-L670` |
| `0x87` | 置复位态 | `[2]` 为 `1` 表示唤醒 FPGA，`0` 表示休眠 | 使用（见 8.3） | `pv/usb/usb_control.cpp:L434-L441` |
| `0x88` | 读复位态 | — | 不使用（上游也没有调用方） | `pv/usb/usb_control.cpp:L443-L449` |

### 4.2 FPGA 指令（2.2 节组帧）
| code | 含义 | payload | 依据 |
| :---: | :--- | :--- | :--- |
| `0x10` | 读设备信息，触发 order 2 | 空 | `pv/usb/usb_control.cpp:L618-L620` |
| `0x11` | 采集参数 | 13 字节，见 7.1 | `pv/usb/usb_control.cpp:L680-L682` |
| `0x12` | 简单触发并启动采集，触发 order 4 | **10 字节，见 7.3（§12.1 冻结）** | `pv/usb/usb_control.cpp:L684-L686` |
| `0x15` | 停止，触发 order 4 `[2]=0x15` | 空 | `pv/usb/usb_control.cpp:L706-L708`；`pv/thread/thread_work.cpp:L322-L323` |
| `0x17` | PWM | 见第 9 节 | `pv/usb/usb_control.cpp:L688-L704` |
| `0x18` | 退出 | 空（上游在窗口关闭 `pv/draw/frameless_window.cpp:L265` 调用；atk-cli 正常退出不发，避免打断 PWM） | `pv/usb/usb_control.cpp:L710-L713` |

---

## 5. 握手与识别

### 5.1 MCU 版本 `0x81` `[SRC]`
应答是 512 字节以内的原始短包（不做反交织），`pv/thread/connect.cpp:L69-L102`：

| 字节 | 含义 |
| :---: | :--- |
| 0–2 | 固定为 `0A 81 01` |
| 3 | `0x61` 表示正常 APP；`0x62` 表示设备处于升级 / Bootloader 态（上游随即进入升级流程，`L93-L101`） |
| 4, 5 | MCU 版本 = `[4]×10 + [5]` |
| 6 | 硬件版本 `deviceVersion` |
| 7 | 未使用 `[HIL-VERIFY]` |
| 8 | `level`：`1` 表示 Plus，`0` 表示普通版 |

`[CLI]` 遇到 `[3]==0x62`，或者遇到上游"连续收到 `buf[0]>200 && buf[511]>200` 的包就自动进入 Bootloader"的情形（`pv/thread/connect.cpp:L44-L55`），**一律**返回 `NO_DEVICE`，`hint` 写"设备处于固件升级态，请使用官方上位机恢复"。不得发送任何升级类指令。

### 5.2 FPGA 信息 `0x10` 到 order 2 `[SRC]`
`pv/thread/connect.cpp:L111-L144`：

| payload 偏移 | 含义 |
| :---: | :--- |
| 2 | FPGA 状态，`1` 表示正常，其他值表示"FPGA 状态异常" |
| 3 | USB 速率：`2` 表示 2.0，`3` 表示 3.0 |
| 4 | 未使用 `[HIL-VERIFY]` |
| 5, 6 | FPGA 版本 = `[5]×100 + [6]`，上游要求 ≥ 115（`ATK-Logic.pro:L15`） |
| 7, 8 | 要求的最低上位机版本 = `[7]×100 + [8]`，上游 APP 版本为 1066（`ATK-Logic.pro:L13`） |
| 9..len−1 | 型号名称，本地 8 位编码字符串（上游 `pv/draw/frameless_window.cpp:L602` 未硬编码比对字面量；**已冻结（第 12 节 Gate 2 实测）**：恰为 4 字节 `DL16`，无 `\0` 填充，见第 11 节 V11） |

`[CLI]` 版本门限：FPGA 版本 < 115 或 `payload[2] != 1` 时返回 `NO_DEVICE` 并提示升级/恢复固件；`[7..8]` 只记录在 `list` 中，不拦截，因为 atk-cli 不是官方上位机，版本号体系不同。

`[CLI]` 型号名称长度上限：剥离尾部 `\0` 后，atk-cli 最多保留 64 字节的型号名称。

### 5.3 上游连接时序 `[SRC]`
`pv/thread/connect.cpp:L36-L183`，CLI 的 `open` 流程按此精简：

1. 等 300 ms（`L38`）。
2. `0x81`，然后循环同步读，排空 MCU 缓存（最多约 1100 次，`L41-L65`）。
3. 再发 `0x81`，读应答并解析（5.1）。如果是 `0x61`：上游发 `0x87 0` 再发 `0x87 1`，然后最多排空 2000 次（`L77-L90`）。
4. `0x10`，同步读 2048 字节，解析 order 2（5.2）。
5. 第 2–4 步失败时，每隔 300 ms 重试，最多 5 次（`L28`、`L156-L160`）。
6. 成功后：关闭两路 PWM（`0x17 [0x20]`，再发 `0x17 [0x10]`），等 30 ms，发 `0x87 0` 让 FPGA 休眠，再同步读一次（`L171-L182`）。

`[CLI]` 保留第 2 步的排空，但改为在第一次发 `0x81` **之前**有界排空（每次同步读 50 ms，最多 1000 次），只发一次 `0x81`；不做第 1 步的 300 ms 等待和第 5 步的重试（握手失败直接报错）。

`[CLI]` 第 3 步与上游一致，发 `0x87 0` → `0x87 1`（每次后排空其 512 字节 MCU 应答）：已唤醒的 FPGA 不回应 `0x10`，必须经历一次唤醒（§12 实测）。第 4 步收到 order=2 后排空其重复帧。偏离上游的地方：**第 6 步不关 PWM、不发 `0x87 0` 让 FPGA 休眠**，以保持前序 `atk-cli pwm` 开启的输出（见 8.3）。

---

## 6. 通道数据（order 1）

- 位序 `[SRC]`：每个通道单独成流，每字节 8 个采样，**LSB 在先**，即第 `n` 个采样 = `byte[n>>3] >> (n&7) & 1`（`pv/data/segment.cpp:L214-L231`）。上游 RLE 裁剪时把数据当作小端 `u64` 右移（`pv/thread/thread_work.cpp:L507-L516`），与此一致。
- 拼接方式 `[SRC]`：同一通道的各帧按到达顺序追加，位置单位是字节（`pv/thread/thread_work.cpp:L200`、`L215`）。各通道的帧交错到达，彼此独立。
- RLE `[SRC]`：开启时，`payload[2..]` 是 `(count:u8, value:u8)` 字节对，展开成 `count` 个 `value` 字节（`pv/thread/thread_work.cpp:L172-L182`）。
  - `count==0` 时等价于什么也不写（上游 `memset` 长度为 0）。
  - 奇数长度时，最后一对越界读 1 字节，这是上游的缺陷。
  - 上游单帧展开缓冲为 512 KiB（`L107`），没有做越界检查，这也是上游的缺陷。
- `[CLI]`：按 SPEC `REQ-PROTO-04` 做严格校验——奇数长度判为 `MalformedRle`；`count==0` 允许但不产出数据；未收到 order 3 前，单通道累计展开量超过 128 MiB 即判为 `MalformedRle`；展开数据先流式扣减 `skip_bits/8` 前导整字节后写入容量为 `ceil((depth+7)/8)` 的单通道位缓冲（其中 `+7` 用于容纳收尾移位对齐前尚未去除的 `0..7` 比特位偏移 `skip_bits & 7`），写满后的硬件突发对齐尾部字节直接截断丢弃。

---

## 7. 采集配置与触发

### 7.1 参数帧 `0x11`（13 字节）`[SRC]`
`pv/controller/session_controller.cpp:L222-L265`

| 字节 | 字段 | 编码 | 依据 |
| :---: | :--- | :--- | :--- |
| 0 | 模式 | `bit7` 表示 Buffer（为 0 时是 Stream），`bit6` 表示 RLE；`bit5` 时钟下降沿、`bit4..3` 滤波，上游都已注释掉，固定为 0 | `L226-L244` |
| 1 | 阈值 | `bit7` 为符号位（V<0 时置 1），`bit6..0 = |qRound(V×10)|` | `L247-L251` |
| 2 | 采样率码 | `selectHzIndex + 1`，即 7.4 节的序号 + 1 | `L253` |
| 3–7 | 每通道深度 `depth` | u40 小端，= `setHz / 1000 × setTime_ms` | `L258-L260`；`pv/static/util.cpp:L183-L190` |
| 8–12 | 触发前深度 `pre` | u40 小端；Buffer 模式 = `(u64)(depth/100 × pct)`（`depth/100` 为整数除法）；`[CLI]` Stream 模式固定 `pre = 0`（字节 8–12 恒为 `0`；**已冻结**，见第 11 节 V12 与 §12.3） | `L262-L264` |

阈值取整 `[SRC]`：上游的 Qt 版本不确定（`ATK-Logic.pro` 中没有锁定）。正半轴 `qRound(x) = floor(x+0.5)`，例如 1.65 V 编码为 17，0.25 V 编码为 3。负半轴遇到 .5 时，Qt5 向 +∞ 取整，Qt6 远离 0 取整，两者不同。`[CLI]` 统一采用"远离 0 取整"，并回显 `actual_threshold_v`。范围 −5.0 到 5.0 V（`qml/session/Session.qml:L110-L111`；`qml/session/content/SetContent.qml:L681-L682`）。

### 7.2 触发偏移帧（order 3）`[SRC]`
`pv/thread/thread_work.cpp:L230-L315`，每次采集只允许收到 1 次，重复收到即报错（`L232-L235`）。

| payload 偏移 | 字段 |
| :--- | :--- |
| 2–6 | `trig_off`，u40 小端 |
| 7 起，每通道 5 字节 × 16 通道 | `bytes[ch]`，u40 小端，表示该通道已写入设备缓存的字节数（只有 Buffer 模式有这部分） |
| 其后 1 字节（仅 Buffer + RLE） | `bit0` 超容量，`bit1` 超带宽 |

裁剪规则（Buffer 模式）：
- 如果 `bytes[ch] ≠ 0` 且 `bytes[ch]×8 > depth`，则 `skip_bits[ch] = bytes[ch]×8 − pre − trig_off`；否则为 0（`L265-L268`）。
- 超容量时（`L284-L300`）：设 `min` 为已启用通道中最小的非 0 `bytes`，则 `skip_bits[ch] = (bytes[ch] − min) × 8`，并结束采集。
- 超带宽时：直接结束采集（`L301-L305`）。
- 裁剪的执行：先按整字节丢弃（`L184-L198`），剩余不足 8 位的部分在采集结束后整体移位（`L502-L538`）。
- 落盘后，触发点位于序号 `pre` 处（`L544-L545`）。

### 7.3 触发帧 `0x12`（10 字节，已冻结）
`pv/controller/session_controller.cpp:L274-L322`（位编码依据）+ `§12.1` 真机冻结

- 载荷**恰为 10 字节**。设备只对 10 字节载荷执行条件等待：9/11/12 字节一律立即开始采集，字节 8 的“0=等待”语义只在 10 字节时成立（§12.1 E01/E02/E19/E20）。
- 字节 `k`（`k=0..7`）编码通道 `2k`（高半字节）和 `2k+1`（低半字节）。半字节的 4 位从高到低依次为 `[enable, high, falling, rising]`（`[SRC]` 位布局来自上游 `session_controller.h:L13` 枚举）。
- 条件半字节冻结值（位 3 恒为使能位；依据 §12.1 黑盒实验与 Master 2026-12-02 复测）：

| 半字节 | 含义 | 依据 |
| :---: | :--- | :--- |
| `0x8` | 低电平（low） | E06；PWM0 开启时 5/5 次 t=0 电平为 0（§12.1 复测） |
| `0x9` | 上升沿（rising） | E03（5/5 t=0 rising） |
| `0xA` | 下降沿（falling） | E04（5/5 t=0 falling） |
| `0xB` | 双沿（either） | Master 复测：`b0 …` 2/2 完成，t=0 分别为 falling、rising |
| `0xC` | 高电平（high） | E05（5/5 t=0 电平为 1） |
| `0xF` | 启用但无条件（不关心，恒真，通道照常回传） | E08、E29 |
| `0x0` | 未启用（不采集、不回传） | §12.1 首轮 + E21..E25 |

- 字节 8：`1` 表示立即采集（即 `--trigger none`），`0` 表示等待触发。
- 字节 9：恒为 `0`（官方样本恒 `00`；E10..E14 证明其对立即/等待判定无效）。
- 多个条件之间是 **AND**（已冻结，E26/E27：不可满足分支等待超时、可满足分支 t=0 同时命中且两通道数据同时回传）。边沿∧边沿要求两个边沿在同一采样同时出现，实际信号上几乎不可能满足（E28 永不触发），`atk-cli` 在下发前拦截（退出码 2，`[CLI]` 策略，见 `constants.hpp` 的 `k_trigger_max_edge_conditions`）。
- **禁止下发 16 个半字节全部为 0 的载荷**（E21..E24：设备立即开始采集、progress 爬升但不回传数据也永不完成的退化态）。编码器在 `encode_trigger_payload` 内拒绝（`[CLI]` 防护）。
- 多通道采集 + 单触发条件：非触发通道用 `F` 填充（恒真不阻塞 AND，且照常回传数据，E29/HIL-03 模式）。
- 触发点精确落在裁剪后位流的采样序号 `pre`（`trig_off ≈ depth − pre + 0..8`，§7.2 的 skip_bits 计算已由探针验证）。

### 7.4 采样率码表 `[SRC]`
| 序号 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 |
| :--- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Hz | 1M | 2M | 4M | 5M | 10M | 20M | 25M | 40M | 50M | 100M | 200M | 250M | 500M | 1G |
| 下发码 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 |

依据：静态模型 `qml/session/content/SetContent.qml:L600-L613`；动态构建 `L1224-L1262`。动态列表按升序追加，被过滤掉的只会是尾部的档位，所以 `currentIndex` 和上表的序号始终对应。上游对序号的合法性检查范围是 `0..13`（`qml/session/Session.qml:L108-L109`）。

可用性：
- 普通版 Buffer 模式：0–11。
- Plus 版 Buffer 模式：0–12，通道数 ≤ 8 时还可用 13。
- Stream 模式：0–9，且要求 `Hz × 通道数 ≤ 320e6`（`L1225-L1227`、`L1238-L1239`、`L1253-L1261`）。

### 7.5 深度上限 `[SRC]`
`qml/session/content/SetContent.qml:L1270-L1289`
- Buffer 模式不开 RLE：普通版 `depth × 通道数 ≤ 1e9`，Plus 版 ≤ 3.5e9。
- `[CLI]` 实测（§12）：普通版不开 RLE 时每通道 `depth ≤ 62.5M`，与通道数无关（GUI 公式在少通道时偏宽）；atk-cli 两条同时校验，`--rle auto` 在超出任一条时开启 RLE。
- 开 RLE 时上限再放大 10 倍。
- GUI 只在所选时长超过不开 RLE 的上限时才把 RLE 打开（`rle:true`，`L588`、`L1289`）。

### 7.6 Buffer 采集时序 `[SRC]`
`pv/data/session.cpp:L108-L153`；`pv/thread/thread_work.cpp:L65-L560`

1. `0x87 1`，然后同步读一次（`fpgaActive`，`pv/data/session.cpp:L411-L421`）。
2. 循环同步读，排空缓存（`L118-L119`）。
3. `0x11` 参数帧，**等待 30 ms**（`L123`）。
4. `0x12` 触发帧。
5. 启动异步读：
   - 收到 order 4 `[0x12, ≠3]` → 参数异常；
   - 收到 order 5 → 进度；进度 > `pre` 即视为已经触发（`pv/thread/thread_work.cpp:L361-L372`）；
   - order 3 → 裁剪信息；
   - order 1 → 通道数据；
   - order 6 → 采集完成。
6. 连续 20 次（每次约 100 ms）没有读到数据，上游判为"应答超时"（`L412-L419`）。
7. 结束时：停止读线程，发 `0x15`，再循环同步读排空，最多 1000 次（`L471-L497`）。
8. GUI 在采集完成、且两路 PWM 都已关闭时才发 `0x87 0`（`qml/session/Session.qml:L318-L321`）。

`[CLI]` Buffer `[READOUT]` 阶段总超时：
- `总超时 = max(2 s, (samples − pre) / rate + 3 × samples / 20e6 s)`。`20e6` 为实测读出速率（约 20.5e6 行/s，与通道数无关，见 §12）；此前沿用上游 `pv/thread/thread_work.cpp:L89-L96` 的 `250e6` 吞吐常量（见 3.1 节），少通道时低估。

`[HIL-VERIFY]`（均已冻结，见第 11 节与 §12.1）：
- 等待触发期间，设备周期性发送 order 5（**已冻结 2026-12-02**：等待期间恒等于 `pre`、约 0.5 ms 一帧，采集期间爬升到 `depth`，§12.1）；
- order 3 在数据回传前到达、order 6 为完成帧（**已冻结 2026-12-02**，§12.1 探针观测，第 11 节 V5）。

---

## 8. 复位态与 PWM 的关系（影响 atk-cli 清理策略）

### 8.1 源码事实 `[SRC]`
- GUI 打开 PWM 前先 `fpgaActive()`，也就是发 `0x87 1`（`qml/session/content/SetContent.qml:L1021-L1029`）。
- 两路 PWM 都关闭后，GUI 才发 `fpgaDormancy()`，即 `0x87 0`（`L1033-L1034`、`L1144-L1145`）；采集结束后也一样，只在两路都关时才休眠（`qml/session/Session.qml:L318-L321`）。
- 每次采集前，GUI 都会发 `0x87 1`，此时 PWM 可能正在运行（`pv/data/session.cpp:L116`）。

### 8.2 推论
- `0x87 0` 很可能会停掉 PWM 输出，所以 GUI 才刻意避开。
- 在 PWM 运行时发 `0x87 1` 应当是安全的，因为 GUI 每次采集都这么做。
- `[HIL-VERIFY]`（**均已冻结 2026-12-02**，见第 12 节 V6 行）：
  - (a) `0x87 0` 是否会停掉 PWM：实测不会——休眠再唤醒后 PWM 仍以原配置输出；
  - (b) `0x87 1` 是否会打断正在运行的 PWM：实测不会（PWM 运行中发 `0x87 1` 后采集测得输出不变）。
  - (c) **主机关闭 USB 句柄、进程退出后，PWM 是否继续输出**。HIL 用例依赖"`atk-cli pwm` 进程退出后，PWM 仍在输出"。注意：官方 GUI 点关闭窗口会在 `FramelessWindow::windowClose()`（`pv/draw/frameless_window.cpp:L261-L268`）主动下发 `CloseAllPWM()`、`0x18` 与 `0x87 0`，因此验证时必须用 `kill -9` 强杀 GUI 进程！

### 8.3 `[CLI]` 策略（同步修订 SPEC `REQ-HAL-01`，v1.5 依据 §12 实测更新）
- 实测（§12）：(a) `0x87 0` → `0x87 1` 后 PWM 仍按原配置输出（休眠期间是否短暂中断无法用同一设备观测）；(b) `0x87 1` 不打断 PWM；(c) 进程退出后 PWM 继续输出。
- `open` 握手与上游一致发 `0x87 0` → `0x87 1`（否则 FPGA 不回应 `0x10`）。
- `capture`、`pwm`、`list` 结束时**均不发** `0x87 0` 与 `0x18`，FPGA 保持唤醒。
- 只有 `reset` 才执行"关闭两路 PWM，再发 `0x87 0`"。
- 不需要 `capture --pwm0` / `--pwm1` 备选方案。

---

## 9. PWM `0x17` `[SRC]`
`pv/controller/session_controller.cpp:L351-L374`；`pv/usb/usb_control.cpp:L693-L704`

- 开启：`[sel, period:u32 LE, high:u32 LE]`。
  - `sel` 为 `0x11` 时是 PWM0，`0x21` 时是 PWM1。
  - `period = qRound(200e6 / f)`。
  - `high = qRound(period × duty / 100)`。
- 关闭：PWM0 发 `[0x10]`，PWM1 发 `[0x20]`。上游 `CloseAllPWM` 先发 `[0x20]` 再发 `[0x10]`。
- 时钟：200 MHz，由公式推出。**已冻结**（第 12 节 V9：100 kHz/30% 高 3000/低 7000 ns 误差 0；§12.3：1 MHz=200、500 kHz=400 counts 整分频吻合；§12.5：默认阈值采集 CH0/CH1 频率/占空比误差 0）。
- GUI 的输入范围：
  - 频率为整数，单位可选 Hz / kHz / MHz；Hz、kHz 档上限 999，MHz 档上限 20，所以总范围是 1 Hz–20 MHz（`qml/session/content/SetContent.qml:L1053-L1075`）。
  - 占空比为整数 1–99%（`L1092-L1093`）。
- `actual_freq_hz = 200e6 / period`；`actual_duty_pct = high / period × 100`。
- 上游的 `maxHz` 是 `qint32`，最大值为 `2e8`，即 f=1 Hz 时 `period=2e8`，不会溢出。

---

## 10. 与 SPEC v1.2 第 4 节的差异（本文为准，SPEC 已同步修订）

| # | SPEC v1.2 原文 | 本文结论 |
| :--: | :--- | :--- |
| 1 | 第 4 节部分行号是估计值（如 `session_controller.cpp:L224-L238`） | 以本文行号为准，SPEC 第 4 节改为引用本文 |
| 2 | 1-bit 位序标为 `[HIL-VERIFY]` | 源码确定为 LSB 在先（第 6 节），降级为只需在 HIL 中回归 |
| 3 | CRC 码表标为 `[HIL-VERIFY]` | 已与 `0xEDB88320` 码表逐项比对一致；初值为 0，不同于 zlib |
| 4 | `REQ-HAL-01` 清理流程含 `0x87 0` | 改为只有 `reset` 才发（第 8 节） |
| 5 | 没有提到 MCU 的 Bootloader 应答 | 新增 `0x62` 与"`>200` 字节包"两种情形，一律按 `NO_DEVICE` 处理（5.1） |
| 6 | 没有提到 FPGA 版本门限 | 新增 FPGA 版本 ≥ 115 的要求（5.2） |
| 7 | 没有提到 MCU 原始帧的填充 | `[CLI]` 后部填 0（2.1） |

## 11. `[HIL-VERIFY]` 清单与抓包方法

抓包方法见 `tests/replay/fixtures/README.md`。下表的场景编号对应该文件中的场景表。

| ID | 待确认项 | 方法 | 场景 |
| :--- | :--- | :--- | :--- |
| V1 | order 3–6 payload `[0..1]` 的含义 | 抓包，看各 order 帧的前 2 字节 | S3、S4 |
| V2 | MCU 应答 `[7]`、order 2 `[4]` 的含义 | 抓包；只记录，不参与判定 | S1 |
| V3 | 多通道触发是 AND 还是 OR，多个边沿条件同时设置的语义（**已冻结 2026-12-02**：多条件 AND，见 §12.1 E26/E27；边沿∧边沿几乎不可能同采样满足，CLI 拦截，见 E28；`B`=双沿可用，见 E33） | GUI 设 CH0 下降沿 + CH1 高电平（PWM0 50 kHz、PWM1 1 kHz）；再设 CH0 上升沿 + CH1 上升沿，观察触发点（已由探针实验替代） | S5 |
| V4 | 等待触发期间是否周期性发送 order 5 | 无激励时进入等待，抓包 ≥ 3 s | S6 |
| V5 | order 3 与 order 6 的到达顺序 | **已冻结 2026-12-02**（§12.1 探针观测：order=3（trig_off / 每通道字节数）在数据回传前到达并被裁剪逻辑使用，order=6 为完成帧、完成后设备改连发 order=6 重复帧；Gate 2/3 全部 Buffer 采集 t=0 边沿逐一命中为等价回归） | S4 |
| V6 | `0x87 0` / `0x87 1` 对 PWM 的影响 | PWM0 开启后，GUI 执行一次采集，用另一台仪器或 DL16 自身的 CH 观察 PWM | S2、S4 |
| V7 | 关闭 USB 句柄、进程退出后，PWM 是否持续输出 | GUI 开 PWM0 后用 `kill -9` 强杀 GUI（避开 `windowClose()` 主动关 PWM），观察 PWM | S2 |
| V8 | 设备序列号是否全部为 `ATK22` | 有第 2 台设备时用 `lsusb -v` | — |
| V9 | PWM 时钟是否为 200 MHz | **已冻结**（§12 V9：100 kHz/30% 误差 0；§12.3：1 MHz=200、500 kHz=400 counts 整分频；§12.5：默认阈值采集误差 0） | Gate 2 |
| V10 | 0.1 V 阈值步进与 ±5 V 的边界是否被固件接受 | **已冻结 2026-12-03**（Gate 3 真机，见 §12.6）：固件接受 ±5.0 边界字节（+5.0→`0x32`、−5.0→`0xB2`，Buffer/Stream 两模式均接受）与 0.1 V 步进（+1.1→`0x0B`、−0.3→`0x83`），采集完整交付数据。数据行为另记（§12.6）：负阈值按编码基准工作；正阈值 1.1..5.0 V 对 3.3 V 信号行为相同——正侧数字基准不随码值跟踪（朴素"恒低"模型被证伪），机制未定。抓包核对由 `atk-cli` `--log-level debug` 载荷回显 + 边界采集（G3-7）完成 | S3（由真机边界采集替代） |
| V11 | `order=2` `payload[9..len-1]` 型号字符串的精确字节与 `\0` 填充 | **已冻结 2026-12-02**（Gate 2 真机，见 §12）：型号为 4 字节 `DL16`，无 `\0` 填充（order=2 长度 13）；最低上位机版本 `[7..8]` = 1108 | S1（由真机握手读取替代） |
| V12 | Stream 模式下 `0x11` 帧字节 8–12（触发前深度 `pre`）是否为 `0` | **已冻结 2026-12-03**（Gate 3 真机实测，见 §12.3）：`atk-cli` Stream 模式下发的 `0x11` 字节 8–12 恒为 `00×5`，且流采集完整、逐采样无损，`pre = 0` 有效。抓包核对由 `--log-level debug` 回显的下发载荷完成 | S8（由真机 Stream 采集 + debug 载荷回显替代） |

## 12. Gate 2 真机实测记录（2026-12-02，DL16 普通版，MCU 1.9，FPGA 2.22，USB 2.0，端口 `1-2`）

测量工具：atk-cli 本身与只发 `0x81` / `0x87` / `0x10` / `0x15` 的最小 libusb 探针；夹具 `PWM0→CH0`。

| 项 | 结论 | 证据 |
| :--- | :--- | :--- |
| 应答包长 | MCU 应答（`0x81`、`0x87` 均有）是 **512 字节满包**；FPGA 应答是 2048 字节块。批量读缓冲大于应答时不会提前结束，要等到超时才返回，所以握手必须按应答长度读 | `0x81` → `0a 81 01 61 01 09 02 00 00 …`；`0x87 x` → `0a 87 01 …` |
| `0x10` 何时回应 | **只有 FPGA 从休眠被 `0x87 1` 唤醒后才回应一次**；已唤醒时再发 `0x10`（含 `0x15` 之后）不回应 | 休眠→`0x87 1`→`0x10`：有 order=2；随后 `0x87 1`→`0x10`：0 字节 |
| 应答重复 | 设备会把同一应答帧重复发送一段后自行停止：`0x10` 之后约 0.5 MB（65 ms 内），`0x15` 之后约 1.2 MB 的 order=6（35 ms 内）。打开设备时必须先排空，读到应答后也要排空 | 探针统计 IN 字节数 |
| V1（部分） | order=2 与 order=6 的 payload `[0..1]` 均为 `ff 00` | `0a 02 0d 00 ff 00 …`、`0a 06 03 00 ff 00 00 00 0b` |
| V2（部分） | order=2 `payload[4] = 0x10`；MCU 应答 `[7] = 0x00` | 同上 |
| V11 | 型号为 4 字节 `DL16`，无 `\0` 填充（order=2 长度 13）；最低上位机版本 `[7..8]` = 1108 | `… 08 44 4c 31 36 00 0b` |
| V6 (b) | PWM 运行时发 `0x87 1` 不打断 PWM | `pwm` 后 `capture` 测得 100 kHz / 30% |
| V6 (a) | `0x87 0` → `0x87 1` 休眠再唤醒后，PWM 仍以原配置输出（休眠期间本身无法用同一设备观测） | `0x87 0` 后 `capture`：仍为 100 kHz / 30% |
| V7 | 进程退出、句柄关闭后 PWM 继续输出，**不需要** `capture --pwm0/--pwm1` 备选方案 | `pwm --enable` 进程退出后 `capture` 测得 PWM |
| V9 | PWM 时钟 200 MHz：100 kHz 设定在 20 MHz 采样下测得 100000 Hz、高 3000 ns / 低 7000 ns，误差 0 | `capture --summary` |
| 深度上限 | 不开 RLE 时每通道最多 **62,500,000** 点（= 1e9 / 16），**与启用通道数无关**（缓存按 16 通道均分）；超出时设备对 `0x12` 回 order=4 状态 ≠ 3。开 RLE 后单通道 100M 点可采 | 250 MHz 单通道二分：62,500,000 接受，62,968,750 拒绝；HIL-09 |
| 读出速率 | Buffer 读出按"行"进行，约 **20.5e6 行/s**，与启用通道数无关（16 通道时约 41 MB/s，接近 USB 2.0 上限）。上游 `3 × samples × 通道数 / 250e6` 公式在少通道时低估约 10 倍，`[CLI]` 改为 `3 × samples / 20e6` | 20 MHz × 2M 点：1、4、16 通道读出均约 98 ms；单通道 10M / 20M 点：486 / 971 ms |
| order=5 | 采集期间持续发送，`[2..6]` 为已采集采样数，单调增长到 `depth`（V4 部分确认：立即采集时有；等待触发期间是否发送待触发可用后再测） | 20 MHz × 1M 点：1013 帧，1880 → 999792 |
| 触发 `0x12` **不生效** | 按上游源码编码的 `0x12`（§7.3）被设备接受（order=4 `[2]=0x12 [3]=0x03`），但设备**总是立即触发**：条件设在恒低通道的 `high` 或 `rising` 上也照样在约 `depth / rate` 后完成采集，`trig_off` 恒约为 `depth − pre`。设备要求的最低上位机版本为 1108，而开源上游为 1066，**推断触发帧格式在闭源新版上位机中已改变**，需用 Windows 官方上位机抓包（场景 S4/S5）确定 | `0x12 = f9 00 … 00 | 00`（CH0 不关心、CH1 上升沿）立即完成；CH1 全程为 0 |
| PWM 一次性异常 | 一次 `pwm --enable`（100 kHz / 30%）后实测输出为 114.9 kHz（高 3000 ns / 低 5700 ns）；先 `--disable` 再 `--enable` 恢复正常，此后 30 次休眠/唤醒与重复 enable 均未复现。发生前做过多次发 `0x15`、`0x87` 的探针实验，原因未定 | — |

### 12.1 第二轮：`0x12` 触发编码黑盒实验（2026-12-02，Gate 2 解阻塞）

**背景**：首轮结论“触发 `0x12` 不生效”（上表）阻塞性 HIL-02..05。本轮用黑盒探针系统枚举 `0x12` 编码假设，**找到了能让设备按条件等待触发的编码**，未改任何 `src/` 实现。

**实验工具**：`tests/hil/trigger_probe.cpp`（CMake 目标 `hil_trigger_probe`，独立可执行、不进 ctest）。复用 `src/` 的 hal/link/proto 做握手、组帧与 order 3/4/5/6 解析；按 §7.6 时序下发 `0x11` → 30 ms → `0x12`（载荷由命令行逐字节给定，支持任意长度），记录 order=4 应答、order=5 进度、完成耗时、order=3 `trig_off`/`bytes[ch]`，并把 CH0/CH1 数据按 `trig_off`/`pre` 裁剪后输出 t=0 ±16 采样的电平与边沿；结束时执行 `0x15` → 取消在途传输 → 有界排空（REQ-HAL-01；不发 `0x87 0`）。探针主动下发的每条指令都经白名单校验（REQ-PROTO-07）；`grep -rnE '0x8[02-6]\b' src tests`（含大小写变体）为空。

**夹具补充确认（C6）**：`pwm --ch 1 --freq 1k --duty 50 --enable` 后 `capture --rate 20M --samples 1M --channels 1 --trigger none --summary` 测得 CH1 频率 1000 Hz、占空比 50%、高/低各 500000 ns、0 glitch——**PWM1→CH1 连通**。另测得两路 PWM 全关时 CH0/CH1 恒为低（0 边沿），作为“不可满足条件”的筛选环境。

**找到的编码（ 冻结依据）**：

- `0x12` 载荷必须恰好 **10 字节**；9/11/12 字节一律立即开始采集（不走条件等待）。
- 字节 0..7：布局同 §7.3（字节 k：CH2k 占高半字节、CH2k+1 占低半字节；位 3=使能、2=高电平、1=下降沿、0=上升沿）。实测取值：`8`=低电平、`9`=上升沿、`A`=下降沿、`C`=高电平、`F`=不关心（恒真）；`B`=双沿（either），**可用**——首轮“`B` 不是双沿”系对 E07 的误读（E07 实际下发的是 `e0`=使能+高+下降沿），2026-12-02 Master 独立复测更正（见 E33）；`0`=禁用（不回传数据）。
- 字节 8：`0`=等待触发（所有使能半字节条件的 **AND**），非 0=立即采集；字节 9：无效（官方样本恒 `00`）。
- 多条件按 **AND**：`9c`（CH0 rising ∧ CH1 high）在 CH1 恒低时永不触发，双 PWM 可满足时 t=0 同时命中 CH0 上升沿与 CH1 高电平；边沿∧边沿（`99`，双 PWM）1.2 s 不触发（E28）：两个边沿在实际信号上几乎不可能同采样满足，`atk-cli` 在下发前拦截（`[CLI]`）。
- 只有半字节≠0 的通道回传 order=1 数据；多通道采集 + 单触发条件用 `F` 填充非触发通道（`F` 恒真不阻塞 AND，且该通道照常回传）：`f9`（CH0=F、CH1=rising）实测双通道回传、t=0 恰为 CH1 上升沿。
- 触发点精确落在裁剪后位流的采样序号 `pre`（order=3 `trig_off ≈ depth − pre + 0..8`；1M 样本、`pre=100000` 时触发点=100000，t=0 边沿逐一验证）。
- **禁止全 `0` 使能载荷**：16 个半字节全部缺使能位时设备立即开始采集、progress 爬升到 depth，但不回传数据也永不完成（退化态，只能 `0x15` 解围）；半字节缺使能位但其它通道有效时被忽略。

**判定（C2）**：(a) 不可满足条件（PWM 关、CH0 rising）连续 3 次全部等待至超时（progress 恒等于 `pre`，从未超过）；(b) 可满足条件 rising、falling、high 各连续 5 次，t=0 ±1 采样内均出现对应边沿/电平。**硬件触发判定成立。**

**变体记录**（默认 `0x11` = `80 10 06 a0 86 01 00 00 10 27 00 00 00`，即 Buffer、阈值 1.6 V、20 MHz、depth=100000、pre=10000；`--timeout-ms` 1200–1500）。

| # | `0x12` 载荷（hex，空格分段） | 字节数 | 试验条件（PWM 状态/通道/类型） | 次数 | 观测（等待？/耗时/trig_off/t=0 电平边沿） | 结论 |
| :-- | :--- | :--: | :--- | :--: | :--- | :--- |
| E01 | `90 00 00 00 00 00 00 00 00` | 9 | PWM 关，CH0 rising | 1 | 立即完成（85 ms），trig_off=90008，t=0 无边沿 | 9 字节格式不走条件等待（复现首轮） |
| E02 | `90 00 00 00 00 00 00 00 00 00` | 10 | PWM 关，CH0 rising | 3 | 3/3 等待至超时；progress ≈3200 帧、恒等于 pre=10000 | **判定 (a) ✓** |
| E03 | 同 E02 | 10 | PWM0 100 kHz/30%，CH0 rising | 5 | 5/5 完成（~68 ms）；t=0 全部 rising | **判定 (b) rising ✓** |
| E04 | `a0 00 … 00 00` | 10 | 同上，CH0 falling | 5 | 5/5；t=0 全部 falling | **判定 (b) falling ✓** |
| E05 | `c0 00 … 00 00` | 10 | 同上，CH0 high | 5 | 5/5；t=0 电平均为 1 | **判定 (b) high ✓** |
| E06 | `80 00 … 00 00` | 10 | PWM 关（恒低），CH0 low | 1 | 立即完成 | `8`=低电平（恒低恒真） |
| E07 | `e0 00 … 00 00` | 10 | PWM0 100 kHz/30%，CH0（编码为使能+高+下降沿，首轮误标为 either） | 3 | 首轮 1/1 等待 1.2 s 不触发；复测 2/2 超时 | `e0`=高电平∧下降沿，AND 不可满足；当时据此误推“`B` 不是双沿”，已由 E33 更正 |
| E08 | `f0 00 … 00 00` | 10 | PWM0 开，CH0 don't care | 1 | 立即完成 | `F`=恒真 |
| E09 | `ff ff ff ff ff ff ff ff 00 00`（官方 V1.1.2.1 抓包载荷） | 10 | PWM 关 | 1 | 立即完成（88 ms） | 全 `F`=恒真 → 立即；官方“无触发采集”形态 |
| E10 | `ff×8 00 01` | 10 | PWM 关 | 1 | 立即完成 | 条件恒真时立即，与字节 9 无关 |
| E11 | `ff×8 01 00` | 10 | PWM 关 | 1 | 立即完成 | 同上 |
| E12 | `ff×8 01 01` | 10 | PWM 关 | 1 | 立即完成 | 同上 |
| E13 | `ff×8 ff 00` | 10 | PWM 关 | 1 | 立即完成 | 同上 |
| E14 | `90 00 … 00 01` | 10 | PWM 关，CH0 rising | 1 | 等待超时 | 字节 9 无效 |
| E15 | `90 00 … 01 00` | 10 | PWM 关，CH0 rising | 1 | 立即完成 | 字节 8=1 → 立即采集 |
| E16 | `90 00 … 01 01` | 10 | PWM 关，CH0 rising | 1 | 立即完成 | 同上 |
| E17 | `90 00 … ff 00` | 10 | PWM 关，CH0 rising | 1 | 立即完成 | 字节 8≠0 → 立即 |
| E18 | `90 00 … 00 ff` | 10 | PWM 关，CH0 rising | 1 | 等待超时 | 字节 9≠0 不影响等待 |
| E19 | `90 00×8 00 00 00` | 11 | PWM 关，CH0 rising | 1 | 立即完成 | 长度≠10 → 立即 |
| E20 | `90 00×8 00 00 00 00` | 12 | PWM 关，CH0 rising | 1 | 立即完成 | 同上 |
| E21..24 | `60/50/30/10 00×8 00 00` | 10 | PWM 关，无有效条件 | 各 1 | ack=3，progress 爬到 depth（超过 pre），无 order=3/order=6/无数据（2.5 s 后 `0x15` 解围） | 全部缺使能位 → 退化态；**禁止下发** |
| E25 | `10 ff ff ff ff ff ff ff 00 00` | 10 | PWM 关 | 1 | 立即完成 | “使能位取反”假设不成立：`F` 恒真项主导 |
| E26 | `9c 00 00 00 00 00 00 00 00 00` | 10 | PWM0 开，CH1 关（恒低） | 1 | 等待超时 | 多条件 = **AND**（不可满足分支） |
| E27 | `9c 00 00 00 00 00 00 00 00 00` | 10 | 双 PWM（100 kHz/30% + 1 kHz/50%） | 1 | 完成（70 ms）；t=0 CH0 rising 且 CH1=1；两通道各回传 ~12.5 KB | **AND ✓（可满足分支）**；触发通道与非触发通道数据同时回传 |
| E28 | `99 00 00 00 00 00 00 00 00 00` | 10 | 双 PWM（边沿∧边沿） | 1 | 等待 1.2 s 不触发 | 边沿∧边沿在实际信号上几乎不可能同采样满足，CLI 拦截（保留拦截，退出码 2） |
| E29 | `f9 00 00 00 00 00 00 00 00 00` | 10 | PWM1 1 kHz/50%，PWM0 关 | 1 | 完成（71 ms）；两通道各 ~12.8 KB；t=0 CH1 rising、CH0 无边沿 | **`F`=直通：多通道采集+单触发条件的编码形态 ✓（HIL-03 模式）** |
| E30 | 同 E02，`0x11` 字节 0=`00`（Stream 位清零） | 10 | PWM 开 / PWM 关各 1 | 2 | 完成 / 等待，行为与默认 `0x11` 相同 | `0x11` 字节 0 其它位不影响触发等待 |
| E31 | 同 E03，`0x11` 字节 0=`c0`（RLE 位） | 10 | PWM 开 | 1 | 正常完成 | 同上 |
| E32 | 同 E02，`0x11` 字节 0=`a0`（bit5） | 10 | PWM 开 / PWM 关各 1 | 2 | 完成 / 等待 | 同上 |
| E33 | `b0 00 00 00 00 00 00 00 00 00` | 10 | PWM0 100 kHz/30%（20 MHz、depth 100000、pre 10000、timeout 1500 ms） | 2 | 2/2 完成；t=0 分别为 falling、rising | **`B`=双沿（either）有效**，更正 E07 误读（2026-12-02 Master 独立复测） |
| E34 | `e0 00 … 00 00`（同 E07） | 10 | 同 E33 | 2 | 2/2 超时不触发 | `e0`=高∧下降沿，AND 不可满足（确认 E07 解读） |
| E35 | `d0 00 … 00 00` | 10 | 同 E33 | 2 | 2/2 超时不触发 | `d0`=高∧上升沿，AND 不可满足 |
| E36 | `80 00 … 00 00` | 10 | 同 E33（PWM0 开启） | 5 | 5/5 完成，t=0 电平均为 0 | `8`=低电平补充确认（E06 的 5 次重复） |

**其它观测（冻结补充）**：

- **V4 冻结**：order=5 在等待与采集期间都持续发送（约 0.5 ms 一帧）；等待期间数值**恒等于 `pre`**（预触发缓冲填满后停在 `pre`），采集期间爬升到 `depth`。上游“progress > pre 即已触发”的判定与此完全吻合。
- **order=4 应答**：`0x12` 后 t≈+4..14 ms 回 `[2]=0x12 [3]=3`（参数合法），随后重复发送一段。
- **`0x15` 停止**：等待超时或采集完成后发 `0x15`，200 ms 内均未观测到 order=4 `[2]=0x15` 应答（完成态后设备改为连发 order=6 重复帧）；有界排空正常，连续约 50 次实验设备保持健康、后续采集不受影响（REQ-HAL-02 的探针等价验证）。
- 立即触发完成时 t=0 附近无边沿（E01/E15 等）——“完成”≠“命中条件”，判定条件触发必须看 t=0 电平/边沿。

**复现命令**（仓库根目录；探针数值参数均为十进制）：

```bash
# 1) 可满足条件（期望 t=0 rising）
build/debug/atk-cli pwm --ch 0 --freq 100k --duty 30 --enable
build/debug/tests/hil_trigger_probe --payload "90 00 00 00 00 00 00 00 00 00" \
    --samples 100000 --pre-trigger 10 --rate 20000000 --timeout-ms 1500
# 2) 不可满足条件（期望 waiting=1 超时）
build/debug/atk-cli pwm --ch 0 --disable
build/debug/tests/hil_trigger_probe --payload "90 00 00 00 00 00 00 00 00 00" \
    --samples 100000 --pre-trigger 10 --rate 20000000 --timeout-ms 1500
# 3) PWM1→CH1 连通检查
build/debug/atk-cli pwm --ch 1 --freq 1k --duty 50 --enable
build/debug/atk-cli capture --out /tmp/p1.bin --rate 20M --samples 1M \
    --channels 1 --trigger none --summary
```

**对下一轮（实现）的修订要点**（已实施，2026-12-02 第二轮；同步冻结于 §7.3 与 SPEC §4.5）：`0x12` 载荷改 10 字节（字节 0..7 编码不变，捕获通道用条件或 `F` 半字节、未捕获通道用 `0`；字节 8：`--trigger none` 时置 1、否则置 0；字节 9 恒 0）；条件取值白名单为 `8/9/A/B/C/F`（`B`=双沿可用，据 E33 更正；边沿∧边沿组合由 CLI 拦截，据 E28）；拦截全 `0` 使能载荷与长度≠10 的载荷（编码器固定 10 字节）。

### 12.2 第三轮：HIL-03 全用例执行与 AND 反证（2026-12-02，Gate 2 回归）

**背景**：`0x12` 编码冻结（§12.1）后，SPEC §8 Gate 2 的 HIL-03（多条件 AND 回归用例）在 `atk-cli` 全编码路径（CLI 参数 → 编码器 → 下发）下执行。命令、退出码与耗时由脚本 `tests/hil/run_gate2.sh` 逐条记录并断言。

| 步骤 | 命令（摘要） | 退出码 | 观测 |
| :--- | :--- | :--: | :--- |
| PWM1→CH1 再确认 | `pwm --ch 1 --freq 1k --duty 50 --enable`；`capture --rate 20M --samples 1M --channels 1 --trigger none` | 0 | `stats` CH1：1000 Hz / 50%，误差 0（判定阈值 ≤1% / ≤2%）——夹具连通 |
| AND 主用例（可满足） | PWM0 50 kHz/50% + PWM1 1 kHz/50%；`capture --channels 0,1 --trigger 0:falling,1:high --pre-trigger 10` | 0 | `trigger_sample_index=100000`；t=0 ±1 采样（20 MHz 下 ±50 ns）内 CH0 `falling`（`t_ns=0`），`levels_at_t0` CH1==1；触发通道与电平通道数据同时回传（E27 的 CLI 等价） |
| CH1 恒 0 确认 | `pwm --ch 1 --disable`；`capture --channels 0,1 --trigger none` | 0 | `stats` CH1：`edges=0`、`idle_level=0`（全程恒 0） |
| AND 反证（不可满足分支） | 同主用例命令 + `--timeout-ms 1500` | 4 | `error.code=TRIGGER_TIMEOUT`，进程总耗时 2261 ms；AND 语义下 `1:high` 不可满足，设备等待直至超时（E26 的 CLI 等价） |
| AND 反证（可满足替代） | 同命令改 `--trigger 0:falling,1:low` | 0 | t=0 CH0 `falling`（`t_ns=0`）、`levels_at_t0` CH1==0 |

**结论**：E26/E27 冻结的多条件 AND 语义在 `atk-cli` 生成的 `0x12` 编码下成立——不可满足分支等待至超时（退出 4），可满足分支 t=0 同时命中 CH0 边沿与 CH1 电平，且各通道数据同时回传。PWM1→CH1 连通在本轮再次确认。同轮 HIL-01..HIL-09 全部通过（SPEC §8 第二轮执行结果表），HIL-04 的 5 轮触发超时（退出 4，2231–2273 ms）与 HIL-05 的 5 轮紧接采集（退出 0、`trigger_sample_index==pre`、首帧无残留）同为 REQ-HAL-01/REQ-HAL-02 的真机回归证据。

### 12.3 Gate 3 第一轮：Stream 真机实测与 V12 冻结（2026-12-03，MCU 1.9 / FPGA 2.22，端口 `1-2`）

**工具与环境**：atk-cli debug 构建（ASan/UBSan）；脚本 `tests/hil/run_gate3.sh`；全记录无损判定工具 `tests/hil/hil_stream_edge_check`（流式读取 `.bin`，统计每通道全部同向沿 rising→rising / falling→falling 间隔的最小/最大值，与配置周期比较 ±1 采样）。夹具 `PWM0→CH0` 1 MHz/50%、`PWM1→CH1` 500 kHz/30%（200 MHz PWM 时钟整分频：200 / 400 counts；20 MHz 采样下周期 20 / 40 采样，100 MHz 下 100 / 200 采样，均为精确整数）。

**V12 冻结证据**（`capture --log-level debug` 回显的待下发 `0x11` 载荷，与 `run_capture` 实际下发的 validated 配置逐字节一致）：

```text
100 MHz×3ch stream：0x11 payload: 00 10 0a 00 e1 f5 05 00 00 00 00 00 00
                    byte0=00(stream) byte1=10(1.6V) byte2=0a(code10=100M)
                    bytes3..7=e1 f5 05 00 00 (depth=100000000) bytes8..12=00×5
20 MHz×16ch stream：0x11 payload: 00 10 06 00 2d 31 01 00 00 00 00 00 00
                    byte2=06(code6=20M) bytes3..7=2d 31 01 00 00 (20000000)
```

`0x12` 载荷恒为 `ff ff ff ff ff ff ff ff 01 00`（16 通道 `F` 直通、立即采集）。流采集完整（`captured_samples` == 请求值、`triggered=false`、`trigger_sample_index=0`、`overflow=false`）且全记录同向沿间隔逐一等于配置周期 → **`pre = 0` 有效，V12 冻结**（第 11 节 V12 行同步更新）。

**C1：Stream 无损采集（每配置连续 3 次，脚本 `run_gate3.sh`，debug 构建）**

| 配置 | 轮次 | 退出 | 进程墙钟 | 设备侧 elapsed_ms | 全记录无损判定 |
| :--- | :--: | :--: | :--- | :--- | :--- |
| 100 MHz，3 通道（0-2），100M 点 | ×3 | 全 0 | 18810 / 18800 / 18695 ms | 1388 / 1388 / 1387 | CH0 全部 999999 个 rising→rising 与 falling→falling 间隔恰为 100 采样（偏差 0）；CH1 恰为 200（偏差 0）；无 ASan/UBSan 报告 |
| 20 MHz，16 通道（0-15），20M 点 | ×3 | 全 0 | 7666 / 7657 / 7704 ms | 1390 / 1391 / 1391 | CH0 间隔恰为 20；CH1 恰为 40（偏差 0）；无 ASan/UBSan 报告 |

**设备吞吐与交付机制（第一轮观察 + 假设标注）**：观测事实：C1 两个配置的设备侧 `elapsed_ms ≈ 1.39 s`，线速（USB 2.0 实测约 37.5 MB/s）下交付 37.5 / 40 MB 名义耗时约 1.0 / 1.07 s。注意 37.5–40 MB 远小于板上 128 MiB 缓存，因此“先以全速采集进板上缓存、再按线速排空”的**纯缓冲解释**与观测同样相容；“产率超线速时 FPGA 冻结整个逻辑域（采样计数器与 PWM 记录同步暂停）”只是能解释记录逐采样无损（同一 PWM 相位连续、每个高低电平游程宽度 min==max）的**假设之一**，第一轮实验不能区分两者。第二轮实验（§12.4）证明：仅靠产率超线速 + 主机正常读取不可触发溢出，而完全停读 ≥5 s 可稳定触发 order=6 超容上报；交付机制的确切微架构仍属假设，待后续抓包分析。

**C2（第一轮：超订阅注入，未触发溢出）**

按 SPEC §5.2 新增的隐藏入口 `--allow-stream-bandwidth-oversubscribe`（默认关、不在 --help 中）放开 §7.4 的 Stream 档位与 320e6 带宽上限（档位仍限普通版 0..11），逐轮记录命令/退出码/JSON 字段/墙钟（脚本 G3-3）：

| 注入配置 | 产率 | 轮次 | 观测 |
| :--- | :--- | :--: | :--- |
| 100 MHz × 16 ch，100M 点 | 1.6 GHz（上限 5 倍） | ×3 | 全部退出 0，`overflow=false`，`captured_samples=100000000`，CH0/CH1 全记录间隔恰为 100/200 采样（无损）；墙钟约 35.0 s；紧接的正常 Stream 采集全部退出 0 |
| 250 MHz × 16 ch，100M 点 | 4 GHz | 1 | 同上（退出 0、无损；设备接受 code 12 的 Stream 配置） |
| 100 MHz × 16 ch + 主机 SIGSTOP 3 s | — | 1 | 恢复后继续流式补齐，退出 0、`overflow=false`、数据无损（墙钟 37.9 s） |
| 100 MHz × 16 ch + 主机 SIGSTOP 30 s | — | 1 | atk-cli 自身 2 s 空窗守卫先触发：退出 5 `USB_IO`（"stream data gap exceeded 2 seconds"，主机侧判定，非设备 order=6） |

**第一轮结论（已被第二轮修正，见 §12.4；本轮标注）**：~~产率超订阅与 3 s 主机停顿均不触发 `order=6 payload[2]==1`~~——就"产率超订阅 + 主机正常读取"而言成立，但 §12.4 证明**完全停读 IN 端点 ≥5 s 后恢复时会立即上报超容**，故"主机可达的任何产率/停顿组合下均不回 order=6"的推断不成立；30 s 停轮次因 atk-cli 自身守卫未观测到设备行为（后续由隐藏入口 `--stream-host-stall-ms` 与独立探针补齐）。atk-cli 的 `exit 5 STREAM_OVERFLOW`（order=6 路径）保持实现，由离线回放 fixture 覆盖（`tests/replay/test_capture_replay.cpp` 场景 5）。Buffer+RLE 的超带宽（order=3 flags.bit1 → 同样映射 STREAM_OVERFLOW）在仅有 2 路 PWM 激励下亦不可达（最大 RLE 写带宽约 160 MB/s，远低于硬件上限；16 通道全翻转移需外部激励源）。**第二轮在同一固件上用完全停读 ≥5 s 稳定复现了设备侧 order=6 超容上报（见 §12.4）**。

**新发现（器件行为，影响 HIL 夹具选择）**：PWM 周期 ≥ 500 counts（如 400 kHz = 500 counts）时，20 MHz 采样下 CH 上每 20.32 ms（406,400 采样，Buffer 模式同样出现，100 MHz 采样无）出现 1 个采样宽度的孤立毛刺脉冲；周期 ≤ 400 counts（500 kHz=400、2 MHz=100、1 MHz=200）在 20/100 MHz 下干净。属器件采样路径行为而非 atk-cli 数据通路缺陷（Buffer/Stream 同现）。夹具因此改用 500 kHz/30%。

**atk-cli 实现修订（本轮）**：
- Stream 模式异步传输池按 REQ-HAL-03 落地为 32 × 16 KiB（此前恒为 16）；`begin_acquisition(transfer_count)` 由调用方按模式传入。
- ASan 构建热路径修复：`convert_to_pc/device` 的逐字节 `subspan` 交织循环仅约 7.3 MB/s，16 ch @ 20 MHz 会超过 Stream 总超时（误报 `USB_IO` 超时）；改为 u16 直接索引后约 29 MB/s，与 release 构建一致，采集不再受主机处理速度限制。

### 12.4 Gate 3 第二轮：C2 硬件溢出判定（2026-12-03，同一设备 MCU 1.9 / FPGA 2.22，端口 `1-2`）

**工具**：新增独立探针 `tests/hil/hil_stream_overflow_probe`（不进 ctest；源码 `tests/hil/stream_overflow_probe.cpp`）——绕开 atk-cli 全部主机侧守卫（2 s 空窗守卫、Stream 总时长守卫），直接下发 `0x11`（byte0=0x00）→ 30 ms → `0x12`（立即采集），持续读 order=1 并按通道计数，可在收到首批数据后停读 IN 端点一段可配置时长（期间不调用 read()，传输池 32 × 16 KiB URB 用尽后设备被 NAK 完全反压），逐帧记录 order=4/5/6（前 128 帧含载荷字节，其余计数并报末帧载荷）。始终以 0x15 + 等应答 + cancel_all + 有界排束 + close 收尾（REQ-PROTO-07 白名单，无禁用码字面量）。

**实验矩阵与结果**（每配置 ≥2 次；探针报文中 `0x11`/`0x12` 下行 wire 字节恒为 2048/2048，即整块补零的 FPGA 外帧；`0x11` 载荷 `00 10 0a 00 65 cd 1d 00 00 00 00 00 00`（depth=500M）、`0x12` 载荷 `ff ff ff ff ff ff ff ff 01 00`；debug/ASan 构建）：

| 配置（100 MHz，depth 500M 点/通道） | 完全停读 | 轮次 | 设备行为（逐字节可复现） |
| :--- | :--: | :--: | :--- |
| 16 ch（mask 0xFFFF），无停读 | — | ×2 | 交付 123,895,808 B（IN 端点总量，约 3.28 s ≈ 37.8 MB/s）；每通道 7,682,992 B（CH0–11）/ 7,680,960 B（CH12–15）≈ 61.5M 采样（请求 500M 的 12.3%），随后 `order=6 ff 00 01`（payload[2]==1，**超容上报**）。123.9 MB ≈ 板上 128 MiB 缓存减去已并发排空量 |
| 16 ch，停读 5 s | 数据始发即停 | ×2 | 仅交付 622,592 B（1 个 order=4 应答 `ff 00 12 03`、无 order=5），恢复后立即 `order=6 ff 00 01`（t≈+5018 ms）——缓冲数据被丢弃 |
| 16 ch，停读 15 s | 同上 | ×2 | 同上（622,592 B，t≈+15034 ms 报超容） |
| 16 ch，停读 60 s | 同上 | ×2 | 同上（622,592 B，t≈+60109 ms 报超容） |
| 3 ch（mask 0x7），停读 60 s | 同上 | ×2 | **无损完成**：每通道交付足额 62,500,016 B = 500M 采样 + 16 B 块尾（总量 188,989,440 B > 128 MiB 缓存），恢复后 4.5 s 排空，随后 `order=6 ff 00 00`（正常完成，非超容） |

**可复现边界**：完全停读 3 s → 无损（第一轮 SIGSTOP 3 s，§12.3）；完全停读 ≥5 s → 恢复后立即 `order=6 payload[2]==1` 且缓冲数据不交付。产率本身（16 ch @ 100/250 MHz 超订阅、主机慢速节拍读取）从未触发超容上报——超容只在“IN 端点被完全停止 ≥5 s”或“产率超线速且主机全速读取导致累计产入 ≈ 128 MiB 上限”时出现（16 ch 无停读轮次）。3 ch @ 100 MHz 产率 ≈ 线速，任何停读均无损。机制解释（两级队列 + 采样冻结 vs 容量计数器）属**假设**，仅上述触发条件为实测事实。

**atk-cli 复现（隐藏入口 `--stream-host-stall-ms <ms>`，默认 0 = 关闭、不出现在任何 --help）**：Stream 模式下收到首批 order=1 数据后停读 IN 端点指定毫秒并重置 2 s 空窗计时（该守卫无法区分注入与设备停发；其余全部守卫/校验不变；Buffer 模式传入退出 2）。复现命令（G3-4）：

```bash
atk-cli capture --out /tmp/x.bin --mode stream --rate 100M --samples 500M \
  --channels 0-15 --timeout-ms 60000 --max-bytes 2GiB --device 1-2 \
  --allow-stream-bandwidth-oversubscribe --stream-host-stall-ms 10000 --json
```

3 次运行全部退出 5 `STREAM_OVERFLOW`（`"error":{"code":"STREAM_OVERFLOW","message":"device reported stream overflow"}`），无 `.bin`/`.meta.json`/`.tmp` 残留，墙钟约 10.9 s；每次紧接的正常 Stream 采集（20 MHz × 16 ch × 2M 点，无插拔、无 reset）退出 0、`captured_samples=2000000`、无损。已固化到 `tests/hil/run_gate3.sh` G3-4。

**Gate 3 §8 第 2 项（人为制造超带宽或超容 → 退出 5 STREAM_OVERFLOW）的真机判据已满足**：exit 5 由设备侧 order=6 payload[2]==1 驱动（非主机侧守卫），且设备在每次溢出后完全恢复。

### 12.5 Gate 3 第三轮：导出链真机逐边沿比对、默认阈值与暂定常量冻结（2026-12-03，MCU 1.9 / FPGA 2.22，端口 `1-2`）

**工具**：atk-cli debug 构建（ASan/UBSan）；脚本 `tests/hil/run_gate3.sh`（新增 G3-5/G3-6）；逐边沿比对工具 `tests/hil/hil_export_edge_compare`（不进 ctest）——读 `atk-cli inspect --json`（`--limit 10000`）并断言 `truncated == false` 且 edges 数 == `total_edges_in_window`；读 `sigrok-cli --show` 采样率与 `-O csv:header=false` 的逐采样电平；把 sigrok 采样序号按“窗口起点采样 + 采样周期”换算为相对触发的 t_ns（窗口首样本的前沿检测电平取自 inspect 对单样本探针窗口的 `levels_at_from`，与 `analyze` 的前沿检测语义一致），与 inspect edges 逐条 1:1 比对（数量、t_ns、通道、方向全等）。夹具 `PWM0→CH0` 1 MHz/50%、`PWM1→CH1` 500 kHz/30%。

**G3-5：真实 Buffer（硬件触发）+ Stream 采集 × vcd/sr 导出链（C5）**（完整运行 `run_gate3.sh` 6/6 通过）:

| 采集（退出 0） | 导出（同窗口、同通道子集） | 比对结果 |
| :--- | :--- | :--- |
| Buffer：`--rate 20M --samples 2M --channels 0,1,3 --trigger 0:rising --pre-trigger 10`；`triggered=true`、`trigger_sample_index=200000`、`trigger_source="hardware"` | vcd 与 sr，`--channels 0,1 --from -25us --to 25us`（**含负时间与 t=0**） | 各 1001 窗口采样；**151 条边沿 1:1 全等**；sigrok `--show` 采样率 == 20 MHz（比对 423 / 428 ms） |
| Stream：`--mode stream --rate 20M --samples 2M --channels 0,1,3`；`trigger_sample_index=0` | vcd 与 sr，`--channels 0,3`（**非连续子集**）`--from 8us --to 108us` | 各 2001 窗口采样；**200 条边沿 1:1 全等**；采样率 == 20 MHz（416 / 410 ms） |

判定还覆盖：csv 首行电平 == inspect `levels_at_from`；窗口边沿数（151 / 200）远小于 `--limit 10000`，`truncated == false`。**结论（C5）**：真实采集数据的 vcd/sr 导出经 sigrok-cli 读回后，同一窗口内每一条边沿（t_ns、通道、方向、总数）与 `atk-cli inspect` 完全一致。SPEC §8 Gate 3 第 3 项中“vcd/sr 导出链”的真机部分已满足；UART/I2C/SPI 协议解码仍待外部激励源。

**G3-6：默认阈值冻结证据（SPEC §5.2 capture `--threshold` 默认 1.6 V）**：PWM0 1 MHz/50%、PWM1 500 kHz/30% 开启后，**不带 `--threshold`** 执行 `capture --rate 20M --samples 2M --channels 0,1 --trigger none --summary --json`：退出 0；`config.threshold_v=1.6`、`config.actual_threshold_v=1.6`；debug 回显待下发 `0x11` 载荷 `80 10 06 80 84 1e 00 00 40 0d 03 00 00`（字节 1=`10` 即 +1.6 V；Buffer、20 MHz、depth=2M、pre=200000）；summary：CH0 1000000 Hz / 50%、CH1 500000 Hz / 30%（高/低游程 min==max，对 PWM 设定值频率/占空比误差全 0）。3.3 V CMOS PWM 信号在默认 1.6 V 阈值下零误差 → **默认阈值冻结**（V9 同轮复核：1 MHz=200、500 kHz=400 counts 整分频吻合 200 MHz 时钟）。

**暂定常量冻结汇总**（原 `src/proto/provisional.hpp` 四项全部移入 `src/proto/constants.hpp`，`provisional.hpp` 自此为空，行为不变）：

| 常量 | 值 | 证据 |
| :--- | :--- | :--- |
| `k_expected_model_substring` | `"DL16"` | V11（§12 Gate 2 实测：order=2 型号字段恰 4 字节 `DL16`） |
| `k_stream_pre_trigger_depth` | `0` | V12（§12.3：Stream `0x11` 字节 8–12 恒 `00×5`，流采集完整无损） |
| `k_pwm_clock_hz` | `200 MHz` | V9（§12：100 kHz/30% 误差 0；§12.3 整分频复核；§12.5 默认阈值采集误差 0） |
| `k_default_threshold_uv` | `1600000` | 本节 G3-6（默认阈值下 PWM0/PWM1 频率/占空比误差 0；§12.1 变体记录字节 1=`10`） |

**PWM 异常第二次复发（器件行为，§12「PWM 一次性异常」补充）**：本轮连续两次完整脚本运行中，PWM0 在首轮 enable 后进入异常态：period 寄存器 200→192 counts（输出 ≈1.0417 MHz），**high 恰为设定值 100 counts**（占空比 52.08%）；异常贯穿 G3-1..G3-3 的 10 次采集与多次休眠/唤醒（100 MHz 采样下周期恒 96 采样 min==max、20 MHz 下均值恰 19.2 采样），采集数据本身无损（CH1 恒精确 200/40 采样）。随后的 PWM 重写（后续用例的 enable）恢复正常。同轮探针中 PWM1 曾一次完全无输出（CH1 恒 0），重新 enable 即恢复。与 §12 首次异常（100 kHz→114.9 kHz，high 精确、period 变短）同签名：**high 寄存器精确、period 寄存器变短**；触发条件未定位（直接重复 enable 与 disable→enable 均出现过，多次手工序列亦未复现），属器件/固件行为而非 atk-cli 数据通路缺陷。`run_gate3.sh` 因此新增 `pwm_ensure` 夹具自检：enable 后用 2M 采样 Stream 采集核对频率，不吻合则重写 PWM（最多 3 次）；加入后完整运行 6/6 通过。

### 12.6 Gate 3 第四轮：V10 冻结——0.1 V 阈值步进与 ±5 V 边界（2026-12-03，MCU 1.9 / FPGA 2.22，端口 `1-2`）

**判据**：第 11 节 V10——"0.1 V 阈值步进与 ±5 V 的边界是否被固件接受"。方法：夹具 PWM0→CH0（1 MHz/50%，3.3 V CMOS，低电平 ≈0 V / 高电平 ≈3.3 V），以 `capture --log-level debug` 回显待下发 `0x11` 载荷核对字节 1，检查退出码（order=4 隐式接受）与捕获数据电平行为。先手工探针定界（正阈值 1.1/2.0/2.5/3.0/3.3/3.6/4.0/4.5/5.0、负阈值 −0.3/−1.0/−5.0，均 20 MHz×2M 采样 Stream 采集），再固化到 `tests/hil/run_gate3.sh` G3-7（Stream +5.0/−5.0/+1.1 三组 + Buffer ±5.0 边界复核，debug/ASan 构建）。

**接受性（冻结判据，全部满足）**：所有轮次退出 0、数据完整交付（`captured_samples=2000000`、`overflow=false`），`0x11` 字节 1 按编码生效：

| 模式 | `--threshold` | `0x11` 字节 1 | 结果 |
| :--- | :--- | :--: | :--- |
| Stream | `5.0` | `32` | 接受（2 次复现一致） |
| Stream | `-5.0` | `b2` | 接受 |
| Stream | `1.1` | `0b` | 接受 |
| Stream | `-0.3` | `83` | 接受 |
| Buffer | `±5.0` | `32` / `b2` | 接受（byte0=0x80，其余同 Stream） |

探针额外覆盖 +2.0（`14`）/+2.5（`19`）/+3.0（`1e`）/+3.3（`21`）/+3.6（`24`）/+4.0（`28`）/+4.5（`2d`）/−1.0（`8a`），全部接受。→ **V10 冻结**：固件接受 0.1 V 步进与 ±5.0 V 边界。

**数据行为（器件比较器实测；判定以捕获电平为准）**：

- **负阈值按编码基准工作**：−1.0/−5.0 → 恒高（`edges=0`、`idle_level=1`，两电平均高于负基准）；−0.3 → 边际翻转（duty 60%、边沿 +650，基准贴近本夹具信号低电平 ≈0 V）。
- **正阈值 1.1..5.0 V 行为完全相同**：对 3.3 V PWM 全部翻转 1 MHz/50%（2M 采样窗口内 edges 199999..200001——窗口与 PWM 相位决定端部半周期计入与否，游程 min==max），与 +1.1 V 无差别——**"信号低于正基准 → 恒低"的朴素比较器模型被证伪**：正侧数字基准不随码值跟踪（+2.0..+5.0 占空比均恰 50%、无渐进偏移）。机制未定（前端钳位/偏置等），黑盒无法进一步区分，需官方上位机或原理图；仅在 100 MHz Stream/Buffer 单设备、3.3 V CMOS 夹具下实测。
- **对 atk-cli 契约无影响**：CLI 按 REQ-PROTO-03 编码下发并回显 `actual_threshold_v`；本节仅记录器件行为边界。使用建议：阈值应设在被测信号高/低电平之间（对 3.3 V 目标 ≤3.3 V；负阈值亦有效）。

**器件 PWM 异常第三次复发（同 §12/§12.5 签名：high 精确、period 变短）**：G3-7 一次中间运行中 PWM0 enable 后实测 1.0526 MHz（period 200→190 counts），disable→enable 重写后即恢复；同日 `run_gate2.sh`（release 构建）HIL-03 的 PWM1 同签名复发（1 kHz→1015.6 Hz、duty 50.78%，period 200→197 counts），重写后恢复。为此 `run_gate2.sh` 的 `pwm_set` 升级为与 `run_gate3.sh` 相同的夹具自检语义（enable 后 2M 采样 Stream 探针核对频率，不吻合则重写，最多 3 次；中间轮次记 WARN、3 次仍不吻合才 FAIL）。最终完整运行：`run_gate3.sh` 7/7、`run_gate2.sh` 9/9 通过（输出目录 `/var/tmp/atk-gate3-final`、`/var/tmp/atk-gate2-final`）。
