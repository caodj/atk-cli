# ATK-Logic DL16 无头 C++ CLI 工程规格与审计手册（SPEC）

| 元数据项 | 内容 |
| :--- | :--- |
| **文档编号** | `SPEC-ATK-DL16-CLI-001` |
| **版本** | `v1.7.1` |
| **目标产物** | `atk-cli`（独立无头 C++23 命令行工具） |
| **目标硬件** | 正点原子 ATK-DL16（普通版，16 通道，USB 2.0，约 1 Gbit 采样缓存，2 路 PWM 输出）；DL16 Plus（`level==1`）v1 允许接入并按普通版参数上限采集，不单独验收高速/大深度档位 |
| **上游参考源** | `reference/atk-logic`（`alientek-openedv/atk-logic`，commit `0dff562` "update 2024.5.13"，GPL-3.0） |
| **目标平台** | v1：Linux x86_64 / arm64。Windows 推迟到 v2（平台系统调用统一收口到 `src/core/sys_posix.*`，为其预留） |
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
| v1.4.0 | 规格审核修订：改为流式分块转置落盘（取消全量 `u16` 内存缓冲），`seal_allocator` 通过 `SealGuard` 仅包裹采集热路径；平台封装统一移入 `src/core/sys_posix.*` 并修正 Gate 1 `grep` 规则；修正 `REQ-PROTO-04` RLE 容量、流式裁剪与 `count==0` 语义；明确握手禁发 `0x87 0`；新增 7.2 Stream 状态机与 `[READOUT]` 剩余采样时长超时公式；明确 DL16 Plus 按普通版上限采集；`--channels`/`--trigger` 允许省略（默认 `0-15`/`none`，无触发时 `trigger_sample_index=0`）；补齐单位后缀、`.sr` ZIP `STORE` 封装、原子写 `.meta.json` 及 `stats`/`inspect` 边界契约；修正 Replay 比对基准（改用 CSV 参考规避上游二进制导出位偏移缺陷） |
| v1.4.1 | Gate 1 规格决定同步：明确 7.1 `[READOUT]` 精确总超时公式 `max(2 s, (samples − pre) / rate + 3 × samples × 启用通道数 / 250e6 s)`（注明 `250e6` 来自上游 `pv/thread/thread_work.cpp:L89-L96` 传输池吞吐常量）；明确 4.4/7.2 Stream 模式 `pre = 0`（`0x11` 字节 8–12 恒为 `0`，标为 `[HIL-VERIFY]`，对应 `DL16_PROTOCOL.md` V12）；在 `REQ-PROTO-04` 中说明 `ceil((depth + 7) / 8)` 的 `+7` 用于容纳收尾移位前的 `0..7` 比特位偏移（`skip_bits & 7`）；更新第 8 节 Gate 1 验收勾选状态 |

| v1.5.0 | Gate 2 真机实测（`DL16_PROTOCOL.md` §12）：已唤醒的 FPGA 不回应 `0x10`，而 `0x87 0` → `0x87 1` 不影响 PWM、进程退出后 PWM 继续输出（V6、V7）。据此握手改为与上游一致的 `0x87 0` → `0x87 1` 唤醒；清理流程仍不发 `0x87 0`；取消 `capture --pwm0/--pwm1` 备选方案。udev 规则改名为 `70-atk-dl16.rules`。另据实测：不开 RLE 时每通道深度上限 62.5M（`--rle auto` 超出即开 RLE）；`[READOUT]` 超时改为 `3 × samples / 20e6`；记录 HIL 首轮结果（触发不生效，HIL-02..05 未通过） |
| v1.6.0 | Gate 2 第二轮（硬件触发解阻塞）：`0x12` 触发编码冻结（`DL16_PROTOCOL.md` §12.1）——载荷恰为 10 字节（字节 0–7 半字节编码不变；条件半字节 `8/9/A/B/C/F`，`B`=双沿复测有效；字节 8：`--trigger none` 时 1、否则 0；字节 9 恒 0），多条件 AND 语义冻结；CLI 保留“最多 1 个边沿条件”拦截（E28，`k_trigger_max_edge_conditions`）；编码器拒绝全 0 使能载荷；4.5 改写为冻结格式；capture 成功 JSON 与 `.meta.json` 新增 `trigger_source:"hardware"`（`--trigger none` 不输出，`.meta.json` 读取端兼容存在/缺失）；§12.1 记录更正（E07 实际下发 `e0` 而非 `B`；E28 结论改为 CLI 拦截）；replay 合成 fixture 的 `0x12` OUT 帧按新编码重新生成（仅 0x12 帧，上行数据不变） |
| v1.6.1 | Gate 2 HIL 回归通过：新增真机脚本 `tests/hil/run_gate2.sh`（HIL-01..09 逐用例断言实际命令、退出码、JSON 关键字段与进程耗时；HIL-03 含 PWM1→CH1 再确认与 AND 反证；HIL-07 以 LD_PRELOAD libusb 调用计数证明不打开设备、不发帧，代替需 root 的 usbmon；不进 ctest，输出目录可指定且不写仓库内）。§8 新增第二轮执行结果表（9/9 通过），§9 勾选 HIL 回归；`DL16_PROTOCOL.md` §12.2 记录 HIL-03 的 AND HIL 证据 |
| v1.7.0 | Gate 3 完成（Stream + 导出，真机证据 `DL16_PROTOCOL.md` §12.3–§12.6，全部 2026-12-03，本行取代本分支此前草稿行 v1.7.0/v1.8.0/v1.9.0——三者互相矛盾且部分结论后被证伪，如"主机可达条件下从不回 order=6"已被 §12.4 修正、"u16 直接索引"热路径已改为字节语义 raw 指针实现）。**冻结**：V12（Stream `pre=0`，§12.3）；硬件溢出真机判定（§8 第 2 项：完全停读 IN 端点 ≥5 s 后设备上报 `order=6 payload[2]==1`，atk-cli 退出 5 `STREAM_OVERFLOW` 且设备紧接恢复，隐藏入口 `--stream-host-stall-ms` + 独立探针矩阵，§12.4；产率超订阅 + 主机正常读取不触发溢出）；导出链真机逐边沿比对（Buffer 硬件触发 + Stream 各导出 vcd/sr，sigrok-cli 读回边沿与 inspect 同窗口逐条 1:1 全等，G3-5/§12.5）；默认阈值 1.6 V（G3-6/§12.5）；V10（±5 V 边界与 0.1 V 步进被固件接受；正阈值基准不随码值跟踪的器件行为记录，§12.6）；`provisional.hpp` 清空、4 个暂定常量连同证据移入 `constants.hpp`。CLI 新增两个隐藏研究入口（均默认关、不在任何 --help、有"不带入口时行为逐字节一致"测试）：`--allow-stream-bandwidth-oversubscribe`、`--stream-host-stall-ms`。§9 审计签核全表完成：协议溯源新增可复现审计 `tests/audit_proto_constants.sh`（注册 ctest `audit_proto_constants`：R1 provisional 为空、R2 全部 constexpr 常量逐条溯源、R3 被引 §/REQ 存在、R4 无禁用码字面量），并补齐缺失的逐行出处注记（src/proto 仅注释变更：frame.cpp CRC 码表、codec.cpp 阈值/PWM 派生量、constants.hpp 条件半字节 7 行）；设备安全字面量 grep；输出契约逐子命令断言核对（export 两个形态均覆盖）；SealGuard/畸形输入证据引用；USB 错误路径回放测试补齐 cancel_all/有界排空断言与"紧接采集成功"（`test_usb_error_cleanup_and_recovery`）；`readelf`/`ldd` 依赖记录；THIRD_PARTY_NOTICES 补登 sigrok-cli 0.7.2（GPL-3.0-or-later，仅测试期工具）。`run_gate2.sh` 夹具自检升级（`pwm_set` enable 后探针核对频率，应对 §12.5/§12.6 器件 PWM period 寄存器异常）。§8 Gate 3 唯一挂起项：真实 UART/I2C/SPI 信号解码（需外部激励源，见该节）。实现与文档偏差清单见附录 A 第 6 项 |
| v1.7.1 | `stats` 与 `capture --summary` 各通道新增 `period_ns: {"min": int, "max": int}` 字段（§5.2 第 5 项、§5.3 JSON 示例）：统计口径与 `freq_hz_median` 一致，仅计相邻两个同向边沿（方向与该通道首个边沿相同）之间的完整周期，数值为周期采样数乘以采样周期纳秒数（与 `high_ns`/`low_ns` 一致）；无完整周期（同向边沿数 `< 2`）时输出 `null`。已有字段保持不变，`schema_version` 维持 `"1.0"` |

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
- 多级触发（上游 `type==1` 分支本身就是空实现：`pv/controller/session_controller.cpp:L323-L326`）。
- 在 `stdout` 输出原始采样流。
- 内置 MCP Server。
- v1 不做 Windows；DL16 Plus（`level==1`）仅按普通版能力上限兼容采集，不开放 500 MHz / 1 GHz 与 `3.5e9` 深度，也不做专门 HIL 验收。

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
├── AGENTS.md  README.md  README.zh-CN.md  CONTRIBUTING.md  CONTRIBUTING.zh-CN.md
├── CMakeLists.txt  CMakePresets.json  .clang-tidy  .clang-format
├── LICENSE  NOTICE  THIRD_PARTY_NOTICES.md
├── docs/
│   ├── SPEC.md                   # 本文件
│   └── DL16_PROTOCOL.md          # Gate 0 产物：协议真值表（逐条带源码行号）
├── packaging/70-atk-dl16.rules
├── reference/atk-logic/          # 上游只读参考，不参与构建，不纳入 git（按 README 克隆）
├── src/
│   ├── core/      # 跨层基础设施：alloc_guard（SealGuard，REQ-ARCH-06）、sys_posix（信号与 fsync，REQ-ARCH-04）
│   ├── proto/     # [L1] 帧编解码、CRC、2048 字节交织、RLE、触发/阈值/采样率编码、分块转置（纯内存）
│   ├── hal/       # [L2] Transport 接口：usb/（libusb-1.0）与 replay/（离线回放）两种实现
│   ├── capture/   # [L3] Buffer/Stream 状态机、超时、流式前导裁剪；link（握手与收发）、device_ops（list/pwm/reset 会话）
│   ├── storage/   # [L4] .bin + .meta.json 流式转置与原子落盘；VCD / .sr 导出
│   ├── analyze/   # [L5] stats / inspect
│   ├── cli/       # [L6] 参数解析、JSON 输出、退出码映射
│   └── main.cpp
└── tests/
    ├── CMakeLists.txt  expect_result.cmake   # CTest 注册；退出码 / abort 断言脚本
    ├── unit/      # 纯离线（每个测试一个可执行文件，check.hpp 断言）
    ├── replay/    # 用录制帧或合成帧 fixture 驱动完整 capture 状态机
    └── hil/       # 真机脚本（PWM 环回）
