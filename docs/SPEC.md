# ATK-Logic DL16 无头 C++ CLI 工程规格与审计手册（SPEC）

| 元数据项 | 内容 |
| :--- | :--- |
| **文档编号** | `SPEC-ATK-DL16-CLI-001` |
| **版本** | `v1.3.0-draft`（Gate 0 完成后同步） |
| **目标产物** | `atk-cli`（独立无头 C++23 命令行工具） |
| **目标硬件** | 正点原子 ATK-DL16（普通版，16 通道，USB 2.0，约 1 Gbit 采样缓存，2 路 PWM 输出）；DL16 Plus 仅预留 `device_profile`，v1 不验收 |
| **上游参考源** | `reference/atk-logic`（`alientek-openedv/atk-logic`，commit `0dff562` "update 2024.5.13"，GPL-3.0） |
| **目标平台** | v1：Linux x86_64 / arm64。Windows 推迟到 v2（HAL 层不得写入平台专有代码，为其预留） |
| **工程规则基线** | 仓库根目录 `AGENTS.md` 及其链接的 `docs/agent-guidance/` 指引、`CMakeLists.txt`、`CMakePresets.json`、`.clang-tidy`（工程规则冲突时以它们为准；行为和协议契约优先于现有实现） |
| **主要调用方** | AI Coding Agent（Codex / Claude Code）及嵌入式开发人员 |
| **规范用语** | RFC 2119：`MUST` / `MUST NOT` / `SHOULD` / `MAY` |

本文中的源码引用统一写作 `路径:L起-L止`，路径相对于 `reference/atk-logic/`。标记 `[HIL-VERIFY]` 的条目在源码中无法确定，必须在 Gate 2 用真机或 usbmon 抓包确认后，才能从"暂定"转为"冻结"。

### 修订记录

| 版本 | 变更摘要 |
| :--- | :--- |
| v1.0.0 | 初稿 |
| v1.1.0 | 依据仓库工程规则，语言改为 C++23、禁用异常、使用自研参数解析与 JSON 输出；目录改为仓库根目录；依据上游源码修正 VID/PID、阈值编码、采样率档位、触发编码、数据回传格式与 PWM 公式；确认无需加载固件，并禁止实现固件升级；新增退出码 `7 EXIT_INTERRUPTED`；新增离线回放 HAL；`decode` 改为 `export`，解码交给 sigrok-cli；Windows 推迟到 v2；v1 只验收 DL16 普通版 |
| v1.2.0 | `capture` 默认不输出 summary，需要时加 `--summary`；设备选择改用 USB 端口路径（`--device <path>`）；Stream 模式必须设定采集上限，超过 `--max-bytes` 时报错退出，不做滚动截断 |
| v1.3.0 | Gate 0 完成：第 4 节降为摘要，行号与字节级细节以 `docs/DL16_PROTOCOL.md` 为准。CRC 码表和 1-bit 位序已由源码确定（LSB 在先）。`REQ-HAL-01` 的清理流程去掉 `0x87 0`，避免关掉 PWM。新增 MCU Bootloader 态（`0x62`）的识别与 FPGA 版本门限（≥ 115） |

---

## 1. 背景、目标与非目标

### 1.1 核心目标
从 Qt 上位机 `atk-logic` 中剥离 DL16 的 USB 协议与采集逻辑，构建一个**零 GUI、零 Qt、契约确定、异常可自愈**的 C++23 CLI `atk-cli`，让 AI Agent 无需人工干预即可完成"配置触发 → 捕获 → 统计/钻取 → 定位故障"的闭环。

### 1.2 范围（In-Scope）
1. DL16 设备的完整生命周期：枚举、型号与版本识别、唤醒 FPGA、停止、端点排空。
2. 板载 2 路 PWM 控制（自检与 HIL 环回）。
3. **Buffer 模式硬件触发采集（Gate 2 必达）**：离散采样率档位、阈值、边沿/电平组合触发、预触发比例、RLE、硬超时。
4. **Stream 模式（Gate 3）**：异步传输池连续采集与溢出检测。
5. 面向 Agent 的轻量分析：`stats`（统计）、`inspect`（时间窗钻取）、`export`（VCD / sigrok `.sr`，交给 `sigrok-cli` 做协议解码）。

### 1.3 非目标（Out-of-Scope）
- GUI、波形渲染。
- **固件或 FPGA 升级**，以及任何进入 Bootloader 的操作（见 `REQ-PROTO-07`）。
- 内置 `libsigrokdecode`。
- 多级触发（上游 `type==1` 分支本身就是空实现：`pv/controller/session_controller.cpp:L321-L324`）。
- 在 `stdout` 输出原始采样流。
- 内置 MCP Server。
- v1 不做 Windows，也不验收 DL16 Plus。

---

