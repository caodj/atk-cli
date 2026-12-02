# ATK-Logic DL16 纯 C++ CLI 工程规格与审计手册（SPEC）

| 元数据项 | 内容 |
| :--- | :--- |
| **文档编号** | `SPEC-ATK-DL16-CLI-001` |
| **版本** | `v1.0.0-draft` |
| **目标产物** | `atk-cli`（独立无头纯 C++17 命令行工具） |
| **目标硬件** | 正点原子 ATK-DL16 逻辑分析仪（16 通道，USB 2.0，1 Gbit 板载缓存，2 路 PWM 输出） |
| **上游参考源** | `https://github.com/alientek-openedv/atk-logic`（GPL-3.0） |
| **目标平台** | Linux x86_64/arm64（主力）、Windows x86_64（次级，MSVC / MinGW-w64） |
| **主要调用方** | AI Coding Agent（Codex / Claude Code）及嵌入式开发人员 |
| **规范用语** | 本规范采用 RFC 2119 语义：`MUST`（强制）、`MUST NOT`（禁止）、`SHOULD`（建议）、`MAY`（可选） |

---

## 1. 背景、目标与非目标

### 1.1 核心目标
从开源 Qt 上位机 `alientek-openedv/atk-logic` 剥离底层协议与硬件控制逻辑，构建一个**零 GUI、零 Qt 运行时依赖、契约确定、异常可自愈**的纯 C++17 CLI 工具 `atk-cli`，使 Codex / Claude Code 能够在无人工干预的情况下，完成嵌入式调试中的 **“配置硬件触发 → 捕获信号 → 提取时序统计/协议解码 → 定位故障”** 自动化闭环。

### 1.2 范围界定（In-Scope）
1. **DL16 硬件生命周期管理**：枚举、版本查询、初始化/固件加载（如协议要求）、异常复位与端点清理。
2. **板载 2 路 PWM 控制**：频率、占空比、通道使能控制，用于自检与 HIL 回归测试。
3. **Buffer 模式硬件触发采集（Phase 2 必达）**：16 通道、多档采样率（最高 250 MHz）、阈值电压设定、边沿/电平/组合触发、预触发比例、RLE 解压、硬超时中止。
4. **Stream 模式实时流采集（Phase 3 增量）**：基于 `libusb-1.0` 异步传输池的连续流采集与溢出检测。
5. **面向 Agent 的轻量分析接口**：纯 C++ 边沿统计（`stats`）、时间窗口局部边沿钻取（`inspect`）、可选 `libsigrokdecode` 协议解码（`decode`）。

### 1.3 明确非目标（Out-of-Scope）
- 不提供任何图形界面（Qt Widgets / QML / Web UI）或波形绘图渲染。
- 首版不承诺兼容 DL16 以外的其他正点原子型号（但架构需预留 `device_profile` 扩展点）。
- 不在 `stdout` 中输出原始采样点流，避免撑爆 AI Agent 上下文窗口。
- 不内置 MCP Server 协议栈（CLI 本身通过标准 `stdin/stdout/exit code` 被 Agent 直接调度，后续可独立套壳）。

---

## 2. 法律与许可证审计约束（GPL-3.0 合规）

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-LIC-01` | `MUST` | 由于上游 `alientek-openedv/atk-logic` 采用 **GPL-3.0** 协议，若 `atk-cli` 直接衍生、翻译或复用其源码逻辑（及可选的 `libsigrokdecode`），本子工程的许可证 `MUST` 保持 GPL-3.0 兼容，并在 `cli/LICENSE` 中保留原始版权声明。 |
| `REQ-LIC-02` | `MUST` | 若采用第三方头文件库（如 `CLI11` BSD-3、`nlohmann/json` MIT），`MUST` 在 `cli/THIRD_PARTY_NOTICES.md` 中列明版本号与许可证。 |
| `REQ-LIC-03` | `MUST` | 若需要加载正点原子私有 FPGA Bitstream 或固件二进制文件，`MUST NOT` 在未核验分发许可的情况下将其硬编码并公开发布至非授权仓库；应支持通过 `--firmware-dir` 或环境变量外部加载并校验 SHA-256。 |

---

## 3. 架构分层与依赖边界约束

### 3.1 目录拓扑（与原 Qt 工程物理隔离）
```text
atk-logic/
├── docs/
│   └── DL16_PROTOCOL.md          # Phase 0 产出：协议真值文档（含源码行号溯源）
└── cli/                          # 独立 CMake 工程根目录
    ├── CMakeLists.txt
    ├── LICENSE
    ├── THIRD_PARTY_NOTICES.md
    ├── src/
    │   ├── proto/                # [L1] 纯协议编解码与 RLE 解压（零 OS/USB 依赖）
    │   ├── hal/                  # [L2] libusb-1.0 跨平台抽象、异步池、复位与清理
    │   ├── capture/              # [L3] Buffer/Stream 采集状态机与超时控制
    │   ├── storage/              # [L4] .bin + .meta.json 持久化与 VCD 导出
    │   ├── analyze/              # [L5] 纯 C++ 边沿统计、局部钻取、可选 SRD 桥接
    │   └── main.cpp              # [L6] CLI11 参数解析、JSON 渲染、退出码映射
    └── tests/
        ├── unit/                 # 离线协议与统计单元测试（无硬件可跑）
        └── hil/                  # DL16 真机 PWM 环回自动化验收脚本