```

### 3.2 依赖与可移植性

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-ARCH-01` | `MUST NOT` | 不得包含或链接任何 Qt 头文件与模块。 |
| `REQ-ARCH-02` | `MUST` | C++23，编译选项沿用仓库的 `atk_strict_options`（`-Werror -Wconversion -Wsign-conversion -Wshadow -Wold-style-cast -fno-exceptions -fno-rtti`）与 `.clang-tidy`。可失败的操作一律返回 `std::expected<T, Error>`。 |
| `REQ-ARCH-03` | `MUST` | 外部依赖只允许 libusb-1.0。参数解析、JSON **输出**、SHA-256 以及 `.sr` 的最小 ZIP `STORE`（无压缩）归档均自行实现；`.meta.json` 的**读取**只需受限格式的手写解析器。若要引入第三方库，必须能在 `-fno-exceptions` 下编译，并先在本 spec 与 `THIRD_PARTY_NOTICES.md` 中登记。 |
| `REQ-ARCH-04` | `MUST` | 平台系统调用差异（POSIX `sigaction` 处理 `SIGINT`/`SIGTERM`、文件描述符 `fsync`）只能出现在 `src/core/sys_posix.*` 中，头文件只暴露平台无关的 C++ 接口，避免 `storage/` 反向依赖 `hal/` 并为 v2 Windows 预留替换点。 |
| `REQ-ARCH-05` | `MUST` | `src/proto/` 不依赖 libusb、文件系统或时钟，可以 100% 离线单测。 |
| `REQ-ARCH-06` | `MUST` | **内存与流式转置模型**：参数校验阶段先按 `--samples`、启用通道数与 `--max-bytes` 静态核算两项预算——① **落盘预算** `samples × 2 ≤ --max-bytes`；② **采集内存预算** `启用通道数 × ceil((samples + 7) / 8) + 固定缓冲开销（USB 异步传输池 + 残片缓冲 + RLE 展开缓冲 + 固定 1 MiB 转置分块缓冲） ≤ --max-bytes`（不分配全量 `samples × 2` 的 `u16` 内存缓冲）。任一超限即在打开 USB 前返回退出码 `2`（`EXCEEDS_MAX_BYTES`）。在预分配全部采集缓冲区、完成设备打开并启动 libusb 事件线程后，以 RAII `SealGuard` 调用 `seal_allocator()` 包裹采集热路径（`[CONFIGURE]` 至 `[READOUT]`/`[STREAMING]` 结束）；热路径内任何 `operator new` 直接 `std::abort()`；离开热路径后由 `SealGuard` 调用 `unseal_allocator()` 再执行 `[FINALIZE]`（流式分块转置落盘与可选 `--summary` 统计）。 |
| `REQ-ARCH-07` | `MUST` | `hal::Transport` 是抽象接口，提供 `write`、`read(timeout)`、`cancel_all`、`drain` 等操作。`usb` 实现基于 libusb，`replay` 实现回放 `tests/replay/fixtures/*.frames`。`capture/` 只依赖这个接口。 |
| `REQ-ARCH-08` | `MUST` | 验收以 `cmake --workflow --preset debug`（ASan / UBSan + clang-tidy）零告警为准，`release` preset 也必须通过。 |

---

## 4. 协议真值（Gate 0 冻结对象）

> **本节只是摘要。** Gate 0 已经产出 `docs/DL16_PROTOCOL.md`，行号、字节布局、测试向量都以那份文档为准，两者冲突时也以它为准。`[HIL-VERIFY]` 的完整清单见该文档第 11 节（V1–V12）。

### 4.1 设备与端点
| 项 | 值 | 来源 |
| :--- | :--- | :--- |
| VID / PID | `0x1A86` / `0xFFCC` | `pv/static/util.h:L25-L26` |
| Interface | `0`，开启 auto-detach | `pv/usb/usb_base.cpp:L66-L67` |
| OUT / IN 端点 | `0x02` / `0x81`（Bulk） | `pv/usb/usb_control.cpp:L4-L5` |
| 型号识别 | `0x1A86` 是沁恒（WCH）的通用厂商号，**MUST** 用 FPGA 信息应答（`order=2`）`payload[9..len-1]`（去除尾部 `\0`）确认型号，不能只靠 VID/PID 判定。**已冻结**（Gate 2 真机实测，`DL16_PROTOCOL.md` §12 V11：型号字段恰为 4 字节 `"DL16"`，无 `\0` 填充；判断规则=非空且包含 `"DL16"`，常量 `k_expected_model_substring`） | `pv/thread/connect.cpp:L117-L145` |
| 普通版 / Plus | MCU 版本应答 `buf[8]` 即 `level`，`1` 表示 Plus；v1 允许 `level==1` 接入并按普通版能力上限采集 | `pv/thread/connect.cpp:L69-L73,L184` |

### 4.2 帧格式
- **主机 → FPGA 指令帧**（`Write(code, data)`）：
  `00×8 | 0x0A | code | payload_len+1 | payload… | 0x0B | CRC32(4B, LE)`。CRC 覆盖 `code | payload_len+1 | payload`，算法是查表法、初值 0、结果再异或 `0xFFFFFFFF`（`pv/usb/usb_control.cpp:L121-L137,L451-L474`；`pv/static/util.cpp:L170-L181`）。码表已核对，与标准反射多项式 `0xEDB88320` 一致。初值是 0，与 zlib 不同，测试向量见 `DL16_PROTOCOL.md` 2.3 节。
  整帧补零到 2048 的整数倍，再经 `convert_to_device` 做 4×512 字节的 u16 交织（`pv/usb/usb_control.cpp:L506-L551`；`pv/usb/usb_base.cpp:L119-L140`）。
- **主机 → MCU 原始帧**（`SendToMCU`）：512 字节，**不交织、不加 CRC**，格式为 `0x0A | op | args…`，未使用尾部填 `0`（`pv/usb/usb_control.cpp:L476-L498`）。
- **设备 → 主机**：每 2048 字节块先做 `convert_to_pc` 反交织；块内帧格式为 `0x0A | order(1..6) | len16(LE) | payload[len] | 0x00 | 0x0B`。所有 `order=1..6` 的 `payload[0..1]` 均为 2 字节前缀（`order=1` 中 `payload[0]` 为通道号，其余有效字段一律从 `payload[2]` 起算）。帧可以跨 USB 传输边界，解析器 **MUST** 保留尾部残片，和下一块拼接后再解析（`pv/data/analysis.cpp:L3-L94`；`pv/thread/thread_work.cpp:L135-L159,L384`）。

### 4.3 指令表
| 方向 | 码 | 含义 | 来源 |
| :--- | :--- | :--- | :--- |
| MCU | `0x81` | 读 MCU 版本；应答 `0A 81 01 61 ver_hi ver_lo dev_ver ? level` | `usb_control.cpp:L622-L628`；`connect.cpp:L69-L76` |
| MCU | `0x87 state` | 置复位态：`1` 唤醒 FPGA，`0` 休眠（会停掉 PWM，`open` 与清理流程严禁发 `0`，见 `DL16_PROTOCOL.md` 5.3 与第 8 节） | `usb_control.cpp:L434-L441`；`session.cpp:L411-L420` |
| FPGA | `0x10` | 读设备信息 → `order=2` | `usb_control.cpp:L618-L620` |
| FPGA | `0x11` | 采集参数（见 4.4） | `usb_control.cpp:L680-L682` |
| FPGA | `0x12` | 简单触发 / 启动采集（见 4.5）；应答 `order=4` 中 `payload[2]==0x12 && payload[3]==3` 表示参数合法 | `thread_work.cpp:L318-L329` |
| FPGA | `0x15` | 停止；应答 `order=4` 中 `payload[2]==0x15` | `usb_control.cpp:L706-L708`；`thread_work.cpp:L322-L323` |
| FPGA | `0x17` | PWM（见 4.7） | `usb_control.cpp:L688-L704` |
| FPGA | `0x18` | 退出（上游仅在窗口关闭时调用 `frameless_window.cpp:L265`；`atk-cli` 正常退出不发，以免打断 PWM） | `usb_control.cpp:L710-L713` |

上行 `order`：`1` 通道数据、`2` 设备信息、`3` 触发偏移 / 每通道字节数 / 溢出标志、`4` 应答、`5` 进度、`6` 传输完成（Stream 模式下 `payload[2]==1` 表示硬件超容溢出）（`pv/thread/thread_work.cpp:L161-L381`）。

### 4.4 采集参数帧 `0x11`（13 字节）
| 字节 | 含义 | 来源 |
| :--- | :--- | :--- |
| 0 | `bit7` 表示 Buffer 模式（0 为 Stream），`bit6` 表示 RLE | `session_controller.cpp:L226-L244` |
| 1 | 阈值：`bit7` 符号位，`bit6..0 = round_away_from_zero(|V|×10)` | `session_controller.cpp:L247-L251` |
| 2 | 采样率档位码 = 表 4.6 中的序号 + 1 | `session_controller.cpp:L253` |
| 3–7 | 每通道采样深度 `depth`，40 位小端 | `session_controller.cpp:L258-L260`；`util.cpp:L183-L190` |
| 8–12 | 触发前深度 `pre`（40 位小端）：Buffer 模式为 `floor(depth / 100) × pct`；Stream 模式固定 `pre = 0`（字节 8–12 恒为 `0`）**已冻结**（Gate 3 真机实测，见 `DL16_PROTOCOL.md` §12.3：debug 回显的下发载荷字节 8–12 恒 `00×5`，流采集完整无损） | `session_controller.cpp:L262-L264` |

时序：`0x87 1`（唤醒）→ 排空 IN 端点 → `0x11` → **等待 30 ms**（等 FPGA 电压稳定）→ `0x12`（`pv/data/session.cpp:L116-L128`）。

### 4.5 触发帧 `0x12`（10 字节，已冻结）
Gate 2 真机冻结（2026-12-02，依据 `DL16_PROTOCOL.md` §7.3 与 §12.1 黑盒实验及 Master 复测）：设备只对**恰好 10 字节**的载荷执行条件等待（9/11/12 字节一律立即开始采集，字节 8 的“0=等待”语义只在 10 字节时成立）。
- 字节 0–7：每字节编码两个通道（偶数通道占高半字节，奇数通道占低半字节）。半字节 4 位依次为 `[使能, 高电平, 下降沿, 上升沿]`（位布局 `[SRC]`，`session_controller.cpp:L274-L319`）。
- 条件半字节冻结值（使能位恒置 1）：`low=0x8`、`rising=0x9`、`falling=0xA`、`either=0xB`（双沿，Master 复测 2/2 有效）、`high=0xC`、启用但无条件（don't care，恒真直通）`=0xF`；未启用的通道整个半字节为 `0x0`（不采集、不回传）。
- 字节 8：`1` 表示立即采集（即 `--trigger none`），`0` 表示等待触发；字节 9 恒为 `0`。
- 多条件语义已冻结为 **AND**（E26/E27：不可满足分支等待超时、可满足分支 t=0 同时命中且各通道数据同时回传）。
- 编码器 MUST 拒绝 16 个半字节全部为 0 的载荷（E21..E24：设备开始采集但永不完成、不回传数据的退化态），不下发。
- `[CLI]` 拦截规则（保留）：只放行**最多 1 个边沿条件 + 任意个电平条件**的组合。边沿∧边沿要求两个边沿在同一采样同时出现，实际信号上几乎不可能满足（E28 永不触发），故保留拦截；其他组合在下发前拦截，返回退出码 `2`（常量 `k_trigger_max_edge_conditions`，出处 `DL16_PROTOCOL.md` §12.1 E28）。
- 采集成功 JSON 与 `.meta.json` 中，`--trigger` 非 none 时输出 `"trigger_source": "hardware"`；`--trigger none`（含 Stream 模式）不输出该字段。