## 2. 许可证约束

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-LIC-01` | `MUST` | 本仓库翻译并复用了上游 GPL-3.0 代码的协议逻辑，**整个仓库**按 GPL-3.0 发布：根目录放 `LICENSE`（GPL-3.0 全文），`NOTICE` 保留上游版权声明与 commit 号。 |
| `REQ-LIC-02` | `MUST` | 每个第三方依赖（libusb-1.0 LGPL-2.1，以及后续可能引入的库）都在 `THIRD_PARTY_NOTICES.md` 中列明版本与许可证。 |
| `REQ-LIC-03` | `MUST NOT` | 仓库中不得包含任何正点原子固件或 bitstream 二进制。DL16 正常采集不需要主机下发固件（上游只在升级流程中使用 `0x82`–`0x86`，见 `pv/usb/usb_control.cpp:L639-L670`）。 |

---

## 3. 架构与工程约束

### 3.1 目录结构
```text
atk-cli/                          # 仓库根（独立 CMake 工程）
├── AGENTS.md  README.md  CMakeLists.txt  CMakePresets.json  .clang-tidy  .clang-format
├── LICENSE  NOTICE  THIRD_PARTY_NOTICES.md
├── docs/
│   ├── SPEC.md                   # 本文件
│   └── DL16_PROTOCOL.md          # Gate 0 产物：协议真值表（逐条带源码行号）
├── packaging/99-atk-dl16.rules
├── reference/atk-logic/          # 上游只读参考，不参与构建，不纳入 git（按 README 克隆）
├── src/
│   ├── core/      # 跨层基础设施：alloc_guard（seal_allocator，REQ-ARCH-06）
│   ├── proto/     # [L1] 帧编解码、CRC、2048 字节交织、RLE、触发/阈值/采样率编码、转置（纯内存）
│   ├── hal/       # [L2] Transport 接口：usb/（libusb-1.0）与 replay/（离线回放）两种实现；signal_guard
│   ├── capture/   # [L3] Buffer/Stream 状态机、超时、通道裁剪
│   ├── storage/   # [L4] .bin + .meta.json 原子落盘；VCD / .sr 导出
│   ├── analyze/   # [L5] stats / inspect
│   ├── cli/       # [L6] 参数解析、JSON 输出、退出码映射
│   └── main.cpp
└── tests/
    ├── CMakeLists.txt  expect_result.cmake   # CTest 注册；退出码 / abort 断言脚本
    ├── unit/      # 纯离线（每个测试一个可执行文件，check.hpp 断言）
    ├── replay/    # 用录制帧 fixture 驱动完整 capture 状态机
    └── hil/       # 真机脚本（PWM 环回）
```

### 3.2 依赖与可移植性

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-ARCH-01` | `MUST NOT` | 不得包含或链接任何 Qt 头文件与模块。 |
| `REQ-ARCH-02` | `MUST` | C++23，编译选项沿用仓库的 `vulcan_strict_options`（`-Werror -Wconversion -Wsign-conversion -Wshadow -Wold-style-cast -fno-exceptions -fno-rtti`）与 `.clang-tidy`。可失败的操作一律返回 `std::expected<T, Error>`。 |
| `REQ-ARCH-03` | `MUST` | 外部依赖只允许 libusb-1.0。参数解析与 JSON **输出**自行实现（不需要 JSON 解析器）；`.meta.json` 的**读取**只需一个受限格式的手写解析器，或者在 `stats` / `inspect` / `export` 中只从固定字段读取。若要引入第三方库，必须能在 `-fno-exceptions` 下编译，并先在本 spec 中登记。 |
| `REQ-ARCH-04` | `MUST` | 平台差异（SIGINT 处理）只能出现在 `src/hal/signal_guard.*` 一个文件中。 |
| `REQ-ARCH-05` | `MUST` | `src/proto/` 不依赖 libusb、文件系统或时钟，可以 100% 离线单测。 |
| `REQ-ARCH-06` | `MUST` | **内存模型**：完成参数校验后，按 `--samples`、通道数与 `--max-bytes` 一次性计算并分配全部缓冲区（USB 传输池、每通道位缓冲、u16 输出缓冲），随后调用 `seal_allocator()`；之后的采集热路径不得再分配堆内存。所需内存超过 `--max-bytes` 时，在打开 USB 之前返回退出码 `2`。 |
| `REQ-ARCH-07` | `MUST` | `hal::Transport` 是抽象接口，提供 `write`、`read(timeout)`、`cancel_all`、`drain` 等操作。`usb` 实现基于 libusb，`replay` 实现回放 `tests/replay/fixtures/*.frames`。`capture/` 只依赖这个接口。 |
| `REQ-ARCH-08` | `MUST` | 验收以 `cmake --workflow --preset debug`（ASan / UBSan + clang-tidy）零告警为准，`release` preset 也必须通过。 |

---

## 4. 协议真值（Gate 0 冻结对象）

> **本节只是摘要。** Gate 0 已经产出 `docs/DL16_PROTOCOL.md`，行号、字节布局、测试向量都以那份文档为准，两者冲突时也以它为准。`[HIL-VERIFY]` 的完整清单见该文档第 11 节（V1–V10）。

### 4.1 设备与端点
| 项 | 值 | 来源 |
| :--- | :--- | :--- |
| VID / PID | `0x1A86` / `0xFFCC` | `pv/static/util.h:L25-L26` |
| Interface | `0`，开启 auto-detach | `pv/usb/usb_base.cpp:L66-L67` |
| OUT / IN 端点 | `0x02` / `0x81`（Bulk） | `pv/usb/usb_control.cpp:L4-L5` |
| 型号识别 | `0x1A86` 是沁恒（WCH）的通用厂商号，**MUST** 用 FPGA 信息应答（`order=2`）里的名称字段确认型号，不能只靠 VID/PID 判定 | `pv/thread/connect.cpp:L117-L137` |
| 普通版 / Plus | MCU 版本应答 `buf[8]` 即 `level`，`1` 表示 Plus | `pv/thread/connect.cpp:L69-L73,L184` |