```

### 3.2 依赖与可移植性审计条款

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-ARCH-01` | `MUST NOT` | `cli/` 下任何源文件与 `CMakeLists.txt` `MUST NOT` 链接或包含任何 Qt 模块（包括 `QtCore`、`QObject`、`QByteArray`、`QThread`）。 |
| `REQ-ARCH-02` | `MUST` | 语言标准 `MUST` 为 C++17（`-std=c++17` / `/std:c++17`）。线程、同步、计时与文件路径 `MUST` 仅使用 C++17 标准库（`<thread>`、`<atomic>`、`<chrono>`、`<filesystem>`）。 |
| `REQ-ARCH-03` | `MUST NOT` | 业务代码 `MUST NOT` 直接调用 POSIX 专属 API（如 `<unistd.h>`、`epoll`、`pthread`）或 Win32 专属 API；如信号处理（`SIGINT`）确需平台差异，`MUST` 封装在 `src/hal/signal_guard.*` 单一文件内。 |
| `REQ-ARCH-04` | `MUST` | `src/proto/` 层 `MUST` 为纯内存计算模块，不依赖 `libusb-1.0` 及任何文件系统/网络接口，确保 100% 可离线单元测试。 |
| `REQ-ARCH-05` | `MUST` | `libsigrokdecode` `MUST` 作为可选编译开关 `-DENABLE_SRD=OFF`（默认关闭），确保无 Python/GLib 环境时仍可编译单文件核心二进制。 |
| `REQ-ARCH-06` | `MUST` | 编译器告警策略：GCC/Clang `MUST` 开启 `-Wall -Wextra -Wpedantic`，MSVC `MUST` 开启 `/W4 /utf-8`，CI/验收构建 `MUST` 达到零告警。 |

---

## 4. 协议提取与真值溯源规范（Phase 0 审计红线）

AI Agent 在逆向或剥离硬件协议时，最严重风险是**凭记忆编造 VID/PID、寄存器偏移或 DAC 换算常数**。以下条款为硬性审计红线：

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-PROTO-01` | `MUST` | `docs/DL16_PROTOCOL.md` 中每一个常量（VID/PID、Interface、Endpoint 地址、Command Opcode、寄存器位域、DAC 公式、采样率编码表、RLE 控制位）`MUST` 附带上游源码精确引用（格式：`pv/usb/xxx.cpp:L123-L145`）或 `usbmon` 抓包帧号引用。 |
| `REQ-PROTO-02` | `MUST NOT` | 禁止出现无溯源的“猜测值”或 `TODO` 占位魔数进入 `src/proto/`；若某字段在 2024 年开源代码中与实测固件不符，`MUST` 在文档中标记 `[VERIFIED_BY_USBMON]` 并附上对比差异。 |
| `REQ-PROTO-03` | `MUST` | 必须明确定义并记录：DL16 输入阈值电压 $V_{\text{th}}$ 与下发 DAC 原始值之间的映射公式、有效范围与步进精度，并在单测中覆盖最小/典型（1.65 V、1.8 V、3.3 V）/最大值。 |
| `REQ-PROTO-04` | `MUST` | RLE 解压模块 `MUST` 实施严格边界校验：按目标采集深度 `target_samples` 精确截断尾部残余数据，且防止畸形 RLE 包导致越界写入或内存放大攻击（设置输出上限保护）。 |
| `REQ-PROTO-05` | `MUST` | 必须明确记录触发点在回传缓冲区中的精确索引计算公式（含预触发比例换算与硬件对齐颗粒度），保证 `trigger_sample_index` 与 `inspect` 相对时间零点一致。 |

---

## 5. CLI 命令契约与 JSON Schema 规范

### 5.1 全局 I/O 与退出码契约

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-CLI-01` | `MUST` | 当传入 `--json` 时，`stdout` `MUST` 仅输出单个合法的 UTF-8 JSON 对象；所有诊断日志、进度信息、libusb 警告 `MUST` 仅输出到 `stderr`。 |
| `REQ-CLI-02` | `MUST` | 所有 JSON 响应 `MUST` 包含顶层字段 `schema_version`（固定 `"1.0"`）、`ok`（布尔值）与 `command`（字符串）。失败时 `MUST` 包含 `error: { code, message, retryable, hint }`。 |
| `REQ-CLI-03` | `MUST` | 所有子命令 `MUST` 严格遵守下表定义的进程退出码（Exit Code），禁止把触发超时或参数错误统一返回 `1`。 |