### 4.6 采样率档位（离散，不支持任意 Hz）
| 序号 | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 |
| :--- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Hz | 1M | 2M | 4M | 5M | 10M | 20M | 25M | 40M | 50M | 100M | 200M | 250M | 500M | 1G |

来源：`qml/session/content/SetContent.qml:L1224-L1262`。约束如下：
- v1 Buffer 模式最高到序号 11（250 MHz）；序号 12、13 为 Plus 专有档位，v1 一律拦截并返回退出码 `2`。
- Stream 模式最高到序号 9（100 MHz），并且要求 `rate × 启用通道数 ≤ 320 000 000`。例外：§5.2 的隐藏入口 `--allow-stream-bandwidth-oversubscribe` 放开本条（档位上限放开到普通版档位 11），用途与风险见 §7.2；Gate 3 真机实测（`DL16_PROTOCOL.md` §12.3/§12.4）：超订阅注入本身不触发溢出（设备无损交付），溢出判定见 §7.2。
- 1 MHz 以下没有档位。`--rate` 不在可用档位中时返回退出码 `2`（`UNSUPPORTED_RATE`），并在 `hint` 中列出当前模式与通道数下的可用档位。

### 4.7 PWM `0x17`
- 开启：`[0x11 | 0x21, period_u32_le, high_u32_le]`，其中 `0x11` 对应 PWM0、`0x21` 对应 PWM1；`period = round(200e6 / f)`，`high = round(period × duty / 100)`（`session_controller.cpp:L351-L363`）。
- 关闭：`[0x10 | 0x20]`（`session_controller.cpp:L365-L373`）。
- 取值与量化校验：频率 `1 Hz–20 MHz`，占空比 `1.0–99.0%`（GUI 为整数 `1–99%`，`SetContent.qml:L1075,L1092-L1093`；CLI 接受浮点占空比）。若量化后 `high == 0` 或 `high >= period`（例如 20 MHz 时 `period=10`，占空比只能按 10% 一档调，传 `--duty 1` 会量化为 `0`），**MUST** 在下发前拦截并返回退出码 `2`（`INVALID_ARGS`），不得静默输出常低或常高电平。成功时在 JSON 中回显 `actual_freq_hz` 和 `actual_duty_pct`。

### 4.8 上行数据与触发定位
- `order=1` 帧的 payload：`channel_id(1B, [0]) | unused(1B, [1]) | data([2..])`。`data` 是该通道的 1-bit 打包数据，每字节 8 个采样，**LSB 在先**（`pv/data/segment.cpp:L214-L231`）。开启 RLE 时，`data` 由 `(count_u8, value_u8)` 字节对组成，按字节展开（`thread_work.cpp:L170-L182`）。
- `order=3` 帧的 payload：`prefix(2B, [0..1]) | trigger_offset(5B LE, [2..6]) | 每通道已写字节数(5B LE × 16, [7..86]，仅 Buffer 模式有) | flags(1B, [87]，仅 Buffer + RLE 模式有)`，其中 `flags.bit0` 表示超容量、`bit1` 表示超带宽。Buffer 模式下每个通道的前部裁剪量 `skip_bits = bytes×8 − pre_trigger_depth − trigger_offset`（仅当 `bytes ≠ 0 && bytes×8 > depth` 时，否则为 0）：在接收 `order=1` 期间先流式丢弃 `skip_bits / 8` 个前导整字节，收尾时再按 `skip_bits & 7` 做比特右移对齐（`thread_work.cpp:L184-L198,L230-L312,L502-L538`）。
- 触发定位与溢出语义：
  - 有触发（`--trigger != none`）：落盘后 `triggered = true`，`trigger_sample_index == pre_trigger_depth`（`thread_work.cpp:L544-L545`）。
  - 无触发（`--trigger none`）：线上下发 `0x11` 与裁剪计算保持与上游一致，但输出 JSON 与 `.meta.json` 中固定置 `triggered = false`、`trigger_sample_index = 0`。
  - Buffer + RLE 超容量（`flags.bit0 == 1`）时按已启用通道中最小的非零 `bytes` 对齐截断，并在结果中置 `overflow = true`；超带宽（`flags.bit1 == 1`）时中止并返回退出码 `5`（`STREAM_OVERFLOW`）。

### 4.9 协议审计红线

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-PROTO-01` | `MUST` | `DL16_PROTOCOL.md` 中每个常量都附源码行号或 usbmon 帧号。 |
| `REQ-PROTO-02` | `MUST NOT` | `src/proto/` 中不得出现没有溯源的魔数。`[HIL-VERIFY]` 项冻结前必须用 `constexpr` 集中放在 `src/proto/provisional.hpp`，并在注释中引用本 spec 的条款编号。 |
| `REQ-PROTO-03` | `MUST` | 阈值编码统一采用"远离 0 取整"，单测覆盖 −5.0、−0.25（编码为 −0.3 V）、−0.1、0、1.65（编码为 17，即 1.7 V）、1.8、3.3、5.0，以及越界值 ±5.1（拒绝）。JSON 回显 `actual_threshold_v`。 |
| `REQ-PROTO-04` | `MUST` | RLE 展开与流式裁剪 **MUST** 做严格边界守卫：遇到奇数长度 `data` 时返回 `ProtoError::MalformedRle`；`count == 0` 允许且视为无操作（不产出字节，与上游 `DL16_PROTOCOL.md` 第 6 节一致）。展开后的字节先扣减前导整字节裁剪量 `skip_bits / 8`，再写入容量为 `ceil((depth + 7) / 8)` 的单通道位缓冲（其中 `+7` 用于容纳收尾移位对齐前尚未去除的 `0..7` 比特位偏移 `skip_bits & 7`）；通道位缓冲写满后，硬件因突发对齐多回传的尾部字节静默截断丢弃（不得越界写、不得动态扩容，也不误判为错误）；若未收到 `order=3` 且单通道累计展开量超出硬件物理缓存上限（128 MiB），返回 `ProtoError::MalformedRle`。 |
| `REQ-PROTO-05` | `MUST` | 帧解析器能正确处理：残片跨块、空块、伪帧头（payload 里出现 `0x0A`）、`len` 超出剩余数据长度；残片缓冲容量固定为单次传输大小，超限判为流损坏。单测逐一覆盖。 |
| `REQ-PROTO-06` | `MUST` | 2048 字节交织和反交织必须互为逆运算，用属性测试验证（随机数据往返一致）。 |
| `REQ-PROTO-07` | `MUST NOT` | 不得发送 `0x80`（进入 Bootloader）、`0x82`–`0x86`（固件升级）、`0x84`（重启 MCU）。上游连接流程会根据缓冲区内容的启发式判断**自动进入 Bootloader**（`pv/thread/connect.cpp:L44-L55`），`atk-cli` 不得复刻这段逻辑。遇到这种情况，或者 MCU 应答 `buf[3]==0x62`（升级态），都返回 `NO_DEVICE`，并提示用户使用官方上位机恢复。FPGA 版本低于 115 或 `order=2` 状态字节 `payload[2] != 1` 时同样返回 `NO_DEVICE`（`DL16_PROTOCOL.md` 5.1、5.2 节）。 |

---

## 5. CLI 契约

### 5.1 全局 I/O 与退出码

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-CLI-01` | `MUST` | 所有业务子命令均接受可选的 `--json` 与 `--log-level <error\|warn\|info\|debug>`（默认 `warn`）。传 `--json` 时，`stdout` 严格只输出一个 UTF-8 JSON 对象（末尾带换行），其余日志一律写到 `stderr`；不传 `--json` 时，`stdout` 输出简洁人类可读文本，错误写到 `stderr`。全局支持 `--help`/`-h` 与 `--version`（写 `stdout`，退出码 `0`）。 |
| `REQ-CLI-02` | `MUST` | `--json` 顶层必须有 `schema_version`（`"1.0"`）、`ok`、`command`；失败时必须有 `error: {code, message, retryable, hint}`。 |
| `REQ-CLI-03` | `MUST` | 严格按下表返回退出码。 |
| `REQ-CLI-04` | `MUST` | 数值与单位解析规则（全程整数运算，禁止浮点换算采样序号）：① 计数值与频率参数（`--rate`、`--samples`、`--freq`、`--limit`、`--glitch-max-samples`）接受十进制 SI 后缀 `k`（$10^3$）/ `M`（$10^6$）/ `G`（$10^9$），允许有限位小数精确折算为整数（如 `2.5M` = `2500000`），折算后若有小数余数则拒绝；② 容量参数（`--max-bytes`）同时接受十进制 `k`/`M`/`G` 与二进制 `Ki`/`Mi`/`Gi`（或 `KiB`/`MiB`/`GiB`，$2^{10}/2^{20}/2^{30}$）；③ 阈值与占空比（`--threshold`、`--duty`）按十进制小数解析；④ 时间参数（`--duration`、`--from`、`--to`）接受带单位 `ns` / `us` / `ms` / `s` 的十进制数（`--from`/`--to` 允许负号），先精确折算为整数纳秒 `t_ns`（表 4.6 所有档位的采样周期 `period_ns = 10^9 / rate_hz` 均为精确整数纳秒）：`--duration` 要求 `t_ns` 能被 `period_ns` 整除并换算为 `samples = t_ns / period_ns`（否则返回退出码 `2`）；`inspect` 的闭区间 `[from_ns, to_ns]` 换算为采样偏移闭区间 `[ceil_div(from_ns, period_ns), floor_div(to_ns, period_ns)]`。 |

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
1. **`list [--json]`**：枚举 `0x1A86:0xFFCC` 设备，返回 `usb_path`、bus/address、`usb_serial`、`model`、`level`（`0` 普通版 / `1` Plus）、MCU / FPGA 版本、USB 速率、`accessible`。握手按 `DL16_PROTOCOL.md` §5.3 执行 `0x87 0` → `0x87 1` 唤醒后读取 `0x10`（实测不影响正在运行的 PWM，§12）。设备被占用、没有权限或固件状态异常时，只返回 `accessible: false` 和原因，`list` 本身依然退出 `0`。
2. **`reset [--device <usb-path>] [--usb-reset] [--json]`**：先完成握手（含 `0x87 0` → `0x87 1` 唤醒，确保 FPGA 可收指令）→ `0x15` 停止 → 关闭两路 PWM（`0x17 [0x20]`、`0x17 [0x10]`）→ `0x87 0` 休眠 → 排空 IN 端点（每次同步读超时 50 ms，遇空包即停，最多 1000 次且整个 `reset` 总时长 ≤ 3 s）→ `libusb_clear_halt`。只有加 `--usb-reset` 时才调用 `libusb_reset_device`。
3. **`pwm --ch <0|1> (--freq <f> --duty <pct> --enable | --disable) [--device …] [--json]`**：参数范围与极值量化拦截见 4.7。握手后下发 `0x17`；进程退出时不发 `0x87 0`、不发 `0x18`。实测 V7：进程退出、句柄关闭后 PWM 继续输出，后续进程的握手（`0x87 0` → `0x87 1`）也不会打断它（`DL16_PROTOCOL.md` §12），因此不需要 `capture --pwm0/--pwm1` 备选方案。
4. **`capture --out <bin-path> [options] [--json]`**
   - `--mode buffer|stream`：默认 `buffer`。
   - `--rate <hz>`：**必填**，必须是表 4.6 中当前模式可用的档位。
   - `--samples <n>`：每通道采样点数，或者用 `--duration <t>` 代替（两者互斥）。**两种模式都必须给出其中之一**，且换算后的 `samples ≥ 100`；Stream 模式也不允许无限采集。
   - `--summary`：在 JSON 中附带各启用通道的统计摘要（字段与 `stats` 相同）。**默认不附带**，这样采集命令的耗时与采样量无关。
   - `--channels <list>`：默认 `0-15`；语法如 `0-3,8`，范围 `0..15`，输出按升序排列。空列表、越界、逆序区间（如 `3-1`）或重复通道号一律返回退出码 `2`。
   - `--threshold <V>`：范围 `−5.0` 到 `5.0`，默认 `1.6`（**已冻结 2026-12-03**：默认阈值（不带 `--threshold`）真机采集 PWM0/PWM1 频率/占空比误差 0，`0x11` 字节 1=`0x10`，对 3.3 V 目标板兼容，见 `DL16_PROTOCOL.md` §12.5；常量 `k_default_threshold_uv`）。
   - `--trigger none | <ch>:<cond>[,…]`：默认 `none`；`cond ∈ {rising, falling, either, high, low}`。组合规则见 4.5；同一通道不得重复指定，且**所有触发通道必须包含在 `--channels` 启用列表中**（否则返回退出码 `2`）。Stream 模式下仅允许 `--trigger none`（传非 `none` 返回退出码 `2` `UNSUPPORTED_TRIGGER`）。
   - `--pre-trigger <pct>`：整数 `1–90`，默认 `10`；仅 Buffer 模式可用（Stream 模式下显式传入 `--pre-trigger` 返回退出码 `2`）。
   - `--rle auto|on|off`：默认 `auto`。**Stream 模式不支持 RLE**（`--mode stream` 下 `auto` 解析为 `off`，显式传 `--rle on` 返回退出码 `2`）；Buffer 模式下 `auto` 在 `samples × 启用通道数 > 1e9`（上游 `SetContent.qml:L1270-L1289`）或 `samples > 62.5M`（v1.5，Gate 2 实测每通道上限，见 `DL16_PROTOCOL.md` §12）时自动打开。
   - `--timeout-ms <ms>`：正整数，默认 `5000`（Buffer 模式下约束等待触发阶段 `[ARMED]` 的超时；Stream 模式下作为最小读超时基线）。
   - `--max-bytes <n>`：默认 `256MiB`，同时分别约束采集期 RAM 预算与落盘文件大小（见 `REQ-ARCH-06`）。
   - `--allow-stream-bandwidth-oversubscribe`（**隐藏入口**，默认关，不出现在任何 --help 文本）：仅限 `--mode stream`；跳过 §4.6 的 `rate × channels ≤ 320e6` 校验并把档位上限放开到普通版档位 11（250 MHz）；Buffer 模式或档位 12/13 下传入一律退出 2。用途与风险见 §7.2（Gate 3 C2 硬件溢出注入研究；超订阅下设备以流控拉长采集时间，未经官方固件验收，不得用于常规采集）。不带该入口时全部预校验行为与原契约逐字节一致。
   - `--stream-host-stall-ms <ms>`（**隐藏入口**，默认 0 = 关闭，不出现在任何 --help 文本）：仅限 `--mode stream`（Buffer 模式传入退出 2）。收到首批 order=1 数据后停读 IN 端点指定毫秒并重置 2 s 空窗计时（该守卫无法区分停读注入与设备停发；其余全部守卫与校验不变）。用途与风险见 §7.2（Gate 3 C2 真机复现设备侧 order=6 超容上报；实测 MCU 1.9 / FPGA 2.22 对完全停读 ≥5 s 在恢复后立即上报 `order=6 payload[2]==1` 并丢弃缓冲数据，见 `DL16_PROTOCOL.md` §12.4）。
   - 预校验（任一不满足即返回退出码 `2`，且不打开 USB）：
     - `samples ≥ 100`；
     - Buffer 模式不开 RLE：`samples × 启用通道数 ≤ 1e9` 且 `samples ≤ 62.5M`（v1.5）；Buffer 模式开 RLE：`samples × 启用通道数 ≤ 1e10`（DL16 Plus 在 v1 同样按此普通版上限校验）；
     - 落盘预算 `samples × 2 ≤ --max-bytes`，且采集内存预算（`REQ-ARCH-06`）`≤ --max-bytes`（超限时返回 `EXCEEDS_MAX_BYTES`）；
     - 档位与模式、通道数匹配（见 4.6）。