### 4.2 帧格式
- **主机 → FPGA 指令帧**（`Write(code, data)`）：
  `00×8 | 0x0A | code | len-1 | payload… | 0x0B | CRC32(4B, LE)`。CRC 覆盖 `code | len-1 | payload`，算法是查表法、初值 0、结果再异或 `0xFFFFFFFF`（`pv/usb/usb_control.cpp:L121-L137,L451-L474`；`pv/static/util.cpp:L170-L181`）。码表已核对，与标准反射多项式 `0xEDB88320` 一致。初值是 0，与 zlib 不同，测试向量见 `DL16_PROTOCOL.md` 2.3 节。
  整帧补零到 2048 的整数倍，再经 `convert_to_device` 做 4×512 字节的 u16 交织（`pv/usb/usb_control.cpp:L506-L551`；`pv/usb/usb_base.cpp:L119-L140`）。
- **主机 → MCU 原始帧**（`SendToMCU`）：512 字节，**不交织、不加 CRC**，格式为 `0x0A | op | …`（`pv/usb/usb_control.cpp:L476-L498`）。
- **设备 → 主机**：每 2048 字节块先做 `convert_to_pc` 反交织；块内帧格式为 `0x0A | order(1..6) | len16(LE) | payload[len] | 0x00 | 0x0B`。帧可以跨 USB 传输边界，解析器 **MUST** 保留尾部残片，和下一块拼接后再解析（`pv/data/analysis.cpp:L3-L94`；`pv/thread/thread_work.cpp:L135-L154,L384`）。

### 4.3 指令表
| 方向 | 码 | 含义 | 来源 |
| :--- | :--- | :--- | :--- |
| MCU | `0x81` | 读 MCU 版本；应答 `0A 81 01 61 ver_hi ver_lo dev_ver ? level` | `usb_control.cpp:L622-L628`；`connect.cpp:L67-L73` |
| MCU | `0x87 state` | 置复位态：`1` 唤醒 FPGA，`0` 休眠（很可能会停掉 PWM，见 `DL16_PROTOCOL.md` 第 8 节） | `usb_control.cpp:L434-L441`；`session.cpp:L411-L415` |
| FPGA | `0x10` | 读设备信息 → `order=2` | `usb_control.cpp:L618-L620` |
| FPGA | `0x11` | 采集参数（见 4.4） | `usb_control.cpp:L680-L682` |
| FPGA | `0x12` | 简单触发 / 启动采集（见 4.5）；应答 `order=4`，`[0x12, 3]` 表示参数合法 | `thread_work.cpp:L324-L327` |
| FPGA | `0x15` | 停止；应答 `order=4 [0x15]` | `usb_control.cpp:L706-L708`；`thread_work.cpp:L322-L323` |
| FPGA | `0x17` | PWM（见 4.7） | `usb_control.cpp:L688-L704` |
| FPGA | `0x18` | 退出 | `usb_control.cpp:L710-L713` |

上行 `order`：`1` 通道数据、`2` 设备信息、`3` 触发偏移 / 每通道字节数 / 溢出标志、`4` 应答、`5` 进度、`6` 传输完成（`pv/thread/thread_work.cpp:L161-L381`）。

### 4.4 采集参数帧 `0x11`（13 字节）
| 字节 | 含义 | 来源 |
| :--- | :--- | :--- |
| 0 | `bit7` 表示 Buffer 模式，`bit6` 表示 RLE | `session_controller.cpp:L224-L238` |
| 1 | 阈值：`bit7` 符号位，`bit6..0 = round(|V|×10)` | `session_controller.cpp:L240-L248` |
| 2 | 采样率档位码 = 表 4.6 中的序号 + 1 | `session_controller.cpp:L249-L250` |
| 3–7 | 每通道采样深度，40 位小端 | `session_controller.cpp:L251-L257`；`util.cpp:L183-L190` |
| 8–12 | 触发前深度 = `floor(depth / 100) × pct`，40 位小端 | `session_controller.cpp:L258-L261` |

时序：`0x87 1`（唤醒）→ 排空 IN 端点 → `0x11` → **等待 30 ms**（等 FPGA 电压稳定）→ `0x12`（`pv/data/session.cpp:L116-L128`）。

### 4.5 触发帧 `0x12`（9 字节）
- 字节 0–7：每字节编码两个通道（偶数通道占高半字节，奇数通道占低半字节）。半字节 4 位依次为 `[使能, 高电平, 下降沿, 上升沿]`。
- 条件编码（以使能位置 1 为前提）：`low=000`、`rising=001`、`falling=010`、`either=011`、`high=100`、`don't care=111`。未启用的通道整个半字节为 `0000`（`session_controller.cpp:L268-L311`）。
- 字节 8：`1` 表示立即采集（即 `--trigger none`），`0` 表示等待触发（`session_controller.cpp:L316-L318`）。
- `[HIL-VERIFY]` 多通道条件之间是 AND 还是 OR、能否同时设置多个边沿条件，源码里看不出来。在冻结之前，`atk-cli` 只放行**最多 1 个边沿条件 + 任意个电平条件**的组合；其他组合在下发前拦截，返回退出码 `2`。