#### 标准进程退出码表
| 退出码 | 常量名 | 语义说明 | Agent 标准恢复动作 |
| :---: | :--- | :--- | :--- |
| `0` | `EXIT_OK` | 命令成功执行（采集命令表示触发命中且数据落盘完整） | 继续下一步分析 |
| `2` | `EXIT_INVALID_ARGS` | 参数非法、通道越界、采样率与通道数不兼容、触发语法错误 | 修正命令参数后重试 |
| `3` | `EXIT_NO_DEVICE` | 未发现 DL16 设备、设备被其他进程占用或无 USB 访问权限 | 检查连线/udev 权限/关闭 GUI 上位机 |
| `4` | `EXIT_TRIGGER_TIMEOUT` | 等待硬件触发超过 `--timeout-ms`（设备已完成安全中止与清理） | 检查目标板激励或改用 `--trigger none` 排查电平 |
| `5` | `EXIT_USB_IO_ERROR` | USB 传输中断、Stall、Bulk 读取失败或 Stream 缓冲区溢出 | 执行 `atk-cli reset --json` 后最多重试 1 次 |
| `6` | `EXIT_INTERNAL_ERROR` | 文件写入失败、解码器加载失败、未预期内部异常 | 上报错误并停止自动重试 |

### 5.2 子命令清单与参数定义

#### 1. `atk-cli list [--json]`
枚举当前主机连接的兼容设备（返回 Bus/Address、VID/PID、序列号、固件版本、权限可读状态）。

#### 2. `atk-cli reset [--serial <sn>] [--json]`
向目标设备下发硬件停止/中止指令，执行 `libusb_clear_halt`、排空 Bulk IN 残留数据，必要时调用 `libusb_reset_device` 重建 USB 句柄。

#### 3. `atk-cli pwm --ch <0|1> --freq <hz> --duty <pct> (--enable | --disable) [--serial <sn>] [--json]`
- `--ch`：`0` 或 `1`。
- `--freq`：支持带单位简写（如 `1k`、`100k`、`10M`）或整数 Hz，需校验 DL16 硬件合法范围（1 Hz 至 20 MHz）。
- `--duty`：浮点百分比（如 `50`、`30.5`），按硬件分辨率量化并在 JSON 中回显实际生效值（`actual_freq_hz`、`actual_duty_pct`）。

#### 4. `atk-cli capture [options] --out <path> --json`
核心采集命令，支持以下参数：
- `--mode <buffer|stream>`：默认 `buffer`（Phase 2 必选；`stream` 于 Phase 3 启用）。
- `--rate <hz>`：采样率，支持 `k`/`M` 后缀（如 `20M`、`250M`）。
- `--samples <n>`：采集总点数，支持 `k`/`M` 后缀（如 `1M`、`10M`）。
- `--channels <list>`：逗号或区间列表（如 `0,1,2,3` 或 `0-7`），范围 `0..15`。
- `--threshold <volts>`：逻辑判断阈值电压（单位 V，如 `1.65`）。
- `--trigger <expr>`：触发表达式，支持：
  - `none`（立即无触发采集）
  - 单通道或多通道组合：`<ch>:<cond>[,<ch>:<cond>...]`，其中 `<cond>` $\in$ `{rising, falling, either, high, low}`。
  - 若硬件不支持某组合（如多边沿同时触发），`MUST` 在下发硬件前拦截并返回退出码 `2`。