5. **`stats --in <bin-path> [--channels <list>] [--glitch-max-samples <n>=1] [--no-verify] [--json]`**：`--channels` 默认取 `.meta.json` 的 `enabled_channels`（请求未启用通道返回退出码 `2`）。逐通道输出 `edges`、`idle_level`（首个采样的电平）、`freq_hz_median`、`duty_pct_median`、`high_ns: {"min": …, "max": …}`、`low_ns: {"min": …, "max": …}`、`period_ns: {"min": …, "max": …}`，以及 `glitches`（脉宽 `≤ n` 个采样的完整脉冲个数）。仅统计两个相邻跳变沿之间的完整脉冲（忽略首尾截断的半脉冲）；`period_ns` 与 `freq_hz_median` 同口径，仅计相邻两个同向边沿（方向与该通道首个边沿相同）之间的完整周期，数值等于周期采样数乘以采样周期纳秒数（与 `high_ns`/`low_ns` 单位和换算规则一致）；同向边沿数 `< 2`（无完整周期）时 `freq_hz_median`、`duty_pct_median` 与 `period_ns` 输出 `null`；无完整高/低脉冲时 `high_ns`/`low_ns` 输出 `null`。
6. **`inspect --in <bin-path> [--channels <list>] --from <t> --to <t> [--limit 200] [--no-verify] [--json]`**：`--channels` 默认取 `enabled_channels`；要求 `--from <= --to`，`1 <= --limit <= 10000`（越界返回退出码 `2`）。时间以 `trigger_sample_index` 为 `0`（可为负，窗口超出采集首尾边界的部分自动裁剪到有效采样范围 `[0, captured_samples - 1]`）。返回 `edges: [{"t_ns": int, "ch": int, "dir": "rising"|"falling"}]`（按 `(t_ns, ch)` 升序排列后截取前 `--limit` 条）、`levels_at_from`（裁剪后窗口起始采样处各通道电平）、`levels_at_t0`（`trigger_sample_index` 处各通道电平）、`total_edges_in_window`、`truncated`。
7. **`export --in <bin-path> --format vcd|sr --out <path> [--channels <list>] [--from <t>] [--to <t>] [--max-bytes <n>=256MiB] [--no-verify] [--json]`**：导出文件供 `sigrok-cli -i <path> -P uart:rx=D0 …` 解码。通道统一命名为 `D0`..`D15`（保留原始通道号：非连续子集如 0,3,9 导出为 `D0`/`D3`/`D9`，不重排）。`.sr` 采用自研最小 ZIP `STORE`（method=0，无压缩，标准 IEEE CRC-32 初值 `0xFFFFFFFF`）归档，内含 `version`（`"2"`）、`metadata`（设置 `samplerate`、`total probes=16` 或所选最大通道、`unitsize` 见下方 ③、`probe1=D0`…）与分片文件 `logic-1-1`…（每片 ≤ 4 MiB 且为 unitsize 整数倍）。预计或实际输出文件超过 `--max-bytes` 时中止、删除 `.tmp` 并返回退出码 `2`（`EXCEEDS_MAX_BYTES`）。README 要给出 UART、I2C、SPI 三个示例命令。

   Gate 3 实现澄清（SPEC 未明确处的既定选择）：① 输入读取经 REQ-STOR-04 校验（长度严格相等、`trigger_sample_index < captured_samples`、SHA-256，`--no-verify` 仅跳过 SHA-256）；损坏输入（长度不匹配、SHA-256 不匹配、缺 `.meta.json`、触发序号越界）返回退出码 `6`（`CORRUPT_INPUT`）。② `--channels` 默认取 `enabled_channels`，请求未启用通道返回退出码 `2`；`--from`/`--to` 省略时取捕获首/尾，换算与裁剪同 `inspect`（REQ-CLI-04，t=0 在 `trigger_sample_index`，窗口裁剪到 `[0, captured_samples-1]`）；`--from > --to` 或裁剪后窗口为空均返回退出码 `2`。③ `.sr` probe 映射保留采样字原始位位置（probe k 对应 bit k-1，未选通道位恒 0），`total probes =` 最大选中通道号 + 1，`unitsize =` 最大选中通道号 ≥ 8 时为 2，否则为 1；`samplerate` 采用 sigrok 惯例形如 `20 MHz`。④ VCD 使用 `$timescale <period_ns> ns`（表 4.6 全部档位的 period_ns 均为精确整数纳秒；注意：非 1/10/100 的倍率超出 IEEE 1364，但这是 sigrok 的 VCD 输入恢复精确采样率所需的写法——sigrok-cli 0.7.2 实测按 `1e12 / (period_ns ps)` 报告采样率、按最终时间戳报告采样数）；时间戳以采样序号为单位、相对窗口起点（窗口采样 0 位于 `#0`，`#0` 处写全部通道初值，仅输出发生变化的通道行；收尾时间戳 `#<导出采样数>` 落在最后一个采样之后）。用 `$timescale 1ns` + 纳秒时间戳的错误写法会被 sigrok 重采样到 1 GHz，采样数与采样率均错误（Gate 3 实测）。⑤ 预检体积：`.sr` 按精确字节数；VCD 只保留真实下界预检（头 + `#0` 初值行 + 收尾时间戳行），最坏情形上界（22 + 3×通道数 字节/采样）会错误拒绝低活动大捕获（如 100M 采样 × 1 通道），已移除；写出的实际字节数随写随校验，超限即中止。⑥ 导出经 `<out>.tmp` + fsync + rename 原子落盘，任何失败删除 `.tmp`。