### 4.6 采样率档位（离散，不支持任意 Hz）
| 序号 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 |
| :--- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Hz | 1M | 2M | 4M | 5M | 10M | 20M | 25M | 40M | 50M | 100M | 200M | 250M | 500M | 1G |

来源：`qml/session/content/SetContent.qml:L1226-L1260`。约束如下：
- DL16 普通版 Buffer 模式最高到序号 11（250 MHz）；序号 12、13 只有 Plus 可用。
- Stream 模式最高到序号 9，并且要求 `rate × 启用通道数 ≤ 320 000 000`。
- 1 MHz 以下没有档位。`--rate` 不在表中时返回退出码 `2`，并在 `hint` 中列出可用档位。

### 4.7 PWM `0x17`
- 开启：`[0x11 | 0x21, period_u32_le, high_u32_le]`，其中 `0x11` 对应 PWM0、`0x21` 对应 PWM1；`period = round(200e6 / f)`，`high = round(period × duty / 100)`（`session_controller.cpp:L351-L363`）。
- 关闭：`[0x10 | 0x20]`（`session_controller.cpp:L366-L374`）。
- GUI 的取值范围：频率 1 Hz–20 MHz，占空比整数 1–99%（`SetContent.qml:L1075,L1092-L1093`）。CLI 接受浮点占空比，按计数量化后在 JSON 中回显 `actual_freq_hz` 和 `actual_duty_pct`。例如 20 MHz 时 `period=10`，占空比只能按 10% 一档调。

### 4.8 上行数据与触发定位
- `order=1` 帧的 payload：`channel_id(2B) | data`。`data` 是该通道的 1-bit 打包数据，每字节 8 个采样，**LSB 在先**（`pv/data/segment.cpp:L214-L231`）。开启 RLE 时，`data` 由 `(count_u8, value_u8)` 字节对组成，按字节展开（`thread_work.cpp:L168-L182`）。
- `order=3` 帧的 payload：`trigger_offset(5B LE) | 每通道已写字节数(5B LE) × 16 | flags(1B，仅 RLE 模式有)`，其中 `flags.bit0` 表示超容量、`bit1` 表示超带宽。每个通道的前部裁剪量 `skip_bits = bytes×8 − pre_trigger_depth − trigger_offset`（仅当 `bytes×8 > depth` 时）（`thread_work.cpp:L230-L312`）。
- 由此得到：落盘后 `trigger_sample_index == pre_trigger_depth`（`thread_work.cpp:L544-L545`）。超容量时按各通道最短的数据对齐截断，并在结果中置 `overflow=true`。

### 4.9 协议审计红线

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-PROTO-01` | `MUST` | `DL16_PROTOCOL.md` 中每个常量都附源码行号或 usbmon 帧号。 |
| `REQ-PROTO-02` | `MUST NOT` | `src/proto/` 中不得出现没有溯源的魔数。`[HIL-VERIFY]` 项冻结前必须用 `constexpr` 集中放在 `src/proto/provisional.hpp`，并在注释中引用本 spec 的条款编号。 |
| `REQ-PROTO-03` | `MUST` | 阈值编码单测覆盖 −5.0、−0.1、0、1.65（编码为 17，即 1.7 V）、1.8、3.3、5.0，以及越界值 ±5.1（拒绝）。JSON 回显 `actual_threshold_v`。 |
| `REQ-PROTO-04` | `MUST` | RLE 展开 **MUST** 做边界校验：单通道的输出不得超过预分配的容量（深度 / 8 字节）；遇到奇数长度 payload、`count==0` 或总量超出容量时，返回 `ProtoError::MalformedRle`，不得越界写，也不得因此动态扩容。 |
| `REQ-PROTO-05` | `MUST` | 帧解析器能正确处理：残片跨块、空块、伪帧头（payload 里出现 `0x0A`）、`len` 超出剩余数据长度。单测逐一覆盖。 |
| `REQ-PROTO-06` | `MUST` | 2048 字节交织和反交织必须互为逆运算，用属性测试验证（随机数据往返一致）。 |
| `REQ-PROTO-07` | `MUST NOT` | 不得发送 `0x80`（进入 Bootloader）、`0x82`–`0x86`（固件升级）、`0x84`（重启 MCU）。上游连接流程会根据缓冲区内容的启发式判断**自动进入 Bootloader**（`pv/thread/connect.cpp:L44-L55`），`atk-cli` 不得复刻这段逻辑。遇到这种情况，或者 MCU 应答 `buf[3]==0x62`（升级态），都返回 `NO_DEVICE`，并提示用户使用官方上位机恢复。FPGA 版本低于 115 时同样返回 `NO_DEVICE`（`DL16_PROTOCOL.md` 5.1、5.2 节）。 |

---

## 5. CLI 契约

### 5.1 全局 I/O 与退出码

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-CLI-01` | `MUST` | 传 `--json` 时，`stdout` 只输出一个 UTF-8 JSON 对象，末尾带换行；日志写到 `stderr`，级别由 `--log-level` 控制。 |
| `REQ-CLI-02` | `MUST` | JSON 顶层必须有 `schema_version`（`"1.0"`）、`ok`、`command`；失败时必须有 `error: {code, message, retryable, hint}`。 |
| `REQ-CLI-03` | `MUST` | 严格按下表返回退出码。 |
| `REQ-CLI-04` | `MUST` | 所有数值参数都接受 `k` / `M` / `G` 后缀；时间参数接受带单位的整数（`ns` / `us` / `ms` / `s`，允许负号），内部换算成**整数采样序号**，不走浮点。 |