- `--pre-trigger <pct>`：预触发比例（`0` 到 `90`，默认 `10`）。
- `--rle / --no-rle`：硬件 RLE 压缩开关（默认根据模式选择最稳策略，在 `DL16_PROTOCOL.md` 中固化）。
- `--timeout-ms <ms>`：等待触发硬超时毫秒数（默认 `5000`，`MUST` 大于 `0`；禁止无限阻塞）。
- `--max-bytes <n>`：磁盘与内存保护上限（默认 `268435456`，即 256 MiB）。
- `--out <file>`：输出原始采样文件路径（同时自动生成同名前缀 `<file>.meta.json`）。

#### 5. `atk-cli stats --in <file> [--channels <list>] [--json]`
离线读取已落盘的 `.bin` + `.meta.json`，输出各通道跳变沿数、空闲电平、中位频率、最小/最大高/低电平脉宽、占空比与毛刺计数。

#### 6. `atk-cli inspect --in <file> --channels <list> --from-us <t0> --to-us <t1> [--edges-only] [--limit <n>] [--json]`
按相对触发点时间窗口（单位微秒，$\mu\text{s}$，支持负值表示预触发区域）提取边沿事件列表，默认 `--limit 200`，并在 JSON 中标明 `truncated: true|false` 与 `total_edges_in_window`，彻底防止响应体积失控。

#### 7. `atk-cli decode --in <file> --pd <name:pin=ch,...> [--stack <pd2>] [--from-us <t0>] [--to-us <t1>] [--limit <n>] [--json]`
*(Phase 3，需 `-DENABLE_SRD=ON`)* 调用 `libsigrokdecode` 进行协议解码，输出结构化注解事件列表（含起止时间、协议名、注解类型、解码文本）。

### 5.3 核心 JSON Schema 示例（Schema v1.0）

#### `capture` 成功返回示例
```json
{
  "schema_version": "1.0",
  "ok": true,
  "command": "capture",
  "device": {
    "model": "ATK-DL16",
    "serial": "DL16-XXXX",
    "firmware": "1.x.x"
  },
  "config": {
    "mode": "buffer",
    "sample_rate_hz": 20000000,
    "requested_samples": 1000000,
    "channels": [0, 1],
    "threshold_v": 1.65,
    "trigger": "0:rising,1:high",
    "pre_trigger_pct": 10,
    "rle_enabled": true
  },
  "result": {
    "triggered": true,
    "trigger_sample_index": 100000,
    "captured_samples": 1000000,
    "overflow": false,
    "elapsed_ms": 142,
    "output_bin": "/tmp/cap_01.bin",
    "output_meta": "/tmp/cap_01.bin.meta.json"
  },
  "summary": {
    "0": {
      "edges": 10000,
      "idle_level": 0,
      "freq_hz_median": 100000.0,
      "duty_pct_median": 30.0,
      "min_high_ns": 2950,
      "min_low_ns": 6950
    },
    "1": {
      "edges": 0,
      "idle_level": 1,
      "freq_hz_median": null,
      "duty_pct_median": 100.0,
      "min_high_ns": null,
      "min_low_ns": null
    }
  }
}
```

#### 失败返回示例（以触发超时为例，Exit Code = `4`）
```json
{
  "schema_version": "1.0",
  "ok": false,
  "command": "capture",
  "error": {
    "code": "TRIGGER_TIMEOUT",
    "message": "Hardware trigger did not fire within 1500 ms; acquisition aborted and USB endpoints flushed.",
    "retryable": true,
    "hint": "Verify target signal activity or run with --trigger none to inspect idle levels."
  }
}
```

---

## 6. 落盘数据格式规范（`.bin` + `.meta.json`）

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-STOR-01` | `MUST` | 原始采样落盘文件 `<out>.bin` `MUST` 采用统一的打包位图格式：固定 `uint16_t` 小端（Little-Endian）每采样点 2 字节（Bit 0 对应 CH0，...，Bit 15 对应 CH15；未启用通道位恒置 0），使 `stats`、`inspect`、`decode` 与外部 Python/C 脚本均无需关心底层硬件通道打包差异。 |
| `REQ-STOR-02` | `MUST` | 元数据文件 `<out>.bin.meta.json` `MUST` 完整记录 `format: "u16_le_bitmask"`、`sample_rate_hz`、`captured_samples`、`trigger_sample_index`、`enabled_channels`、`threshold_v`、`timestamp_utc` 与 `bin_sha256` 校验和。 |
| `REQ-STOR-03` | `MUST` | 写入文件 `MUST` 采用原子替换或写完后显式 `flush` 校验字节数，确保断电或中止时不会留下被误判为完整的半截采集文件。 |

---

## 7. 采集状态机、USB 健壮性与安全清理规范

### 7.1 Buffer 模式状态机
```text
[IDLE]
  │ open() + claim_interface() + init_handshake()
  ▼