### 5.3 JSON 示例
`capture --summary` 成功时返回下面的结构；不加 `--summary` 时没有 `summary` 字段：
```json
{
  "schema_version": "1.0", "ok": true, "command": "capture",
  "device": {"model": "ATK-DL16", "level": 0, "mcu_fw": "x.y", "fpga_fw": "x.y", "usb": "2.0", "usb_path": "1-2"},
  "config": {"mode": "buffer", "sample_rate_hz": 20000000, "requested_samples": 1000000,
             "channels": [0, 1], "threshold_v": 1.65, "actual_threshold_v": 1.7,
             "trigger": "0:rising,1:high", "pre_trigger_pct": 10, "rle_enabled": false},
  "result": {"triggered": true, "trigger_sample_index": 100000, "trigger_source": "hardware",
             "captured_samples": 1000000,
             "overflow": false, "elapsed_ms": 142,
             "output_bin": "/tmp/cap.bin", "output_meta": "/tmp/cap.bin.meta.json"},
  "summary": {"0": {"edges": 2000, "idle_level": 0, "freq_hz_median": 100000.0, "duty_pct_median": 30.0,
                    "high_ns": {"min": 2950, "max": 3050}, "low_ns": {"min": 6950, "max": 7050},
                    "period_ns": {"min": 9950, "max": 10050}, "glitches": 0}}
}
```
失败示例沿用 v1.0（`TRIGGER_TIMEOUT`，退出码 4）。`result.trigger_source` 仅在 `--trigger` 非 none 时出现（值恒为 `"hardware"`，见 4.5）；`--trigger none` 时无该字段。

---

## 6. 落盘格式

传入 `--out <bin-path>`（如 `/tmp/cap.bin`）时，采样文件为 `<bin-path>`，元数据伴随文件固定为 `<bin-path>.meta.json`。

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-STOR-01` | `MUST` | `<bin-path>` 每个采样占 `uint16_t`（小端），`bit n` 对应 `CHn`，未启用的通道位恒为 0。从按通道打包的位流（带比特内偏移 `0..7`）分块转置成 `u16` 切片的纯函数放在 `proto/transpose`，并做单测（16 通道全开、单通道、非连续通道、非零位偏移、跨分块边界）。 |
| `REQ-STOR-02` | `MUST` | `<bin-path>.meta.json` 的字段：`format:"u16_le_bitmask"`、`sample_rate_hz`、`captured_samples`、`trigger_sample_index`、`triggered`、`trigger_source`（可选：仅 `--trigger` 非 none 时输出，值恒为 `"hardware"`，见 4.5；读取端 MUST 兼容该字段存在或缺失）、`enabled_channels`、`threshold_v`、`actual_threshold_v`、`mode`、`rle_enabled`、`overflow`、`device`、`timestamp_utc`、`bin_sha256`、`atk_cli_version`。 |
| `REQ-STOR-03` | `MUST` | 双文件同目录原子写：先流式分块转置写入 `<bin-path>.tmp`（同时流式计算 SHA-256）→ `fflush` 并校验总字节数 `== captured_samples × 2` → `fsync`（经 `src/core/sys_posix.*`）→ `rename` 为 `<bin-path>`；随后写 `<bin-path>.meta.json.tmp` → `fflush` → `fsync` → `rename` 为 `<bin-path>.meta.json`。失败或中断时清理遗留 `.tmp`；只有 `<bin-path>` 没有 `<bin-path>.meta.json` 的文件视为不完整，分析命令读到时返回退出码 `6`（`CORRUPT_INPUT`）。 |
| `REQ-STOR-04` | `MUST` | 分析与导出命令（`stats`/`inspect`/`export`）读入时校验：文件长度严格等于 `captured_samples × 2`、`trigger_sample_index < captured_samples`（`captured_samples > 0` 时），以及 `bin_sha256`（SHA-256 校验可用 `--no-verify` 跳过）。不满足时返回退出码 `6`（`CORRUPT_INPUT`）。 |

---

## 7. 采集状态机与 USB 健壮性

### 7.1 Buffer 模式
```text
[VALIDATE] ──非法或超预算──► EXIT 2（不打开 USB）
   │ 预分配通道位缓冲、传输池与 1 MiB 转置分块缓冲
[OPEN] open + claim(0) ──失败──► EXIT 3
   │ drain → 0x81 → 0x87 0 → 0x87 1 → drain → 0x10 识别型号与 FPGA≥115（不符 → EXIT 3）→ drain
   │ 启动 libusb 异步事件线程
   ▼ ══════════ 进入 SealGuard（seal_allocator()，零堆分配热路径） ══════════
[CONFIGURE] 0x11 → sleep 30ms → 0x12 ──应答 ≠ 3──► ABORT → EXIT 5 (DEVICE_NACK)
[ARMED]  等待触发：收到 order=5 (progress > pre_trigger_depth)、order=3 或 order=1 任一即进入 [READOUT]
   ├─ 等待超过 --timeout-ms ──► ABORT → EXIT 4 (TRIGGER_TIMEOUT)
   ├─ SIGINT / SIGTERM ──────► ABORT → EXIT 7 (INTERRUPTED)
   └─ USB error ─────────────► ABORT → EXIT 5 (USB_IO)
[READOUT] order=3（记录 skip_bits / overflow）→ order=1*（RLE 展开 + 流式丢弃 skip_bits/8 整字节）→ order=6
          总超时 = max(2 s, (samples − pre) / rate + 3 × samples / 20e6 s)
   ▲ ══════════ 离开 SealGuard（unseal_allocator()） ═══════════════════════
[FINALIZE] STOP_CLEANUP → 比特级移位对齐（skip_bits & 7）→ 流式分块转置 + SHA-256 + 原子落盘 → [summary] → EXIT 0
```
注：`[READOUT]` 总超时公式中的 `20e6` 为 Gate 2 实测读出速率（约 20.5e6 行/s，与启用通道数无关，见 `DL16_PROTOCOL.md` §12）；v1.4 及以前沿用上游 `pv/thread/thread_work.cpp:L89-L96` 的 `250e6` 字节/s 常量，少通道时低估约 10 倍。

等待触发期间设备周期性发送 `order=5` **已确认**（2026-12-02 Gate 2，`DL16_PROTOCOL.md` §12.1：等待期间恒等于 `pre`、约 0.5 ms 一帧，采集期间爬升到 `depth`，上游“progress > pre 即已触发”判定吻合）；order=3 在数据回传前到达、order=6 为完成帧（V5，同节）。

### 7.2 Stream 模式
```text
[VALIDATE] ──非法或超预算（含 --rle on / 非 none 触发拦截）──► EXIT 2（不打开 USB）
   │ 预分配通道位缓冲、传输池（≥32 × 16 KiB）与 1 MiB 转置分块缓冲
[OPEN] 同 7.1
   ▼ ══════════ 进入 SealGuard（seal_allocator()，零堆分配热路径） ══════════
[CONFIGURE] 0x11（bit7=0, bit6=0, pre=0，已冻结：DL16_PROTOCOL.md §12.3）→ sleep 30ms → 0x12（byte8=1 立即采集）──应答 ≠ 3──► ABORT → EXIT 5
[STREAMING] 连续接收 order=1 追加写入各启用通道位缓冲
   ├─ 收到 order=6 且 payload[2]==1 ──────────► ABORT → EXIT 5 (STREAM_OVERFLOW)
   ├─ 各启用通道均收满 samples 或收到正常 order=6 ─► 结束采集
   ├─ 单次空窗 > 2s 或总时长 > max(--timeout-ms, 采样时长 + 2s) ─► ABORT → EXIT 5 (USB_IO)
   └─ SIGINT / SIGTERM ───────────────────────► ABORT → EXIT 7 (INTERRUPTED)
   ▲ ══════════ 离开 SealGuard（unseal_allocator()） ═══════════════════════