| 退出码 | 常量 | `error.code` | 语义 | Agent 恢复动作 |
| :---: | :--- | :--- | :--- | :--- |
| 0 | `EXIT_OK` | — | 成功 | 继续 |
| 2 | `EXIT_INVALID_ARGS` | `INVALID_ARGS` / `UNSUPPORTED_RATE` / `UNSUPPORTED_TRIGGER` / `EXCEEDS_MAX_BYTES` / `AMBIGUOUS_DEVICE` | 参数非法；没有发出任何 USB 帧 | 修正参数后重试 |
| 3 | `EXIT_NO_DEVICE` | `NO_DEVICE` / `DEVICE_BUSY` / `ACCESS_DENIED` / `UNKNOWN_MODEL` | 设备不存在、被占用、没有权限或型号不符 | 检查连线、udev 规则，关闭 GUI |
| 4 | `EXIT_TRIGGER_TIMEOUT` | `TRIGGER_TIMEOUT` | 超时，已安全中止并清理 | 检查激励信号，或改用 `--trigger none` |
| 5 | `EXIT_USB_IO_ERROR` | `USB_IO` / `STREAM_OVERFLOW` / `DEVICE_NACK` | 传输错误、设备拒绝参数（`0x12` 应答 ≠ 3）、流溢出 | `reset` 后最多重试 1 次 |
| 6 | `EXIT_INTERNAL_ERROR` | `IO_WRITE` / `CORRUPT_INPUT` / `INTERNAL` | 落盘失败、输入文件损坏、内部错误 | 停止自动重试 |
| 7 | `EXIT_INTERRUPTED` | `INTERRUPTED` | 收到 SIGINT 或 SIGTERM，已安全中止 | 不自动重试 |

### 5.2 子命令

0. **设备选择（所有访问硬件的子命令通用）**：`--device <usb-path>`，`usb-path` 是 USB 端口路径，如 `1-2`、`3-1.4`，由 `libusb_get_bus_number` 加 `libusb_get_port_numbers` 生成，和 sysfs 设备名一致。只要设备还插在同一个物理端口，这个路径在重新插拔后保持不变；bus:addr 每次插拔都会变，所以不用。规则如下：
   - 只接了 1 台设备时，可以省略 `--device`。
   - 接了多台设备却没有指定 `--device` 时，返回退出码 `2`，`error.code` 为 `AMBIGUOUS_DEVICE`，`hint` 中列出所有候选路径。
   - 实测 DL16 的 USB 序列号描述符是 `ATK22`（2026-12-02，`lsusb -v`；所在端口路径 `1-2`，速率 480 Mbps）。这个值看起来是固定字符串，不能用来区分设备；`list` 只把它作为 `usb_serial` 字段原样输出，**不得**用它做设备选择。`[HIL-VERIFY]` 如果有第 2 台设备，确认它的序列号是否同样是 `ATK22`。
1. **`list [--json]`**：枚举 `0x1A86:0xFFCC` 设备，返回 `usb_path`、bus/address、`usb_serial`、`model`（如 `ATK-DL16`）、`level`、MCU / FPGA 版本、USB 速率、`accessible`。设备被占用或没有权限时，只返回 `accessible:false` 和原因，`list` 本身依然退出 `0`。
2. **`reset [--device <usb-path>] [--json]`**：依次 `0x15` 停止 → 关闭两路 PWM → `0x87 0` → 排空 IN 端点（每次读 100 ms，最多 1000 次）→ `libusb_clear_halt`。只有加 `--usb-reset` 时才调用 `libusb_reset_device`。
3. **`pwm --ch <0|1> (--freq <f> --duty <pct> --enable | --disable) [--device …] [--json]`**：参数范围见 4.7。`--enable` 前先发 `0x87 1`（与 GUI 一致）；进程退出时不发 `0x87 0`，以保证 PWM 持续输出。如果实测 V7 表明进程退出后 PWM 会停止，就启用备选方案：给 `capture` 增加 `--pwm0` / `--pwm1` 参数，在同一个进程内先开 PWM 再采集。
4. **`capture --out <path> [options] --json`**
   - `--mode buffer|stream`：默认 `buffer`。
   - `--rate <hz>`：必须是表 4.6 中的档位。
   - `--samples <n>`：每通道采样点数，或者用 `--duration <t>` 代替（两者互斥）。**两种模式都必须给出其中之一**，Stream 模式也不允许无限采集。
   - `--summary`：在 JSON 中附带各通道的统计摘要（字段与 `stats` 相同）。**默认不附带**，这样采集命令的耗时与采样量无关。
   - `--channels <list>`：如 `0-3,8`，范围 `0..15`。
   - `--threshold <V>`：范围 −5.0 到 5.0，默认 `1.6` `[HIL-VERIFY 上游默认 3.3 是否针对 5V 逻辑]`。
   - `--trigger none | <ch>:<cond>[,…]`：`cond ∈ {rising, falling, either, high, low}`，组合规则见 4.5。
   - `--pre-trigger <pct>`：1–90，默认 10（`SetContent.qml:L808-L809`）。
   - `--rle auto|on|off`：默认 `auto`，仅当 `samples × 通道数 > 1e9` 时打开（上游行为，见 `SetContent.qml:L1270-L1289`）。
   - `--timeout-ms <ms>`：必须大于 0，默认 5000。
   - `--max-bytes <n>`：默认 256 MiB，同时约束 RAM 与落盘大小。
   - 预校验（任一不满足即返回退出码 `2`，且不打开 USB）：
     - Buffer 模式不开 RLE 时：`samples × 通道数 ≤ 1e9`（`SetContent.qml:L1272`）。
     - `samples × 2 ≤ --max-bytes`。Stream 模式也按这条校验，不做滚动截断：超限时直接返回退出码 `2`（`EXCEEDS_MAX_BYTES`）。如果运行中实际写入的数据超过预分配容量（理论上不应发生），按内部错误处理，返回退出码 `6`，并删除临时文件。
     - 档位与模式、通道数匹配（见 4.6）。