[CONFIGURED] ──(参数非法)──► [EXIT_INVALID_ARGS (2)]
  │ write_config() + arm_trigger()
  ▼
[ARMED_WAIT_TRIGGER]
  ├──(触发命中)────────► [READOUT_BUFFER] ──(解压+校验+落盘)──► [STOP_CLEANUP] ──► [EXIT_OK (0)]
  ├──(超过 timeout-ms)─► [ABORT_AND_FLUSH] ────────────────────────────────────► [EXIT_TRIGGER_TIMEOUT (4)]
  ├──(收到 SIGINT)─────► [ABORT_AND_FLUSH] ────────────────────────────────────► [EXIT_USB_IO_ERROR (5)]
  └──(USB I/O 异常)────► [ABORT_AND_FLUSH] ────────────────────────────────────► [EXIT_USB_IO_ERROR (5)]
```

### 7.2 HAL 与异常自愈审计条款

| 需求编号 | 级别 | 审计条款 |
| :--- | :--- | :--- |
| `REQ-HAL-01` | `MUST` | 任何路径退出前（包含正常完成、触发超时、`SIGINT`、USB 报错），`MUST` 通过 RAII 析构器执行 `ABORT_AND_FLUSH`：下发硬件停止命令 → 取消全部在途异步传输 → 短超时（如 100 ms）循环读空 Bulk IN 管道 → 释放 Interface 与关闭句柄。 |
| `REQ-HAL-02` | `MUST` | 触发超时后，紧接着执行的下一次 `atk-cli capture` `MUST` 能在**不重新插拔 USB 线、不调用 `reset`** 的前提下 100% 正常工作。 |
| `REQ-HAL-03` | `MUST` | Stream 模式（Phase 3）`MUST` 采用异步 `libusb_transfer` 传输池（至少 16 个并发提交的 transfer + 独立事件轮询线程 `libusb_handle_events_timeout_completed`），严禁使用同步 `libusb_bulk_transfer` 死循环读取高采样率流。 |
| `REQ-HAL-04` | `MUST` | 任何单次 USB Control/Bulk 操作 `MUST` 设置显式超时（严禁传 `timeout = 0` 无限等待），防止硬件固件死锁拖死 AI Agent 进程。 |
| `REQ-HAL-05` | `MUST` | Linux 打包需随仓提供标准 udev 规则模板 `cli/packaging/99-atk-dl16.rules`；Windows 需在 README 明确 WinUSB 驱动绑定核验步骤。 |

---

## 8. 分阶段交付与审计验收矩阵（Gate Criteria）

每阶段完成时，审计人（或自动化检查）必须逐项勾核通过，**禁止跨阶段跳过验收**。

### Gate 0：协议考古审计（仅文档，不改原代码）
- [ ] `docs/DL16_PROTOCOL.md` 已提交，所有常量与帧结构均带精确的源码文件路径与行号。
- [ ] 明确列出 DL16 的 VID/PID、Endpoint、Buffer/Stream 切换字、DAC 公式、PWM 寄存器、RLE 格式与 Abort 序列。
- [ ] 提供 Linux `udev` 规则模板并经 `lsusb` 验证设备可识别。

### Gate 1：离线协议与统计单测（无硬件依赖）
- [ ] `cmake -S cli -B cli/build && cmake --build cli/build` 零错误、零警告。
- [ ] `ctest --test-dir cli/build --output-on-failure` 100% 通过。
- [ ] 单测覆盖：全 16 通道打包、阈值 DAC 边界值、组合触发合法/非法校验、RLE 正常解压 + 截断 + 畸形包防御、纯 C++ 频率/占空比/脉宽统计精度。
- [ ] 静态检查确认 `cli/` 目录零 Qt 头文件、零 POSIX 独占头文件泄漏。

### Gate 2：DL16 真机 Buffer 模式 HIL 闭环验收
**硬件夹具条件**：物理杜邦线短接 `PWM0 -> CH0`、`PWM1 -> CH1`，共地连接稳定。

| 用例编号 | 自动化测试命令 / 场景 | 量化通过标准（Pass Criteria） |
| :--- | :--- | :--- |
| `HIL-01` | `atk-cli list --json` | 退出码 `0`，`ok == true`，准确返回 DL16 型号与序列号 |
| `HIL-02` | `PWM0=100kHz, 30%`，`capture --mode buffer --rate 20M --samples 1M --channels 0 --trigger "0:rising" --pre-trigger 10` | 退出码 `0`；`triggered == true`；实测中位频率相对误差 $\le 1\%$；实测占空比绝对误差 $\le 2\%$；`trigger_sample_index` 位于预期预触发位置 $\pm 1\%$ 范围内 |
| `HIL-03` | `PWM0=50kHz, 50%` 且 `PWM1=1kHz, 50%`，组合触发 `--trigger "0:falling,1:high"` | 退出码 `0`；检查 `inspect --from-us -20 --to-us 20` 确认触发点 $t=0$ 处 CH0 为下降沿且 CH1 电平为 `1` |
| `HIL-04` | 关闭 `PWM0`，执行 `--trigger "0:rising" --timeout-ms 1500` | 退出码严格为 `4`；总耗时在 `1500 ms` 至 `2500 ms` 之间（不提前退出也不卡死）；JSON 错误码为 `TRIGGER_TIMEOUT` |
| `HIL-05` | 紧接 `HIL-04`（不插拔 USB、不执行 `reset`），重开 `PWM0=10kHz, 50%` 再次触发采集 | 连续重复 `HIL-04 -> HIL-05` **5 轮**，全部退出码 `0` 且首帧无错位/脏数据 |
| `HIL-06` | 高速档位验证：`PWM0=10MHz, 50%`，`--rate 250M --samples 2M` | 退出码 `0`；实测频率误差 $\le 1\%$，占空比误差 $\le 5\%$ |
| `HIL-07` | 非法参数拦截：如通道 `16`、负采样率、硬件不支持的触发组合 | 退出码严格为 `2`；不下发任何 USB 控制帧 |

### Gate 3：Stream 模式、局部钻取与跨平台交付
- [ ] Stream 模式连续采集 3 通道 @ 50 MHz 持续 1 秒无 USB 丢包与内存泄漏（Valgrind / ASan 零报错）。
- [ ] `atk-cli inspect` 与 `atk-cli stats` 离线测试全绿，且 JSON 体积受 `--limit` 严格约束。
- [ ] 开启 `-DENABLE_SRD=ON` 时，能对真实抓取的 UART/I2C/SPI 样本正确输出解码 JSON。
- [ ] Windows 平台（MSVC 或 MinGW-w64）编译产物 `atk-cli.exe` 通过 `HIL-01` ~ `HIL-05` 验证。

---

## 9. 代码审查与审计签核表（Audit Sign-Off Checklist）

供人工评审或独立审计 Agent 在合并代码前逐项打勾：

| 审计维度 | 检查项 | 结果（Pass / Fail） | 审计备注 |
| :--- | :--- | :---: | :--- |
| **协议真实性** | 所有寄存器/常量均能在 `DL16_PROTOCOL.md` 找到源码行号或 pcap 依据？ | `[ ]` | |
| **依赖纯净度** | `ldd atk-cli`（Linux）或 `dumpbin /dependents`（Win）确认无 Qt 依赖？ | `[ ]` | |
| **输出契约** | `--json` 模式下是否存在调试 `printf`/`std::cout` 污染 `stdout`？ | `[ ]` | |
| **内存与边界** | RLE 解压与 `--max-bytes` 是否对恶意/损坏数据包做溢出防护？ | `[ ]` | |
| **超时与清理** | 触发超时和 `Ctrl+C` 是否保证执行了硬件 Abort 与 Bulk IN 排空？ | `[ ]` | |
| **HIL 回归** | `HIL-01` 至 `HIL-07` 自动化脚本是否在真实 DL16 上全绿？ | `[ ]` | |
| **许可证合规** | `LICENSE` 与 `THIRD_PARTY_NOTICES.md` 是否符合 GPL-3.0 要求？ | `[ ]` | |

---

## 10. 供 Codex / Claude Code 使用的执行约束声明

将本文件保存为 `docs/SPEC.md` 后，可按如下方式指导 AI Coding Agent 执行开发：
1. **阶段锁定**：每次会话仅授权执行一个 Gate（Gate 0 → Gate 1 → Gate 2 → Gate 3），未通过当前 Gate 全部检查项前不得进入下一阶段。
2. **只读优先**：Gate 0 期间禁止修改仓库内任何 `.cpp/.h/.pro` 文件。
3. **证据驱动**：提交阶段交付时，Agent 必须附带实际运行的编译日志、`ctest` 输出或 `HIL-01 ~ HIL-07` 实测 JSON 摘要，不得以口头声明替代运行证据。