[FINALIZE] STOP_CLEANUP → 流式分块转置 + SHA-256 + 原子落盘（triggered=false, trigger_sample_index=0）→ [summary] → EXIT 0
```

Gate 3 真机实测补充（`DL16_PROTOCOL.md` §12.3/§12.4，MCU 1.9 / FPGA 2.22）：超订阅产率 + 主机正常读取下设备无损交付（不回溢出帧）；**完全停读 IN 端点 ≥5 s**（隐藏入口 `--stream-host-stall-ms`，或独立探针 `hil_stream_overflow_probe`）则设备在恢复后立即上报 `order=6 payload[2]==1`（硬件容量超限，上游“采集的数据超出硬件容量上限”），atk-cli 映射为退出 5 `STREAM_OVERFLOW`；停读 3 s 无损。C1 小数据量（37.5–40 MB < 128 MiB 板上缓存）的 1.39 s 设备侧完成时间可由“先采集进缓存再排空”的纯缓冲解释，“FPGA 冻结逻辑域”仅为假设（§12.3）。上图 `STREAM_OVERFLOW` 路径已有真机复现（G3-4，3/3 次 exit 5 且无残留、设备完全恢复），离线 fixture（`test_capture_replay` 场景 5）继续覆盖回归。

隐藏入口 `--allow-stream-bandwidth-oversubscribe`（默认关、不出现在任何 --help）：跳过 §4.6 Stream 模式的 `rate × channels ≤ 320e6` 带宽校验并把档位上限放开到普通版硬件档位 11（250 MHz）；仅允许与 `--mode stream` 组合（Buffer 模式或 Plus 专有档位 12/13 仍拦截，退出 2）。用途：Gate 3 C2 硬件溢出注入与上限研究；风险：超订阅下设备以流控方式拉长采集时间（墙钟不可按 rate 换算），高于 GUI 认可上限的行为未经官方固件验收，不得用于常规采集。不带该入口时全部校验行为与原契约逐字节一致（有测试断言）。

隐藏入口 `--stream-host-stall-ms <ms>`（默认 0 = 关闭、不出现在任何 --help）：仅限 `--mode stream`；收到首批 order=1 数据后停读 IN 端点指定毫秒并重置 2 s 空窗计时。用途：Gate 3 C2 真机复现设备侧超容上报（`DL16_PROTOCOL.md` §12.4）；风险：停读期间设备可能丢弃缓冲数据并终止本次采集（实测 ≥5 s 时 100% 触发 order=6 超容），且停读行为未经官方固件验收，不得用于常规采集。不带该入口时全部校验与守卫行为与原契约逐字节一致（有测试断言）。

### 7.3 条款

| 需求编号 | 级别 | 条款 |
| :--- | :--- | :--- |
| `REQ-HAL-01` | `MUST` | 所有退出路径都通过 RAII 执行 `ABORT_AND_FLUSH`：`0x15` 停止 → 等 `order=4 [payload[2]==0x15]`（最多 200 ms）→ 取消全部在途传输，并在 1 s 内等它们全部回调完成 → 排空 IN 端点（每次同步读 50 ms，遇空包即停，最多 1000 次，与上游 `thread_work.cpp:L489-L497` 一致）→ release / close。整个流程必须有总时长上限（≤ 3 s）。**清理流程不发 `0x87 0` 与 `0x18`**，FPGA 保持唤醒；`open` 握手按上游发 `0x87 0` → `0x87 1`（已唤醒的 FPGA 不回应 `0x10`；实测不影响 PWM，`DL16_PROTOCOL.md` §5.3、§12）。只有 `reset` 子命令才关闭 PWM 并让 FPGA 休眠。 |
| `REQ-HAL-02` | `MUST` | 触发超时之后，紧接着的下一次 `capture` **不需要插拔、也不需要执行 `reset`** 就能成功（HIL-05）。 |
| `REQ-HAL-03` | `MUST` | 采集期间使用异步 `libusb_transfer` 传输池（Buffer 模式 ≥ 16 个、Stream 模式 ≥ 32 个，每个 ≥ 16 KiB；上游为 40 × 16 KiB，见 `usb_base.h:L20-L22`），由独立的事件线程调用 `libusb_handle_events_timeout_completed`。 |
| `REQ-HAL-04` | `MUST` | 任何 USB 操作都要设置显式的非零超时：控制和指令帧 100 ms，同步批量读 50 ms，异步批量读 500–1200 ms。 |
| `REQ-HAL-05` | `MUST` | 提供 `packaging/70-atk-dl16.rules`，匹配 `ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="ffcc"`，并设置 `TAG+="uaccess"`。文件编号必须小于 73：systemd 的 `73-seat-late.rules` 只给此时已带 `uaccess` 标签的设备授予 ACL，编号 99 的规则打标签太晚，不生效（2026-12-02 实测）。 |
| `REQ-HAL-06` | `MUST` | 进程内同一时间只打开一个设备；遇到 `LIBUSB_ERROR_BUSY` 映射为 `DEVICE_BUSY`（退出码 3），`hint` 提示关闭 ATK-Logic GUI。 |

---

## 8. 分阶段交付与验收

一次会话只推进一个 Gate；当前 Gate 没有全部勾选之前，不得进入下一个。

### Gate 0：协议考古（只产出文档，不写 `src/`）
- [x] `docs/DL16_PROTOCOL.md` 逐条复核第 4 节，补全字节级细节：`order=2` 应答的完整字段布局、MCU 应答布局、`order=6` 的 payload、CRC 码表。
- [x] 列出全部 `[HIL-VERIFY]` 项，给每项设计抓包方法（在 GUI 上做对应操作，同时用 `usbmon` / Wireshark 抓包）。
- [x] `packaging/70-atk-dl16.rules`（原名 99-，2026-12-02 改名，原因见 `REQ-HAL-05`），并用 `lsusb -d 1a86:ffcc` 验证能识别设备（2026-12-02：设备可识别，规则通过 `udevadm verify`；规则装到系统中需要 sudo，由用户执行）。
- [x] 编写抓包规程 `tests/replay/fixtures/README.md` 覆盖标准场景（list/连接、PWM 开关与 `kill -9` 保持验证、Buffer 无触发采集、Buffer 边沿触发采集、触发超时后停止、RLE 采集；真机录制的 `.frames` 与 CSV 参考文件可在具备硬件环境时补入）。

### Gate 1：离线实现与单测（不接硬件）
- [x] `cmake --workflow --preset debug` 和 `--preset release` 均零错误、零告警。
- [x] `ctest --preset debug` 全部通过（debug / release workflow 已包含 test 步骤）。
- [x] 单测覆盖 `REQ-PROTO-03` 到 `REQ-PROTO-06`、4.5 的触发编码与组合拦截（含未启用通道设触发拦截）、4.6 的档位校验、4.7 的 PWM 量化与极值拦截、分块转置（含非零位偏移）、`REQ-CLI-04` 单位解析、`stats` 的精度与空边沿 `null` 边界（合成方波误差 ≤ 1 个采样）、`inspect` 的排序与截断。
- [x] Replay 测试：用合成帧 fixture（及已录制的真机 `.frames` fixture，若已补交）驱动完整 `capture` 状态机，得到的采样序列与参考真值（真机 fixture 以 GUI 导出的 CSV 为准，规避上游原始二进制导出的 `skip_bits & 7` 位偏移缺陷）逐采样一致；超时、中断、设备拒绝参数三条路径的退出码正确（注：目前尚未录得真机抓包 fixture，当前仅以合成 fixture 验证）。
- [x] `grep` 检查：除 `src/core/sys_posix.*` 允许包含 `<unistd.h>` 与 `<csignal>`/`<signal.h>` 外，其余源码与测试中没有 `Q[A-Z]`、`<unistd.h>`、`<pthread.h>`、`iostream`；全仓 `src/` 与 `tests/` 中不存在 `0x80`、`0x82`–`0x86` 指令常量。

### Gate 2：DL16 真机 Buffer 模式 HIL
**夹具**：用杜邦线连 `PWM0→CH0`、`PWM1→CH1`，并共地。

| 用例 | 场景 | 通过标准 |
| :--- | :--- | :--- |
| HIL-01 | `list --json` | 退出码 0，`model` 与 S1 抓包冻结值一致（普通版 `level==0`），`usb_path` 与 sysfs 中的设备名一致 |
| HIL-02 | PWM0 = 100 kHz / 30%；`capture --out /tmp/h2.bin --rate 20M --samples 1M --channels 0 --trigger 0:rising --pre-trigger 10 --json` | 退出码 0；频率误差 ≤ 1%；占空比误差 ≤ 2%；`trigger_sample_index == 100000`，且 `inspect --from -1us --to 1us` 显示 t=0 处 ±1 个采样内有 CH0 上升沿 |
| HIL-03 | PWM0 = 50 kHz / 50%，PWM1 = 1 kHz / 50%；`--channels 0,1 --trigger 0:falling,1:high` | 退出码 0；t=0 处 CH0 为下降沿且 CH1 为 1。**同时用本用例冻结 4.5 的 AND/OR 语义**（注：PWM1→CH1 已实测连通，2026-12-02 `DL16_PROTOCOL.md` §12.1；AND 语义已由 §12.1 E26/E27 冻结，本用例按原样执行以回归验证 AND 编码） |
| HIL-04 | 关闭 PWM0；`--channels 0 --trigger 0:rising --timeout-ms 1500` | 退出码严格为 4；进程总耗时在 1500–3500 ms 之间（含握手与清理）；`error.code == TRIGGER_TIMEOUT` |
| HIL-05 | 紧接 HIL-04 执行，不插拔、不 `reset`，PWM0 = 10 kHz / 50% | HIL-04 → HIL-05 连续跑 5 轮，HIL-05 全部退出码 0，且首帧没有残留数据 |
| HIL-06 | PWM0 = 10 MHz / 50%；`capture --out /tmp/h6.bin --rate 250M --samples 2M --json`（使用默认通道 `0-15` 与默认 `--trigger none`） | 退出码 0；`triggered == false`；`trigger_sample_index == 0`；CH0 频率误差 ≤ 1%，占空比误差 ≤ 5% |
| HIL-07 | 非法参数：通道 16、`--rate 300M`、`--rate 500M`、两个边沿条件、未启用通道设触发（`--channels 0 --trigger 1:rising`）、阈值 6 V、`--pre-trigger 95`、`--samples 50` | 退出码严格为 2；`usbmon` 确认没有发出任何帧 |
| HIL-08 | 采集过程中发送 SIGINT | 退出码 7；紧接着执行 HIL-02 成功 |
| HIL-09 | RLE：`capture --out /tmp/h9.bin --rate 20M --samples 100M --channels 0-15 --rle on --json`（默认 `--max-bytes 256MiB`），PWM0 = 1 kHz | 退出码 0；`rle_enabled == true`；`trigger_sample_index == 0`；CH0 统计结果正确 |

**2026-12-02 首轮执行结果**（DL16 普通版，MCU 1.9 / FPGA 2.22；细节见 `DL16_PROTOCOL.md` §12）：

| 用例 | 结果 | 说明 |
| :--- | :---: | :--- |
| HIL-01 | 通过 | `model=DL16`、`level=0`、`usb_path=1-2`（与 sysfs 一致） |
| HIL-02 | **失败** | 设备不执行触发条件，总是立即触发，t=0 处无对应边沿（`0x12` 格式疑已变更） |
| HIL-03 / 04 / 05 | 阻塞 | 依赖触发；HIL-04 的条件永远"满足"，无法超时 |
| HIL-06 | 通过 | 10.000 MHz，占空比 52%（4 ns 分辨率），`triggered=false`，`trigger_sample_index=0` |
| HIL-07 | 通过 | 8 类非法参数均退出 2，`libusb_open` / 批量传输调用 0 次（`LD_PRELOAD` 计数代替 usbmon） |
| HIL-08 | 通过 | SIGINT 后约 1.86 s 退出 7、无残留文件；随后的采集成功（因触发不可用，以不带触发的采集代替 HIL-02） |
| HIL-09 | 通过 | 100M 点 RLE，CH0 1 kHz / 50%，高低电平各 500000 ns |

**第二轮执行结果**（2026-12-02，脚本 `tests/hil/run_gate2.sh`，硬件触发解阻塞后全用例回归；DL16 普通版 MCU 1.9 / FPGA 2.22，USB 端口 `1-2`；耗时为脚本实测进程墙钟）：

| 用例 | 结果 | 说明 |
| :--- | :---: | :--- |
| HIL-01 | 通过 | 退出 0（385 ms）：`model=DL16`、`level=0`、`usb_path=1-2`，sysfs `idVendor/idProduct` = `1a86/ffcc` 一致 |
| HIL-02 | 通过 | 退出 0（824 ms）；`trigger_source="hardware"`、`trigger_sample_index=100000`；CH0 100000.0 Hz（误差 0 ≤ 1%）、占空比 30%（误差 0 ≤ 2%）；`inspect` 中 t=0 处 `t_ns=0` CH0 rising（±1 采样内） |
| HIL-03 | 通过 | PWM1→CH1 再确认：CH1 1000 Hz / 50%（误差 0）；AND 采集退出 0（设备侧 442 ms），`trigger_sample_index=100000`，t=0 CH0 falling 且 `levels_at_t0` CH1==1；AND 反证：PWM1 关闭（`--trigger none` 确认 CH1 恒 0，`edges=0`）后同命令 + `--timeout-ms 1500` 退出 4 `TRIGGER_TIMEOUT`（2261 ms），改 `1:low` 退出 0 且 t=0 CH1==0（详见 `DL16_PROTOCOL.md` §12.2） |
| HIL-04 | 通过 | 5/5 轮退出严格 4、`error.code=TRIGGER_TIMEOUT`，耗时 2231–2273 ms（均在 1500–3500 ms），无 `.bin`/`.meta.json`/`.tmp` 残留 |
| HIL-05 | 通过 | 5/5 轮紧接 HIL-04 后退出 0（不插拔、不 reset），`trigger_sample_index==100000`（=pre），t=0 ±1 采样 CH0 rising，CH0 10 kHz（误差 0 ≤ 1%）——首帧无残留数据 |
| HIL-06 | 通过 | 退出 0；`triggered=false`、`trigger_sample_index=0`、JSON 无 `trigger_source` 字段；CH0 10.000 MHz（误差 0 ≤ 1%）、占空比 52%（4 ns 分辨率，≤5%） |
| HIL-07 | 通过 | 8 类非法参数均退出严格 2（`INVALID_ARGS`/`UNSUPPORTED_RATE`/`UNSUPPORTED_TRIGGER`）；`LD_PRELOAD` libusb 调用计数全 0（正对照 `list`：`open=1`、`submit=45`，证明计数生效；代替需 root 的 usbmon） |
| HIL-08 | 通过 | 启动 0.8 s 后发 SIGINT，总耗时 1166 ms 退出 7、无残留文件；随后 HIL-02 全判据复跑通过 |
| HIL-09 | 通过 | 退出 0（进程 6503 ms，设备侧 5425 ms）；`rle_enabled=true`、`trigger_sample_index=0`；CH0 1000 Hz / 50%（误差 0） |

### Gate 3：Stream 模式与导出
- [x] Stream 模式 3 通道 @ 100 MHz 连续采集 1 s（`100M` 点）不丢包；16 通道 @ 20 MHz 连续采集 1 s 同样不丢包；ASan 零报错。（2026-12-03 第一轮真机：每配置连续 3 次，脚本 `tests/hil/run_gate3.sh`，debug 构建；全记录同向沿间隔恰等于周期、偏差 0，见下表与 `DL16_PROTOCOL.md` §12.3）
- [x] 人为制造超带宽或超容，返回退出码 5 `STREAM_OVERFLOW`。（2026-12-03 第二轮真机：超订阅产率（1.6/4 GHz）+ 正常读取不触发溢出（设备无损交付，`DL16_PROTOCOL.md` §12.3）；经隐藏入口 `--stream-host-stall-ms 10000` 完全停读 IN 端点 10 s 后设备在恢复时上报 `order=6 payload[2]==1`，atk-cli 退出 5 `STREAM_OVERFLOW`，3/3 次无 `.bin`/`.meta.json`/`.tmp` 残留，每次紧接的正常采集退出 0（不插拔、不 reset），见 §12.4 与 `tests/hil/run_gate3.sh` G3-4；独立探针矩阵（无停读 / 5/15/60 s 停读 / 3ch 对照）见 `DL16_PROTOCOL.md` §12.4）
- [ ] **挂起（suspended，待外部条件）**：`export --format vcd|sr` 的输出能被 `sigrok-cli` 解码真实抓取的 UART、I2C、SPI 样本，结果正确。**原因**：现场无 UART/I2C/SPI 激励源或目标板（仅 2 路 PWM 夹具），无法产生真实协议信号。**已完成的等价与部分验收**：① 离线全链路——合成 UART/I2C/SPI 波形经 vcd/sr 导出后由 sigrok-cli 读回/解码逐字节断言（`tests/sigrok/test_sigrok_roundtrip`，ctest 注册，README 命令形状一致）；② 真机导出链——真实 Buffer（硬件触发）与 Stream 采集的 vcd/sr 导出经 sigrok-cli 读回后全部边沿与 inspect 逐条 1:1 全等（G3-5，`DL16_PROTOCOL.md` §12.5）。**完成条件**：接入目标板或激励源后，采集真实 UART/I2C/SPI 流量，按 README 命令用 sigrok-cli 解码，与已知发送字节比对一致后勾选本项
- [x] `inspect` 的 JSON 体积受 `--limit` 严格约束（有测试断言字节数上限）。（`tests/unit/test_analyze_inspect_size`）

**Gate 3 最终真机执行结果**（2026-12-03，单一完整最终轮：`tests/hil/run_gate3.sh /var/tmp/atk-gate3-final`，**7/7 通过**；DL16 普通版 MCU 1.9 / FPGA 2.22，端口 `1-2`，夹具 PWM0 1 MHz/50% → CH0、PWM1 500 kHz/30% → CH1（`pwm_ensure` 夹具自检：enable 后 2M 采样探针核对频率，不吻合重写最多 3 次）；debug 构建 ASan/UBSan；耗时为脚本实测进程墙钟；逐用例断言细节见脚本头部注释与 `DL16_PROTOCOL.md` §12.3–§12.6）：

| 用例 | 命令（路径缩写；除注明外均含 `--out <dir>/<tag>.bin --device 1-2 --json`） | 退出码 | 关键字段 | 耗时 |
| :--- | :--- | :--: | :--- | :--- |
| G3-1（C1a）stream 100 MHz×3ch×100M ×3 | `capture --mode stream --rate 100M --samples 100M --channels 0-2`（首轮加 `--log-level debug`） | 0/0/0 | `captured_samples=100000000`、`overflow=false`、`triggered=false`、`trigger_sample_index=0`、无 `trigger_source`、无 ASan/UBSan/SealGuard 报告；全记录同向沿间隔 CH0 恰 100、CH1 恰 200 采样（偏差 0） | 18401/18453/18384 ms |
| G3-2（C1b）stream 20 MHz×16ch×20M ×3 | `capture --mode stream --rate 20M --samples 20M --channels 0-15` | 0/0/0 | 同上；CH0/CH1 间隔恰 20/40 采样（偏差 0） | 7422/7423/7360 ms |
| G3-3（C2 注入）超订阅 ×3 + 3 s 主机停顿 | `capture --mode stream --rate 100M --samples 100M --channels 0-15 --timeout-ms 20000 --allow-stream-bandwidth-oversubscribe`；停顿轮后台启动后 SIGSTOP 3 s | 0/0/0 + 停顿轮 0 | 注入轮 `overflow=false`、无损（设备节流/缓冲交付，沿间隔恰 100/200）——产率超订阅不触发设备侧溢出；每轮紧接 `20M×16ch×2M` 正常采集退出 0；停顿轮 `overflow=false`、无损 | 注入 33631/33765/33732 ms；紧接采集 1471/1465/1408 ms；停顿轮 36648 ms |
| G3-4（C2 判定）隐藏停读注入 ×3 | `capture --mode stream --rate 100M --samples 500M --channels 0-15 --timeout-ms 60000 --max-bytes 2GiB --allow-stream-bandwidth-oversubscribe --stream-host-stall-ms 10000` | 5/5/5 | `error.code=STREAM_OVERFLOW`（设备 order=6 payload[2]==1 驱动，§12.4）；无 `.bin`/`.meta.json`/`.tmp` 残留；每轮紧接 `20M×16ch×2M` 正常采集退出 0、`captured_samples=2000000`、`overflow=false`（设备完全恢复，不插拔不 reset） | 注入 10927/10924/10916 ms；紧接采集 1419/1461/1463 ms |
| G3-5（C5）导出链真机逐边沿比对 | `capture`（Buffer `--rate 20M --samples 2M --channels 0,1,3 --trigger 0:rising --pre-trigger 10`；Stream 同参数无触发）→ `export --format vcd\|sr --channels 0,1 --from -25us --to 25us`（Buffer）／`--channels 0,3 --from 8us --to 108us`（Stream）→ `hil_export_edge_compare`（sigrok-cli 读回 vs inspect） | 全 0 | Buffer：`triggered=true`、`trigger_sample_index=200000`、`trigger_source="hardware"`；窗口 1001 采样、151 条边沿 1:1 全等（t_ns/ch/dir）、sigrok 采样率==20 MHz、`truncated=false`；Stream：窗口 2001 采样、201 条边沿 1:1 全等（非连续通道 0,3；边沿数 200/201 随窗口相位，两侧计数一致即全等）；vcd 与 sr 四个导出全过 | 导出 402–414 ms；比对 1152–1231 ms |
| G3-6（C7）默认阈值 1.6 V | `capture --rate 20M --samples 2M --channels 0,1 --trigger none --summary --log-level debug`（不带 `--threshold`） | 0 | `config.threshold_v=1.6`、`actual_threshold_v=1.6`；`0x11` 载荷 `80 10 06 80 84 1e 00 00 40 0d 03 00 00`（字节 1=`0x10`）；CH0 1 MHz/50%、CH1 500 kHz/30% 误差 0（§12.5） | 1248 ms |
| G3-7（C7/V10）阈值边界与 0.1 V 步进 | Stream ×3：`capture --mode stream --rate 20M --samples 2M --channels 0 --threshold 5.0/-5.0/1.1 --trigger none --summary --log-level debug`；Buffer ×2：同参数 ±5.0（无 --mode） | 全 0 | 字节 1 = `0x32`/`0xB2`/`0x0B`（Buffer 边界复核 `0x32`/`0xB2`）——**V10 冻结**（§12.6）；数据行为：−5.0 恒高（`edges=0`、`idle=1`），+5.0/+1.1 翻转 1 MHz/50%（`edges` 199999..200001，窗口相位决定的整周期计数；正阈值基准不随码值跟踪，朴素"恒低"模型证伪） | 1154–1200 ms/轮 |

注：本轮同日一次中间运行中 G3-7 的 PWM0 夹具触发器件 PWM period 寄存器异常（1 MHz→1.0526 MHz，§12.6），`pwm_ensure` 重写后恢复；上表为恢复逻辑就位后的完整最终轮，全程无异常复发。历史第一/三轮（G3-1..G3-6 的 2026-12-03 早前轮次）结果已由本表取代，逐轮记录见 `DL16_PROTOCOL.md` §12.3/§12.5。

#### 实现与 SPEC / `DL16_PROTOCOL.md` 的偏差清单

以下为代码实现与文档（含外部标准）有出入、经核对为**有意为之或已更正**的全部条目；无未登记的偏差：

1. **VCD `$timescale` 倍率超出 IEEE 1364**：IEEE 1364 只允许 1/10/100 三种倍率，而表 4.6 多数档位的 `period_ns` 不在其中（如 20 MHz→`50ns`、40 MHz→`25ns`、250 MHz→`4ns` 均非法；仅 100 MHz→`10ns`、1 MHz→`1us` 等合法）。实现按 `$timescale <period_ns> ns` 写出，sigrok-cli 0.7.2 实测按 `1e12/(period_ns ps)` 恢复精确采样率（§5.2 第 7 项 ④ 已注明，有真机比对 G3-5）。这是为 sigrok 输入保真而接受的标准偏差。
2. **`.sr` `unitsize` 文档内部矛盾（已更正文档）**：§5.2 第 7 项正文写 `unitsize=2`，同项 Gate 3 澄清 ③ 与实现为「最大选中通道号 ≥8 时 2、否则 1」（`export_format.cpp` `k_sr_min_unitsize=1`；probe k 对应 bit k−1，未选通道位恒 0）。sigrok-cli 读回/解码测试与 G3-5 真机比对在两种 unitsize 下均通过；本轮将正文的 `unitsize=2` 更正为「见 ③」。
3. **隐藏 capture 选项不在 --help**：`--allow-stream-bandwidth-oversubscribe` 与 `--stream-host-stall-ms`（§5.2 第 4 项、§7.2）默认关且不出现在任何 --help 文本——有意偏离"参数应可见"的一般 CLI 预期（研究/HIL 专用，防误用），均有"不带入口时校验行为逐字节一致"的测试断言。
4. **异步传输池 16/32 与上游 40 不同**：`k_pool_transfer_count_buffer=16`、`k_pool_transfer_count_stream=32`（`transport.hpp`），上游恒为 40×16 KiB（`DL16_PROTOCOL.md` §3.1）。REQ-HAL-03 即按此登记（Buffer ≥16、Stream ≥32），非偏差而是已冻结的 `[CLI]` 选择，此处列仅为完备。
5. **握手/清理与上游时序的既定偏离**：不实现 §5.3 第 1 步 300 ms 等待与第 5 步重试、只在开机排空后发一次 `0x81`、收尾不发 `0x87 0`/`0x18`/关 PWM——均为 `DL16_PROTOCOL.md` §5.3/§8.3 与 SPEC `REQ-HAL-01` 明文冻结的 `[CLI]` 策略，实现与之一致（无未登记偏差）。
---

## 9. 审计签核表

| 维度 | 检查项 | 结果 |
| :--- | :--- | :---: |
| 协议真实性 | `src/proto/` 中每个常量都能在 `DL16_PROTOCOL.md` 查到出处；`provisional.hpp` 在 Gate 2 之后为空 | `[x]` 2026-12-03：可复现审计 `tests/audit_proto_constants.sh`（注册 ctest `audit_proto_constants`，`bash tests/audit_proto_constants.sh <repo>` 可手工运行）：R1 `provisional.hpp` 无 constexpr（空占位）；R2 逐文件列出全部 **124 个** constexpr 命名常量及其出处（行内/上方注释引用 `DL16_PROTOCOL.md §`、SPEC/REQ-，或标注"非协议/纯数学/纯单位"的纯换算常量，或派生量继承被引常量出处），本轮为 `k_crc32_table`、codec.cpp 阈值/PWM 派生量、`constants.hpp` 条件半字节 7 行补齐逐行注记（仅注释变更，无行为变化）；R3 所有被引 `§N[.M]` 与 REQ 编号在两份文档中存在；R4 无禁用码字面量。退出码 0，清单随审计输出留存 |
| 设备安全 | 代码中不存在 Bootloader 和固件升级指令（`REQ-PROTO-07`） | `[x]` 2026-12-03：`grep -rnE '0x8[02-6]([^0-9a-fA-F]\|$)' src tests` **零命中**（无任何排除项，审计脚本自身亦不含被禁码字面量；审计 R4 同命令）。允许码字面量仅 `0x10/0x11/0x12/0x15/0x17/0x81/0x87`（`constants.hpp`）；`0x62` 仅作 Bootloader 态识别比较、不下发；0x80/0x82–0x86 在 Gate 1 grep 规则中同步复验（见 §8） |
| 依赖纯净 | `ldd atk-cli` 只依赖 libusb 和 libc / libstdc++ | `[x]` 2026-12-03 release：`readelf -d build/release/atk-cli \| grep NEEDED` = `libusb-1.0.so.0`、`libstdc++.so.6`、`libm.so.6`、`libgcc_s.so.1`、`libc.so.6`（后三者为工具链运行时）；`ldd` 另见 `libudev.so.1`（libusb 间接引入）；开发机 libusb-1.0 = 1.0.30。sigrok-cli 0.7.2 为测试期 PATH 工具，不链接、不随产物分发 |
| 输出契约 | `--json` 时 `stdout` 中只有一个 JSON 对象（有测试断言） | `[x]` 2026-12-03：`tests/unit/test_cli_app.cpp` `assert_single_json_line`（`{` 开头、`}` 结尾、恰一行）覆盖 unknown、`export` 缺参、stats/inspect/capture 非法参数、SI 参数通过、list、reset、pwm 全部 JSON 路径；`tests/test_cli_process.cmake` `assert_single_json_stdout`（`{` 开头、`\n` 结尾、单行，另以 `string(JSON …)` 解析校验）进程级覆盖**全部 7 个子命令**：list、capture（无设备 / fixture 成功 / `--summary`）、stats（成功 / 未启用通道）、inspect、**export 两个形态**（vcd 成功 + 缺输入 CORRUPT_INPUT）、pwm（拒绝 / NO_DEVICE）、reset——export 无遗漏 |
| 内存与边界 | `SealGuard` 采集热路径内没有任何堆分配；流式转置不分配全量 `u16` 缓冲；RLE 和帧解析能抵御畸形输入 | `[x]` 代码：`src/capture/capture.cpp` `run_sealed_hot_path`（RAII `core::SealGuard`，`src/core/alloc_guard.hpp`；预分配全部缓冲与传输池在封印之外，`[CONFIGURE]..[READOUT]/[STREAMING]` 热路径内 `operator new` 直接 `std::abort()`，离开后 `[FINALIZE]` 流式分块转置，无全量 `u16` 缓冲，REQ-ARCH-06）。测试：`test_alloc_guard`、`test_alloc_guard_abort`（封印后分配必须 abort）、`test_capture_memory`（50M×16ch 热路径峰值增量 ≤ 采集内存预算、远小于全量 u16）、`test_capture_replay`（Buffer/Stream 回放全路径）；畸形输入：`test_proto_sink`（RLE 奇数长度 `MalformedRle`、`count==0` 无操作、`skip_bits/8` 扣减、写满静默截断、未收 order=3 超 128 MiB 守卫及收单后放行）、`test_proto_parser`（残片跨块、空块、伪帧头、len 越界、残片容量恰 16384/超限）。真机：Gate 2 HIL-01..09 与 Gate 3 最终轮 G3-1..G3-7（debug ASan/UBSan）全程无 SealGuard abort、无 sanitizer 报告（脚本逐用例断言） |
| 超时与清理 | 超时、SIGINT、USB 错误三条路径都执行了 `ABORT_AND_FLUSH`，并且下一次采集正常 | `[x]` 触发超时：HIL-04（5/5 退出严格 4，2221–2280 ms，无残留）+ HIL-05（5/5 紧接采集退出 0、`trigger_sample_index==pre`、首帧无残留）；SIGINT：HIL-08（退出 7、无残留，随后 HIL-02 全判据复跑通过）；USB 错误：`tests/replay/test_capture_replay.cpp` `test_usb_error_cleanup_and_recovery`（本轮新增）——采集期注入 IN 读失败（status −71）→ 断言退出 5 `USB_IO`、`0x15` 停止已下发（recorded OUT 帧）、`0x87 0` 仅握手 1 次而清理中从不出现、从不发 `0x18`、`cancel_all` 恰 1 次、cancel 后有界排空 ≥1 次读且 ≤1000 次、无 `.tmp`/孤立 `.bin` 残留，**且全新回放传输上的紧接采集退出 0**（REQ-HAL-02 离线等价）；真机设备级等价回归为 G3-4（3/3 溢出后紧接采集退出 0）。清理序列实现见 `capture.cpp` `perform_stop_cleanup`（0x15 → 等 order=4 ≤200 ms → cancel_all → 有界排空 ≤3 s） |
| HIL 回归 | HIL-01 到 HIL-09 全部通过 | `[x]` 2026-12-02 第二轮全过（§8 第二轮执行结果表）；2026-12-03 最终复跑 `tests/hil/run_gate2.sh /var/tmp/atk-gate2-final`（release 构建，**9/9**；`pwm_set` 已升级夹具自检——本轮 HIL-03 PWM1 再次触发器件 period 寄存器异常（1015.6 Hz/50.78%，§12.6），探针检出后重写、attempt 2 恢复并继续判据；HIL-04 五轮 2221–2280 ms、HIL-05 五轮紧接采集退出 0） |
| 许可证 | `LICENSE`、`NOTICE`、`THIRD_PARTY_NOTICES.md` 齐全 | `[x]` 2026-12-03 核对：`LICENSE`（GPL-3.0 全文）、`NOTICE`（上游版权与 commit `0dff562`）、`THIRD_PARTY_NOTICES.md`（ATK-Logic commit `0dff562` GPL-3.0 参考翻译；libusb-1.0 ≥1.0.16、开发机 1.0.30、LGPL-2.1-or-later，动态链接；**sigrok-cli 0.7.2 GPL-3.0-or-later，仅测试期 PATH 工具，不链接、不随产物分发**——本轮补登） |

---

## 10. 给 AI Agent 的执行约束
1. **阶段锁定**：每次会话只推进一个 Gate，当前 Gate 在第 8 节全部勾选前不得进入下一阶段。
2. **证据驱动**：交付时附上实际运行的 workflow 日志、`ctest` 输出，或 HIL 的 JSON 摘要。
3. **真值优先**：实现与本 spec 冲突时，以 `DL16_PROTOCOL.md`（已冻结的部分）为准，并回头修订本 spec。
4. **只读参考**：`reference/atk-logic/` 不得修改。

---

## 附录 A：待决问题与已决记录
1. `[HIL-VERIFY]` 汇总：见 `docs/DL16_PROTOCOL.md` 第 11 节（V1–V12）。**已冻结**（均有真机证据，出处见第 11 节各行与第 12 节）：V3、V4、V5、V6、V7、V9、V10（2026-12-03，§12.6）、V11、V12（2026-12-02/03）及 capture 默认阈值 1.6 V（2026-12-03，§12.5）；`src/proto/provisional.hpp` 自此为空，四个原暂定常量连同证据出处移入 `src/proto/constants.hpp`。**剩余未冻结项**（当前单台设备无法冻结，逐项原因）：
   - **V8**（设备序列号是否全部为 `ATK22`，§5.2 第 0 项）：需第二台设备比对；当前唯一设备实测恒为 `ATK22`（2026-12-02 `lsusb -v`），且 `list` 已按契约不使用序列号做设备选择，不阻塞实现；
   - **V1/V2**（order 3–6 `payload[0..1]` 与 MCU 应答 `[7]`、order 2 `[4]` 等保留字段含义）：黑盒只能观测常量值（order=2/6 为 `ff 00`、MCU `[7]=0x00`，§12），含义无法用单台设备进一步确定；atk-cli 帧解析不消费这些字段，无行为风险；
   - ~~V10~~（**已冻结 2026-12-03**，移入上文已冻结清单）：`--threshold ±5.0` 边界字节（`0x32`/`0xB2`，Buffer/Stream 双模式）与 0.1 V 步进（+1.1→`0x0B`、−0.3→`0x83`）均被固件接受、采集完整交付；数据行为另记（正阈值基准不随码值跟踪，朴素"恒低"模型证伪，见 `DL16_PROTOCOL.md` §12.6，HIL 固化为 `run_gate3.sh` G3-7）。
2. 已决（v1.2）：summary 默认不输出；设备选择用 USB 端口路径；Stream 超限时报错退出。
4. 已决（v1.5）：握手发 `0x87 0` → `0x87 1`（与上游一致），清理流程不发 `0x87 0`；不需要 `capture --pwm0/--pwm1`。
3. 已决（v1.4）：流式分块转置落盘（取消全量 `u16` 内存缓冲），`SealGuard` 仅包裹采集热路径；DL16 Plus（`level==1`）允许按普通版上限采集；`--channels` 默认 `0-15`、`--trigger` 默认 `none`，无触发时 `trigger_sample_index` 固定为 `0`。
6. 已决（v1.7.0）：**实现与 SPEC / `DL16_PROTOCOL.md` 的偏差清单**（含 VCD timescale 倍率超出 IEEE 1364、`.sr` unitsize 文档内部矛盾更正、隐藏 capture 选项、与上游行为的既定偏离汇总）见 §8 Gate 3 末尾小节；实现中无未登记偏差。