5. **`stats --in <bin> [--channels] [--glitch-max-samples <n>=1] [--json]`**：逐通道输出 `edges`、`idle_level`（首个采样的电平）、`freq_hz_median`、`duty_pct_median`、高/低电平脉宽的 `min_ns`/`max_ns`，以及 `glitches`（脉宽 ≤ n 个采样的脉冲个数）。
6. **`inspect --in <bin> --channels <list> --from <t> --to <t> [--limit 200] [--json]`**：时间以触发点为 0，可以为负。返回 `edges:[{t_ns, ch, dir}]`、`levels_at_t0`、`total_edges_in_window`、`truncated`。`--limit` 上限为 10000。
7. **`export --in <bin> --format vcd|sr --out <path> [--from] [--to] [--json]`**：导出文件供 `sigrok-cli -i <path> -P uart:rx=D0 …` 解码。README 要给出 UART、I2C、SPI 三个示例命令。

### 5.3 JSON 示例
`capture --summary` 成功时返回下面的结构；不加 `--summary` 时没有 `summary` 字段：
```json
{
  "schema_version": "1.0", "ok": true, "command": "capture",
  "device": {"model": "ATK-DL16", "level": 0, "mcu_fw": "x.y", "fpga_fw": "x.y", "usb": "2.0", "usb_path": "1-2"},
  "config": {"mode": "buffer", "sample_rate_hz": 20000000, "requested_samples": 1000000,
             "channels": [0, 1], "threshold_v": 1.65, "actual_threshold_v": 1.7,
             "trigger": "0:rising,1:high", "pre_trigger_pct": 10, "rle_enabled": false},
  "result": {"triggered": true, "trigger_sample_index": 100000, "captured_samples": 1000000,
             "overflow": false, "elapsed_ms": 142,
             "output_bin": "/tmp/cap.bin", "output_meta": "/tmp/cap.bin.meta.json"},
  "summary": {"0": {"edges": 2000, "idle_level": 0, "freq_hz_median": 100000.0, "duty_pct_median": 30.0,
                    "high_ns": {"min": 2950, "max": 3050}, "low_ns": {"min": 6950, "max": 7050}, "glitches": 0}}
}
```
失败示例沿用 v1.0（`TRIGGER_TIMEOUT`，退出码 4）。

---

## 6. 落盘格式

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-STOR-01` | `MUST` | `<out>.bin` 每个采样占 `uint16_t`（小端），`bit n` 对应 `CHn`，未启用的通道位恒为 0。从按通道打包的位流转置成 u16 的过程放在 `proto/transpose`，并做单测（16 通道全开、单通道、非连续通道）。 |
| `REQ-STOR-02` | `MUST` | `<out>.bin.meta.json` 的字段：`format:"u16_le_bitmask"`、`sample_rate_hz`、`captured_samples`、`trigger_sample_index`、`enabled_channels`、`threshold_v`、`actual_threshold_v`、`mode`、`rle_enabled`、`overflow`、`device`、`timestamp_utc`、`bin_sha256`、`atk_cli_version`。 |
| `REQ-STOR-03` | `MUST` | 原子写：先写 `<out>.tmp` → `fflush` 并校验字节数 → `fsync`（放在 signal_guard 同级的平台封装里）→ `rename`。meta 最后写；只有 `.bin` 没有 `.meta.json` 的文件视为不完整，分析命令读到时返回 `CORRUPT_INPUT`。 |
| `REQ-STOR-04` | `MUST` | 分析命令读入时校验：`bin_sha256`（可以用 `--no-verify` 跳过）、文件长度等于 `captured_samples × 2`。 |

---

## 7. 采集状态机与 USB 健壮性

### 7.1 Buffer 模式
```text
[VALIDATE] ──非法──► EXIT 2（不打开 USB）
   │ 预分配全部缓冲 → seal_allocator()
[OPEN] open + claim(0)  ──失败──► EXIT 3
   │ 0x81 / 0x10 识别型号（不是 DL16 → EXIT 3 UNKNOWN_MODEL）
[WAKE] 0x87 1 → drain IN
[CONFIGURE] 0x11 → sleep 30ms → 0x12 ──应答 ≠ 3──► ABORT → EXIT 5
[ARMED]  接收 order 5（进度），直到进度越过 pre_trigger_depth，即视为已触发
   ├─ timeout ────► ABORT → EXIT 4
   ├─ SIGINT ─────► ABORT → EXIT 7
   └─ USB error ──► ABORT → EXIT 5
[READOUT] order 3 → order 1* → order 6；整个过程的超时为 max(2s, 预计传输时间 × 3)
[FINALIZE] 按通道裁剪 → 转置 → 原子写 → summary → STOP_CLEANUP → EXIT 0
```
`[HIL-VERIFY]` 由 `order=5` 的进度值判定是否已触发，依据是 `thread_work.cpp:L361-L372`。冻结前必须用抓包确认，触发前设备是否确实会周期性发送 `order=5`。

### 7.2 条款

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-HAL-01` | `MUST` | 所有退出路径都通过 RAII 执行 `ABORT_AND_FLUSH`：`0x15` 停止 → 等 `order=4 [0x15]`（最多 200 ms）→ 取消全部在途传输，并在 1 s 内等它们全部回调完成 → 排空 IN 端点（每次读 50 ms，最多 1000 次，与上游 `thread_work.cpp:L489-L497` 一致）→ release / close。整个流程必须有总时长上限（≤ 3 s）。**清理流程不发 `0x87 0`**：它很可能会停掉 PWM，而 HIL 依赖采集期间 PWM 持续输出。只有 `reset` 子命令才关闭 PWM 并让 FPGA 休眠（`DL16_PROTOCOL.md` 第 8 节）。 |
| `REQ-HAL-02` | `MUST` | 触发超时之后，紧接着的下一次 `capture` **不需要插拔、也不需要执行 `reset`** 就能成功（HIL-05）。 |
| `REQ-HAL-03` | `MUST` | 采集期间使用异步 `libusb_transfer` 传输池（Buffer 模式 ≥ 16 个、Stream 模式 ≥ 32 个，每个 16 KiB；上游为 40 × 16 KiB，见 `usb_base.h:L20-L22`），由独立的事件线程调用 `libusb_handle_events_timeout_completed`。 |
| `REQ-HAL-04` | `MUST` | 任何 USB 操作都要设置显式的非零超时：控制和指令帧 100 ms，批量读 50–500 ms。 |
| `REQ-HAL-05` | `MUST` | 提供 `packaging/99-atk-dl16.rules`，匹配 `ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="ffcc"`，并设置 `TAG+="uaccess"`。 |
| `REQ-HAL-06` | `MUST` | 进程内同一时间只打开一个设备；遇到 `LIBUSB_ERROR_BUSY` 映射为 `DEVICE_BUSY`（退出码 3），`hint` 提示关闭 ATK-Logic GUI。 |

---

## 8. 分阶段交付与验收

一次会话只推进一个 Gate；当前 Gate 没有全部勾选之前，不得进入下一个。

### Gate 0：协议考古（只产出文档，不写 `src/`）
- [x] `docs/DL16_PROTOCOL.md` 逐条复核第 4 节，补全字节级细节：`order=2` 应答的完整字段布局、MCU 应答布局、`order=6` 的 payload、CRC 码表。
- [x] 列出全部 `[HIL-VERIFY]` 项，给每项设计抓包方法（在 GUI 上做对应操作，同时用 `usbmon` / Wireshark 抓包）。
- [x] `packaging/99-atk-dl16.rules`，并用 `lsusb -d 1a86:ffcc` 验证能识别设备（2026-12-02：设备可识别，规则通过 `udevadm verify`；规则装到系统中需要 sudo，由用户执行）。
- [x] 用 GUI 跑一组标准操作并录下 usbmon 帧：list/连接、PWM 开关、Buffer 无触发采集、Buffer 边沿触发采集、触发超时后停止、RLE 采集。这些帧作为 Gate 1 的 replay fixture（只要求 `tests/replay/fixtures/README.md` 写清抓包方法；fixture 文件本身可以在 Gate 1 开始时补交）。

### Gate 1：离线实现与单测（不接硬件）
- [ ] `cmake --workflow --preset debug` 和 `--preset release` 均零错误、零告警。
- [ ] `ctest --preset debug` 全部通过（debug / release workflow 已包含 test 步骤）。
- [ ] 单测覆盖 `REQ-PROTO-03` 到 `REQ-PROTO-06`、4.5 的触发编码与组合拦截、4.6 的档位校验、4.7 的 PWM 量化、转置、`stats` 的精度（用合成方波，误差 ≤ 1 个采样）、`inspect` 的截断。
- [ ] Replay 测试：用 Gate 0 的 fixture 驱动完整 `capture`，得到的 `.bin` 要与 GUI 导出的数据逐位一致，超时、中断两条路径的退出码正确。
- [ ] `grep` 检查：源码中没有 `Q[A-Z]`、`<unistd.h>`、`<pthread.h>`、`iostream`，也没有 `0x80`、`0x82`–`0x86` 指令常量。

### Gate 2：DL16 真机 Buffer 模式 HIL
**夹具**：用杜邦线连 `PWM0→CH0`、`PWM1→CH1`，并共地。

| 用例 | 场景 | 通过标准 |
| :--- | :--- | :--- |
| HIL-01 | `list --json` | 退出码 0，`model=="ATK-DL16"`，`level==0`，`usb_path` 与 sysfs 中的设备名一致 |
| HIL-02 | PWM0 = 100 kHz / 30%；`capture --rate 20M --samples 1M --channels 0 --trigger 0:rising --pre-trigger 10` | 退出码 0；频率误差 ≤ 1%；占空比误差 ≤ 2%；`trigger_sample_index == 100000`，且 `inspect --from -1us --to 1us` 显示 t=0 处 ±1 个采样内有 CH0 上升沿 |
| HIL-03 | PWM0 = 50 kHz / 50%，PWM1 = 1 kHz / 50%；`--trigger 0:falling,1:high` | 退出码 0；t=0 处 CH0 为下降沿且 CH1 为 1。**同时用本用例冻结 4.5 的 AND/OR 语义** |
| HIL-04 | 关闭 PWM0；`--trigger 0:rising --timeout-ms 1500` | 退出码严格为 4；耗时在 1500–2500 ms 之间；`error.code == TRIGGER_TIMEOUT` |
| HIL-05 | 紧接 HIL-04 执行，不插拔、不 `reset`，PWM0 = 10 kHz / 50% | HIL-04 → HIL-05 连续跑 5 轮，HIL-05 全部退出码 0，且首帧没有残留数据 |
| HIL-06 | PWM0 = 10 MHz / 50%；`--rate 250M --samples 2M` | 退出码 0；频率误差 ≤ 1%；占空比误差 ≤ 5% |
| HIL-07 | 非法参数：通道 16、`--rate 300M`、`--rate 500M`（普通版）、两个边沿条件、阈值 6 V、`--pre-trigger 95` | 退出码严格为 2；`usbmon` 确认没有发出任何帧 |
| HIL-08 | 采集过程中发送 SIGINT | 退出码 7；紧接着执行 HIL-02 成功 |
| HIL-09 | RLE：`--samples 100M --channels 0-15 --rle on`，PWM0 = 1 kHz | 退出码 0；`rle_enabled == true`；统计结果正确 |

### Gate 3：Stream 模式与导出
- [ ] Stream 模式 3 通道 @ 100 MHz 连续采集 1 s，不丢包；16 通道 @ 20 MHz 同样不丢包；ASan 零报错。
- [ ] 人为制造超带宽，返回退出码 5 `STREAM_OVERFLOW`。
- [ ] `export --format vcd|sr` 的输出能被 `sigrok-cli` 解码真实抓取的 UART、I2C、SPI 样本，结果正确（I2C、SPI 需要外部激励源，或者由目标板提供）。
- [ ] `inspect` 和 `stats` 的 JSON 体积受 `--limit` 严格约束（有测试断言字节数上限）。

---

## 9. 审计签核表

| 维度 | 检查项 | 结果 |
| :--- | :--- | :---: |
| 协议真实性 | `src/proto/` 中每个常量都能在 `DL16_PROTOCOL.md` 查到出处；`provisional.hpp` 在 Gate 2 之后为空 | `[ ]` |
| 设备安全 | 代码中不存在 Bootloader 和固件升级指令（`REQ-PROTO-07`） | `[ ]` |
| 依赖纯净 | `ldd atk-cli` 只依赖 libusb 和 libc / libstdc++ | `[ ]` |
| 输出契约 | `--json` 时 `stdout` 中只有一个 JSON 对象（有测试断言） | `[ ]` |
| 内存与边界 | `seal_allocator` 之后没有任何堆分配；RLE 和帧解析能抵御畸形输入（有 fuzz 或属性测试） | `[ ]` |
| 超时与清理 | 超时、SIGINT、USB 错误三条路径都执行了 `ABORT_AND_FLUSH`，并且下一次采集正常 | `[ ]` |
| HIL 回归 | HIL-01 到 HIL-09 全部通过 | `[ ]` |
| 许可证 | `LICENSE`、`NOTICE`、`THIRD_PARTY_NOTICES.md` 齐全 | `[ ]` |

---

## 10. 给 AI Agent 的执行约束
1. **阶段锁定**：每次会话只推进一个 Gate。
2. **证据驱动**：交付时附上实际运行的 workflow 日志、`ctest` 输出，或 HIL 的 JSON 摘要。
3. **真值优先**：实现与本 spec 冲突时，以 `DL16_PROTOCOL.md`（已冻结的部分）为准，并回头修订本 spec。
4. **只读参考**：`reference/atk-logic/` 不得修改。

---

## 附录 A：待决问题（下一轮评审）
1. `[HIL-VERIFY]` 汇总：见 `docs/DL16_PROTOCOL.md` 第 11 节（V1–V10）。其中 V6、V7（`0x87` 和进程退出对 PWM 的影响）决定 HIL 夹具的方案，必须在 Gate 2 之前确认。阈值默认值仍待定。
2. 已决（v1.2）：summary 默认不输出；设备选择用 USB 端口路径；Stream 超限时报错退出。
