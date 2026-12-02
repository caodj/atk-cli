# atk-cli AI Agent 速查手册

面向 AI Agent 的 **ALIENTEK ATK-DL16** 无头逻辑分析仪速查文档。仅阅读本文即可完成安装、权限配置、接线、采集、分析、导出、协议解码与退出码恢复。所有示例默认 `atk-cli` 已在 `PATH` 中，且均使用 `--json`（`stdout` 仅输出单行 JSON 对象，日志写 `stderr`，SPEC `REQ-CLI-01`）。

> 契约依据：`docs/SPEC.md`（简称 `SPEC`）与 `docs/DL16_PROTOCOL.md`（简称 `DL16_PROTOCOL`；第 4 节冲突时以 `DL16_PROTOCOL` 为准）。

---

## 1. 构建与安装到 PATH

环境要求：Linux x86_64 / arm64（v1 不支持 Windows，SPEC §1.3）、Clang 19+ 或 GCC 13+（C++23）、CMake 3.25+、Ninja、`libusb-1.0 >= 1.0.16`（唯一运行期外部依赖，SPEC `REQ-ARCH-03`、§9，`README.md`）；协议解码需额外安装 `sigrok-cli`。

在仓库根目录构建 `release` 并安装到 `$PREFIX/bin`（退出码 `0`，输出 `atk-cli <version>`）：

<!-- qr:install id=inst_build_install exit=0 expect="atk-cli " -->
```bash
cmake --preset release
cmake --build --preset release --target atk-cli
PREFIX="${PREFIX:-$HOME/.local}"
cmake --install build/release --prefix "$PREFIX"
export PATH="$PREFIX/bin:$PATH"
atk-cli --version
```

验证安装后执行 `atk-cli --help` 也应返回退出码 `0`。

---

## 2. Linux 设备访问（udev）

规则文件 `packaging/70-atk-dl16.rules` 匹配 `1a86:ffcc` 并打上 `TAG+="uaccess"`（文件编号必须 `< 73`，否则晚于 systemd `73-seat-late.rules` 导致权限不生效，SPEC `REQ-HAL-05`）。安装并热重载（退出码 `0`，无需重插）：

<!-- qr:udev id=udev_install exit=0 -->
```bash
sudo install -m 0644 packaging/70-atk-dl16.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=1a86
```

- 无本地桌面会话（SSH / CI / headless）时，`uaccess` 不会自动赋权，请按 `packaging/70-atk-dl16.rules` 注释在本地改用 `GROUP="<your-group>", MODE="0660"`。
- 运行 `atk-cli` 前必须关闭官方 ATK-Logic 上位机（同一时刻仅允许单进程独占设备，SPEC `REQ-HAL-06`）。

---

## 3. 接线与逻辑阈值

- **共地必需**：被测板 `GND` 必须与 DL16 `GND` 直连，否则逻辑电平漂移导致采样错误；数字采样通道为 `CH0`–`CH15`，板载 2 路方波输出为 `PWM0`、`PWM1`（SPEC §5.2 第 3/4 项、§8）。
- **阈值范围与取整**：`--threshold <V>` 范围为 `−5.0..5.0 V`，步进 `0.1 V`，采用**远离 0 取整**（如 `1.65` → `1.7 V`，`−0.25` → `−0.3 V`），实际值回显在 `config.actual_threshold_v`（SPEC `REQ-PROTO-03`、§5.2 第 4 项，`DL16_PROTOCOL` §7.1、§12.6）。
- **3.3 V 逻辑**：省略 `--threshold` 即采用默认 **`1.6 V`**，已在真机对 3.3 V CMOS 信号验证频率/占空比零误差（SPEC §5.2 第 4 项，`DL16_PROTOCOL` §12.5）。一般原则是将阈值设在被测信号高低电平之间（3.3 V 信号用默认 `1.6 V` 或 `≤ 3.3 V`，`DL16_PROTOCOL` §12.6）。
- **比较器实测边界**：`DL16_PROTOCOL` §12.6 实测表明，负阈值按编码基准生效（`−1.0`/`−5.0 V` 下 3.3 V 信号恒高）；正阈值 `1.1..5.0 V` 对 3.3 V 信号行为完全相同（正侧数字基准不随码值跟踪，不要指望把阈值调到 `5.0 V` 使 3.3 V 信号变为恒低）。
- **5 V 逻辑（未经真机验证）**：本仓库没有 5 V 目标板真机验证记录，也没有输入耐压规格出处——**切勿假定输入口耐受 5 V**，接入前必须自行核对硬件手册耐压；若确认硬件兼容，可按 `DL16_PROTOCOL` §12.6 一般原则在高低电平之间选值（例如约 `2.5 V`，**未经真机验证**）。

---

## 4. 设备枚举与选择（`--device` 与 `AMBIGUOUS_DEVICE`）

枚举已连接的 DL16（退出码 `0`，即使无设备或 `accessible: false` 仍退出 `0`；关键字段 `devices[].usb_path`、`devices[].accessible`、`devices[].model`，SPEC §5.2 第 1 项）：

<!-- qr:device id=dev_list exit=0 expect="\"ok\":true" expect="\"usb_path\"" expect="\"accessible\":true" -->
```bash
atk-cli list --json
```

设备选择规则（SPEC §5.2 第 0 项，`DL16_PROTOCOL` §1）：
- 仅连接 1 台设备时可省略 `--device`。
- 连接多台设备且未传 `--device` 时，返回退出码 `2`、`error.code == "AMBIGUOUS_DEVICE"`，`error.hint` 列出所有候选 `usb_path`。
- 始终使用物理端口路径 `devices[].usb_path`（如 `"1-2"`，插拔同一物理口不变）传给 `--device <usb-path>`；**不得**使用 `usb_serial`（实测恒为固定串 `"ATK22"`）。指定不存在的路径时退出码 `3`（`NO_DEVICE`）。

编程化读取 `usb_path` 并显式传 `--device`（退出码 `0`，输出 `"ok":true` 与 `"enabled":false`）：

<!-- qr:device id=dev_select exit=0 expect="\"ok\":true" expect="\"enabled\":false" -->
```bash
DEV="$(atk-cli list --json | python3 -c "import json,sys; print(json.load(sys.stdin)['devices'][0]['usb_path'])")"
atk-cli pwm --ch 0 --disable --device "$DEV" --json
```

指定不存在的端口路径时返回退出码 `3`、`NO_DEVICE`，并在 `error.hint` 列出可用路径（`available usb paths`）：

<!-- qr:device id=dev_err_no_device exit=3 expect="\"ok\":false" expect="NO_DEVICE" expect="available usb paths" -->
```bash
atk-cli pwm --ch 0 --disable --device 9-9 --json
```

---

## 5. 子命令速查

全部 7 个子命令均支持 `--json` 与 `--log-level <error|warn|info|debug>`（默认 `warn`，SPEC `REQ-CLI-01`、§5.2）：

| 子命令 | 用途 | 核心参数 | 出处 |
| :--- | :--- | :--- | :--- |
| `list` | 枚举设备与可用性 | `[--json]` | SPEC §5.2.1 |
| `reset` | 停采、关两路 PWM、FPGA 休眠、排空 IN | `[--device <path>] [--usb-reset]` | SPEC §5.2.2 |
| `pwm` | 控制板载 PWM0/PWM1 方波输出 | `--ch <0\|1> (--freq <f> --duty <pct> --enable \| --disable)` | SPEC §5.2.3 |
| `capture` | 采集数字通道落盘 `.bin` + `.bin.meta.json` | `--out <bin> --rate <hz> (--samples <n> \| --duration <t>)` | SPEC §5.2.4 |
| `stats` | 计算通道边沿、频率、占空比、脉宽、周期、毛刺 | `--in <bin> [--channels <list>] [--glitch-max-samples <n>]` | SPEC §5.2.5 |
| `inspect` | 钻取相对触发时间窗内的全部跳变沿 | `--in <bin> --from <t> --to <t> [--channels <list>] [--limit <n>]` | SPEC §5.2.6 |
| `export` | 导出 VCD 或 sigrok `.sr` 供 `sigrok-cli` 解码 | `--in <bin> --format vcd\|sr --out <path> [--channels] [--from/--to]` | SPEC §5.2.7 |

单位语法（SPEC `REQ-CLI-04`）：`--rate` / `--samples` / `--freq` / `--limit` / `--glitch-max-samples` 支持十进制 SI 后缀 `k` / `M` / `G`（如 `2.5M`）；`--max-bytes` 另支持二进制 `KiB` / `MiB` / `GiB`；`--duration` / `--from` / `--to` 使用 `ns` / `us` / `ms` / `s`（`--duration` 须能被采样周期 `1e9/rate` 整除）。

### `capture`（Buffer 硬件触发 + `--summary`）

下例先在夹具上按第 9 节方法启用并回环核对 PWM0（100 kHz / 50%，不一致则重写最多 3 次，规避器件 PWM 周期/无输出偶发异常），再以 CH0 上升沿硬件触发采集 1M 点（预触发 10%）。期望退出码 `0`，关键输出包含 `"triggered":true`、`"trigger_sample_index":100000`、`"trigger_source":"hardware"` 与 `"period_ns"`（SPEC §5.2.4、§5.3）：

<!-- qr:device id=dev_cap_buffer exit=0 expect="\"ok\":true" expect="\"triggered\":true" expect="\"trigger_sample_index\":100000" expect="\"trigger_source\":\"hardware\"" expect="\"period_ns\"" -->
```bash
verified=0
for _ in 1 2 3; do
  atk-cli pwm --ch 0 --disable --json >/dev/null
  p="$(atk-cli pwm --ch 0 --freq 100k --duty 50 --enable --json)"
  c="$(atk-cli capture --out pwm_chk.bin --mode stream --rate 20M --samples 2M --channels 0 --summary --json)"
  if python3 -c 'import json,sys; w=json.loads(sys.argv[1])["pwm"]["actual_freq_hz"]; st=json.loads(sys.argv[2])["summary"]["0"]; g=st["freq_hz_median"]; sys.exit(0 if g is not None and st["period_ns"] is not None and abs(g-w)<=w*0.01 else 1)' "$p" "$c"; then
    verified=1; break
  fi
done
test "$verified" -eq 1
atk-cli capture --out buf.bin --mode buffer --rate 20M --samples 1M \
  --channels 0 --trigger 0:rising --pre-trigger 10 --summary --json
```

### `capture`（Stream 连续采集）

Stream 模式仅支持无触发、无 RLE、无 `--pre-trigger`，必须指定有限 `--samples` 或 `--duration`（SPEC §5.2.4、§7.2）。期望退出码 `0`，关键输出 `"captured_samples":2000000`、`"overflow":false`、`"triggered":false`：

<!-- qr:device id=dev_cap_stream exit=0 expect="\"ok\":true" expect="\"captured_samples\":2000000" expect="\"overflow\":false" expect="\"triggered\":false" -->
```bash
atk-cli capture --out stream.bin --mode stream --rate 20M --samples 2M \
  --channels 0,1 --json
```

### `capture`（触发超时示例）

关闭激励后等待 CH0 上升沿超时，期望退出码 `4`，输出 `"ok":false`、`TRIGGER_TIMEOUT`、`"retryable":true`。超时后设备已安全清理，**紧接下一次 `capture` 无需插拔或 `reset`**（SPEC §5.1、`REQ-HAL-02`）：

<!-- qr:device id=dev_trigger_timeout exit=4 expect="\"ok\":false" expect="TRIGGER_TIMEOUT" expect="\"retryable\":true" -->
```bash
atk-cli pwm --ch 0 --disable --json
atk-cli capture --out timeout.bin --rate 20M --samples 1M --channels 0 \
  --trigger 0:rising --timeout-ms 1500 --json
```

### `stats`（离线时序统计）

读取 `.bin` 及其伴随 `.bin.meta.json`（默认校验大小与 SHA-256；传 `--no-verify` 仅跳过 SHA-256，SPEC `REQ-STOR-04`）。期望退出码 `0`，关键输出 `"ok":true`、`freq_hz_median`、`period_ns`：

<!-- qr:offline id=off_stats exit=0 expect="\"ok\":true" expect="\"freq_hz_median\"" expect="\"period_ns\":{\"min\":10000,\"max\":10000}" -->
```bash
atk-cli stats --in cap.bin --channels 0,1 --json
```

### `inspect`（离线时间窗边沿钻取）

`--from` / `--to` 均相对 `trigger_sample_index`（`t=0`，可为负）；`--limit` 范围 `1..10000`（默认 `200`）。期望退出码 `0`，关键输出 `levels_at_t0`、`edges`、`"truncated":false`（SPEC §5.2.6）：

<!-- qr:offline id=off_inspect exit=0 expect="\"ok\":true" expect="\"levels_at_t0\"" expect="\"edges\"" expect="\"truncated\":false" -->
```bash
atk-cli inspect --in cap.bin --channels 0,1 --from -1us --to 2us --limit 20 --json
```

### `export`（离线导出 VCD / sigrok `.sr`）

导出保留原始通道编号 `D0`..`D15`（非连续子集不重排），输出路径回显在 `"output"` 字段；默认体积上限 `--max-bytes 256MiB`（SPEC §5.2.7）。期望退出码 `0`，关键输出 `"format":"vcd"`、`"output":"cap.vcd"`、`"format":"sr"`、`"output":"cap.sr"`：

<!-- qr:offline id=off_export exit=0 expect="\"format\":\"vcd\"" expect="\"output\":\"cap.vcd\"" expect="\"format\":\"sr\"" expect="\"output\":\"cap.sr\"" -->
```bash
atk-cli export --in cap.bin --format vcd --out cap.vcd --channels 0,1 --from -2us --to 2us --json
atk-cli export --in cap.bin --format sr --out cap.sr --channels 0,1 --from -2us --to 2us --json
```

### `reset`（复位设备并关闭 PWM）

停采、关两路 PWM、FPGA 休眠、排空 IN 并清 halt（加 `--usb-reset` 额外做 USB 设备级复位，SPEC §5.2.2）。期望退出码 `0`，输出 `"ok":true`、`"command":"reset"`：

<!-- qr:device id=dev_reset exit=0 expect="\"ok\":true" expect="\"command\":\"reset\"" -->
```bash
atk-cli reset --json
```

---

## 6. `--json` 关键字段参考

以下字段逐一核对自 CLI 实现与 SPEC §5.1–§5.3、§6、v1.7.1：

| 范围 | 关键字段路径 | 说明 |
| :--- | :--- | :--- |
| 顶层（通用） | `schema_version`、`ok`、`command` | `schema_version` 恒 `"1.0"`；`ok: false` 时存在 `error` |
| 错误对象 | `error.{code, message, retryable, hint}` | `retryable: true` 仅见于 `TRIGGER_TIMEOUT`/`USB_IO`/`STREAM_OVERFLOW`/`DEVICE_NACK` |
| `list` | `devices[].{usb_path, accessible, model, level, mcu_fw, fpga_fw, usb[, reason]}` | `level`: `0` 普通版 / `1` Plus；实测 `model` 为 `"DL16"`（`DL16_PROTOCOL` §12 V11） |
| `pwm` | `pwm.{ch, enabled[, freq_hz, actual_freq_hz, actual_duty_pct]}` | 仅 `--enable` 时包含后三项实际量化值 |
| `capture` | `config.actual_threshold_v`、`config.rle_enabled`、`result.{captured_samples, triggered, trigger_sample_index[, trigger_source], overflow, elapsed_ms, output_bin, output_meta}` | `trigger_source` 恒 `"hardware"` 且仅在 `--trigger != none` 时出现；传 `--summary` 时另含 `summary.<ch>` |
| `stats` / `capture --summary` | `channels.<ch>`（或 `summary.<ch>`）`.{edges, idle_level, freq_hz_median, duty_pct_median, high_ns, low_ns, period_ns, glitches}` | `high_ns`/`low_ns`/`period_ns` 为 `{"min": int, "max": int}` 或 `null`；同向沿 `< 2`（无完整周期）时 `freq_hz_median`/`duty_pct_median`/`period_ns` 为 `null` |
| `inspect` | `window.{from_ns, to_ns, from_sample, to_sample, empty}`、`levels_at_from`、`levels_at_t0`、`edges[].{t_ns, ch, dir}`、`total_edges_in_window`、`truncated` | `edges` 按 `(t_ns, ch)` 升序截取前 `--limit` 条；`truncated == true` 时需缩窗或增大 `--limit` |
| `export` | `format`、`output`、`bytes_written`、`exported_samples`、`sample_rate_hz`、`channels`、`window` | 导出文件路径键名为 **`output`** |
| `reset` | `device.usb_path`、`usb_reset` | `usb_reset` 为布尔值 |

---

## 7. 退出码与 `error.code` 恢复手册

按 SPEC §5.1 与 `src/cli/exit_code.hpp` 严格映射（退出码 `2` 表示参数非法，没有发出任何 USB 帧；其中 `AMBIGUOUS_DEVICE` 仅做 USB 设备枚举）：

| 退出码 | `error.code` | `retryable` | 语义 | Agent 恢复动作 |
| :---: | :--- | :---: | :--- | :--- |
| `0` | — | — | 成功 | 继续 |
| `2` | `INVALID_ARGS` | `false` | 参数语法/范围/互斥错误或 PWM 量化退化 | 依据 `error.message`/`hint` 修正参数后重试 |
| `2` | `UNSUPPORTED_RATE` | `false` | 采样率不在当前模式/通道数可用档位 | 从 `error.hint` 读取可用档位列表后重试 |
| `2` | `UNSUPPORTED_TRIGGER` | `false` | 触发组合非法（>1 边沿、未启用通道、Stream 带触发） | 改用 ≤1 个边沿 + 电平条件，且触发通道须在 `--channels` 内 |
| `2` | `EXCEEDS_MAX_BYTES` | `false` | 采集落盘/RAM 预算或导出体积超 `--max-bytes` | 减小 `--samples`/`--channels`/导出窗，或调大 `--max-bytes` |
| `2` | `AMBIGUOUS_DEVICE` | `false` | 多台 DL16 连接且未传 `--device` | 从 `error.hint` 或 `list --json` 取 `usb_path` 加 `--device` |
| `3` | `NO_DEVICE` | `false` | 未找到设备、设备在升级态（`0x62`）或 FPGA < 115 | 查 USB 连线与 `list --json`；若为升级态，停用 atk-cli 改用官方上位机恢复（SPEC `REQ-PROTO-07`） |
| `3` | `DEVICE_BUSY` | `false` | 设备被占用（`LIBUSB_ERROR_BUSY`） | 关闭官方 ATK-Logic GUI 或其他 `atk-cli` 进程 |
| `3` | `ACCESS_DENIED` | `false` | 无 USB 读写权限 | 按第 2 节安装 `70-atk-dl16.rules` 并执行 `udevadm trigger` |
| `3` | `UNKNOWN_MODEL` | `false` | 握手型号不含 `"DL16"` | 确认接入设备确为正点原子 ATK-DL16 |
| `4` | `TRIGGER_TIMEOUT` | `true` | 等待触发超时，已安全清理 | **无需插拔或 `reset`**（`REQ-HAL-02`）；查激励与 AND 条件、加长 `--timeout-ms`，或改 `--trigger none` 观测通道活动 |
| `5` | `USB_IO` | `true` | USB 传输错、读出超时、Stream 空窗 > 2 s | 执行 `atk-cli reset` 后最多重试 1 次 |
| `5` | `STREAM_OVERFLOW` | `true` | 设备上报硬件超容（`order=6`）或 RLE 超带宽 | 降低 `--rate`/减少 `--channels` 或改 `--mode buffer`；必要时 `reset` 后重试最多 1 次 |
| `5` | `DEVICE_NACK` | `true` | 设备拒绝 `0x12` 参数（应答 ≠ 3） | 核对深度/模式参数，`atk-cli reset` 后最多重试 1 次 |
| `6` | `IO_WRITE` | `false` | 落盘/导出写文件失败 | 查目录权限与磁盘空间，**停止自动重试** |
| `6` | `CORRUPT_INPUT` | `false` | 缺 `.bin`/`.meta.json`、长度不符或 SHA-256 校验失败 | 重新采集或核对配对文件，**停止自动重试** |
| `6` | `INTERNAL` | `false` | 内部错误 | 读 `stderr` 诊断信息，**停止自动重试** |
| `7` | `INTERRUPTED` | `false` | 收到 SIGINT / SIGTERM，已安全中止并清 `.tmp` | **不自动重试** |

典型离线错误验证（不访问设备）：

- 超出 Stream 带宽/档位上限 → 退出码 `2`，`UNSUPPORTED_RATE`，`hint` 列出可用档位：

<!-- qr:offline id=off_err_rate exit=2 expect="\"ok\":false" expect="UNSUPPORTED_RATE" expect="available rates" -->
```bash
atk-cli capture --out bad.bin --mode stream --rate 250M --samples 1M --channels 0-15 --json
```

- 双边沿触发被拦截 → 退出码 `2`，`UNSUPPORTED_TRIGGER`：

<!-- qr:offline id=off_err_trigger exit=2 expect="\"ok\":false" expect="UNSUPPORTED_TRIGGER" -->
```bash
atk-cli capture --out bad.bin --rate 20M --samples 1M --channels 0,1 --trigger 0:rising,1:falling --json
```

- 超过 `--max-bytes` 预算 → 退出码 `2`，`EXCEEDS_MAX_BYTES`：

<!-- qr:offline id=off_err_budget exit=2 expect="\"ok\":false" expect="EXCEEDS_MAX_BYTES" -->
```bash
atk-cli capture --out bad.bin --rate 20M --samples 1M --channels 0 --max-bytes 1MiB --json
```

- 缺失或损坏的输入文件 → 退出码 `6`，`CORRUPT_INPUT`，`"retryable":false`：

<!-- qr:offline id=off_err_corrupt exit=6 expect="\"ok\":false" expect="CORRUPT_INPUT" expect="\"retryable\":false" -->
```bash
atk-cli stats --in missing.bin --json
```

---

## 8. 能力上限与硬性约束

| 维度 | 上限 / 约束 | 出处 |
| :--- | :--- | :--- |
| 采样率档位（离散） | 共 12 档：`1M, 2M, 4M, 5M, 10M, 20M, 25M, 40M, 50M, 100M, 200M, 250M` Hz；无 `< 1 MHz` 档位；Buffer 最高 `250M`；Plus 专有 `500M`/`1G` 在 v1 一律退出 `2` | SPEC §4.6、`DL16_PROTOCOL` §7.4 |
| 通道数 | 16 通道（`0..15`，默认 `0-15`） | SPEC §5.2.4 |
| 最小采样数 | `samples >= 100`（`--samples` 与 `--duration` 必填其一且互斥） | SPEC §5.2.4 |
| Buffer 深度（不开 RLE） | 每通道 `samples <= 62.5M`（62,500,000，与通道数无关，硬件缓存按 16 通道均分）**且** `samples * 通道数 <= 1e9` | SPEC §5.2.4、`DL16_PROTOCOL` §7.5、§12 |
| Buffer 深度（开 RLE） | `samples * 通道数 <= 1e10`；`--rle auto` 超出任一非 RLE 上限时自动开启；DL16 Plus 在 v1 按同上限校验 | SPEC §5.2.4、`DL16_PROTOCOL` §7.5 |
| Stream 约束 | 采样率 `<= 100M` **且** `rate * 通道数 <= 320,000,000`（如 16 ch 最高 20M，3 ch 最高 100M）；不支持 RLE（`--rle on` 退出 `2`）；仅支持 `--trigger none`；禁传 `--pre-trigger`；必须设有限长度 | SPEC §4.6、§5.2.4、§7.2、`DL16_PROTOCOL` §7.4、§12.3 |
| 触发组合 | 条件 `{rising, falling, either, high, low}`，多条件为 **AND**；最多 **1 个边沿条件** + 任意个电平条件；同通道不可重复；所有触发通道须在 `--channels` 内；`--pre-trigger` 为 `1..90`（默认 `10`） | SPEC §4.5、§5.2.4、`DL16_PROTOCOL` §7.3、§12.1 |
| PWM 输出 | 2 路（`0`/`1`），200 MHz 时钟；频率 `1 Hz..20 MHz`，占空比 `1.0..99.0%`；量化后 `high == 0` 或 `high >= period`（如 20 MHz 下占空比步进 10%）退出 `2`；**只能输出连续周期方波**（不能发单脉冲、任意波形或串行协议）；进程退出后持续输出，须显式 `--disable` 或 `reset` 关闭 | SPEC §4.7、§5.2.3、`DL16_PROTOCOL` §9、§12 V7 |
| 内存/落盘预算 | `--max-bytes` 默认 `256MiB`，同时约束 `capture` 的落盘大小（`samples * 2`）与采集 RAM 预算，及 `export` 输出大小 | SPEC `REQ-ARCH-06`、§5.2.4/7 |

- **勿用隐藏研究选项**：`capture` 存在不在 `--help` 中的 HIL/研究隐藏选项（Stream 带宽超订阅与主机停读注入，SPEC §5.2.4、§7.2），行为未经官方固件验收，**常规采集严禁使用**。
- **协议安全红线**：`atk-cli` 永不发送 Bootloader / 固件升级 / MCU 重启指令（SPEC `REQ-PROTO-07`）。

---

## 9. 已知器件风险：PWM 周期偶发异常与回环自检

- **现象**：经过多次配置或 USB 会话后，DL16 的 PWM `period` 寄存器偶发变短而 `high` 脉宽仍精确，或偶发无输出：实测过 `100 kHz` 漂至 `114.9 kHz`（`DL16_PROTOCOL` §12「PWM 一次性异常」）、`1 MHz` 漂至 `1.0417 MHz` 及偶发无输出（`DL16_PROTOCOL` §12.5）、`1 MHz` 漂至 `1.0526 MHz` 与 `1 kHz` 漂至 `1015.6 Hz`（`DL16_PROTOCOL` §12.6、SPEC §9 HIL 回归）。另：PWM 周期 `>= 500 counts`（如 400 kHz）在 20 MHz 采样下每 20.32 ms 会出现 1 采样孤立毛刺；`<= 400 counts`（如 500 kHz / 1 MHz）在 20/100 MHz 下干净（`DL16_PROTOCOL` §12.3）。
- **恢复与核对方法**（与 `tests/hil/run_gate2.sh` `pwm_set` / `tests/hil/run_gate3.sh` `pwm_ensure` 一致）：重配前先 `--disable` 再 `--enable`，回环接到对应 `CHx` 用 `capture --mode stream --rate 20M --samples 2M --channels <ch> --summary --json` 核对 `freq_hz_median` 与 `pwm.actual_freq_hz`（误差 `<= 1%` 且 `period_ns` 非空），不一致则重写最多 3 次。

下方可复制片段将 `pwm_ensure <ch> <freq> <duty>` 写入 `./pwm_ensure.sh` 并核对 `PWM0`（期望退出码 `0`，输出 `PWM0_VERIFIED`；第 10 节真机配方直接 `source ./pwm_ensure.sh` 复用）：

<!-- qr:device id=dev_pwm_ensure exit=0 expect="PWM0_VERIFIED" -->
```bash
cat <<'EOF' > pwm_ensure.sh
pwm_ensure() {
  local ch="$1" freq="$2" duty="$3" pwm_json cap_json
  for _ in 1 2 3; do
    atk-cli pwm --ch "$ch" --disable --json >/dev/null
    pwm_json="$(atk-cli pwm --ch "$ch" --freq "$freq" --duty "$duty" --enable --json)"
    cap_json="$(atk-cli capture --out "pwm_chk_${ch}.bin" --mode stream --rate 20M --samples 2M --channels "$ch" --summary --json)"
    if python3 - "$ch" "$pwm_json" "$cap_json" <<'PY'
import json, sys
ch, want = sys.argv[1], json.loads(sys.argv[2])["pwm"]["actual_freq_hz"]
st = json.loads(sys.argv[3])["summary"][ch]
got, per = st["freq_hz_median"], st["period_ns"]
ok = got is not None and per is not None and abs(got - want) <= want * 0.01
if ok:
    print(f"PWM{ch}_VERIFIED actual_freq_hz={want} measured_hz={got} period_ns={per}")
sys.exit(0 if ok else 1)
PY
    then return 0; fi
  done
  return 1
}
EOF
source ./pwm_ensure.sh
pwm_ensure 0 100k 50
```

---

## 10. 常用配方

### 配方 A：两通道间边沿延迟测量

采集时以参考通道边沿触发（如 `--channels 0,1 --trigger 0:rising --pre-trigger 10`），再用 `inspect --json` 读 `edges[]`，先确认 `truncated == false`，取 `t_ns >= 0` 的通道 A 触发沿 `t_a` 与其后通道 B 首个目标沿 `t_b`，延迟 `delay_ns = t_b - t_a`（时间分辨率 = `1e9 / sample_rate_hz` ns，SPEC `REQ-CLI-04`、§5.2.6）。

离线确定性示例（`cap.bin` 为 20 MHz 采集，CH0 在 `t=0` 上升沿、CH1 滞后 350 ns 上升沿；期望退出码 `0`，输出 `delay_ns=350`）：

<!-- qr:offline id=off_recipe_delay exit=0 expect="delay_ns=350" -->
```bash
atk-cli inspect --in cap.bin --channels 0,1 --from 0ns --to 20us --limit 200 --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert d["ok"] and not d["truncated"], "inspect failed or truncated"
ta = next(e["t_ns"] for e in d["edges"] if e["ch"] == 0 and e["dir"] == "rising" and e["t_ns"] >= 0)
tb = next(e["t_ns"] for e in d["edges"] if e["ch"] == 1 and e["dir"] == "rising" and e["t_ns"] >= ta)
print(f"t_a={ta} t_b={tb} delay_ns={tb - ta}")
'
```

真机采集示例（夹具 `PWM0→CH0` 1 MHz/50%、`PWM1→CH1` 500 kHz/30%，两路不同步故 `delay_ns` 在 `[0, 2000)` ns 内变化；需先执行第 9 节生成 `pwm_ensure.sh`；期望退出码 `0`，输出 `t_a=`、`t_b=`、`delay_ns=`）：

<!-- qr:device id=dev_recipe_delay exit=0 expect="t_a=" expect="t_b=" expect="delay_ns=" -->
```bash
source ./pwm_ensure.sh
pwm_ensure 0 1M 50
pwm_ensure 1 500k 30
atk-cli capture --out delay.bin --mode buffer --rate 20M --samples 1M \
  --channels 0,1 --trigger 0:rising --pre-trigger 10 --json >/dev/null
atk-cli inspect --in delay.bin --channels 0,1 --from 0ns --to 20us --limit 200 --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert d["ok"] and not d["truncated"], "inspect failed or truncated"
ta = next(e["t_ns"] for e in d["edges"] if e["ch"] == 0 and e["dir"] == "rising" and e["t_ns"] >= 0)
tb = next(e["t_ns"] for e in d["edges"] if e["ch"] == 1 and e["dir"] == "rising" and e["t_ns"] >= ta)
delay_ns = tb - ta
assert 0 <= delay_ns < 2000, f"unexpected delay_ns={delay_ns}"
print(f"t_a={ta} t_b={tb} delay_ns={delay_ns}")
'
```

### 配方 B：周期与峰峰值抖动测量（`period_ns`）

使用 `stats --json`（或 `capture --summary --json`）读取每通道 `period_ns: {"min", "max"}`（SPEC §5.2.5、§5.3、v1.7.1）。峰峰值抖动 `jitter_pp_ns = max - min`，时间分辨率 `res_ns = 1e9 / sample_rate_hz`（如 20 MHz 下 50 ns，250 MHz 下 4 ns；无完整周期时 `period_ns` 为 `null`）。

离线确定性示例（期望退出码 `0`，CH0 无抖动 `jitter_pp_ns=0`，CH1 抖动 `jitter_pp_ns=100`，分辨率 `res_ns=50`）：

<!-- qr:offline id=off_recipe_jitter exit=0 expect="ch0: period_ns=[10000,10000] jitter_pp_ns=0 res_ns=50" expect="ch1: period_ns=[9950,10050] jitter_pp_ns=100 res_ns=50" -->
```bash
atk-cli stats --in cap.bin --channels 0,1 --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
res_ns = 1_000_000_000 // d["sample_rate_hz"]
for ch, st in d["channels"].items():
    p = st["period_ns"]
    if p is None:
        print(f"ch{ch}: period_ns=null")
    else:
        lo, hi = p["min"], p["max"]
        print(f"ch{ch}: period_ns=[{lo},{hi}] jitter_pp_ns={hi - lo} res_ns={res_ns}")
'
```

真机采集示例（夹具 `PWM0→CH0` 1 MHz/50% 设定周期 1000 ns、`PWM1→CH1` 500 kHz/30% 设定周期 2000 ns，均 `<= 400 counts` 在 20 MHz 下无毛刺；断言各通道 `period_ns.min/max` 与设定周期相差不超过 1 个采样周期 `res_ns`；期望退出码 `0`）：

<!-- qr:device id=dev_recipe_jitter exit=0 expect="ch0: period_ns=[" expect="ch1: period_ns=[" expect="jitter_pp_ns=" expect="res_ns=50" -->
```bash
source ./pwm_ensure.sh
pwm_ensure 0 1M 50
pwm_ensure 1 500k 30
atk-cli capture --out jitter.bin --mode buffer --rate 20M --samples 1M \
  --channels 0,1 --summary --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert d["ok"]
res_ns = 1_000_000_000 // d["config"]["sample_rate_hz"]
for ch, want_ns in (("0", 1000), ("1", 2000)):
    p = d["summary"][ch]["period_ns"]
    assert p is not None, f"ch{ch} period_ns is null"
    lo, hi = p["min"], p["max"]
    assert abs(lo - want_ns) <= res_ns and abs(hi - want_ns) <= res_ns, f"ch{ch} {p} vs {want_ns}+/-{res_ns}"
    print(f"ch{ch}: period_ns=[{lo},{hi}] jitter_pp_ns={hi - lo} res_ns={res_ns}")
'
```

### 配方 C：UART / I2C / SPI 导出与 `sigrok-cli` 解码

导出保留原始通道名 `D0`..`D15`（非连续子集不重排），输出文件可直接交给 `sigrok-cli` 解码（SPEC §5.2.7，`README.md`）。

- **UART（8N1，RX=D2，115200 bps）**：期望退出码 `0`，解码输出字节 `41`、`54`、`4B`：

<!-- qr:offline id=off_recipe_uart exit=0 requires=sigrok-cli expect="uart-1: 41" expect="uart-1: 54" expect="uart-1: 4B" -->
```bash
atk-cli export --in uart.bin --format vcd --out uart.vcd --json
sigrok-cli -i uart.vcd -P uart:rx=D2:baudrate=115200 -A uart=rx-data
```

- **I2C（SCL=D0，SDA=D1）**：期望退出码 `0`，解码输出写地址 `50` 及数据 `12`、`34`：

<!-- qr:offline id=off_recipe_i2c exit=0 requires=sigrok-cli expect="Address write: 50" expect="Data write: 12" expect="Data write: 34" -->
```bash
atk-cli export --in i2c.bin --format sr --out i2c.sr --json
sigrok-cli -i i2c.sr -P i2c:scl=D0:sda=D1 -A i2c=address-read:address-write:data-read:data-write
```

- **SPI（CLK=D0，MOSI=D1，MISO=D2，CS=D3 低有效，Mode 0）**：期望退出码 `0`，解码输出 MOSI `9F` / `A5` 与 MISO `1C` / `5A`：

<!-- qr:offline id=off_recipe_spi exit=0 requires=sigrok-cli expect="9F" expect="A5" expect="1C" expect="5A" -->
```bash
atk-cli export --in spi.bin --format vcd --out spi.vcd --json
sigrok-cli -i spi.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=mosi-data
sigrok-cli -i spi.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=miso-data
```

### 配方 D：用 DL16 PWM 作为被测板输入激励（含回环核对与关闭）

接线：DL16 `GND` 与被测板 `GND` 共地，将 `PWM0` 先回环至 `CH0`（或同时并接 `CH0` 监测）核对实际输出，再接入被测板数字输入（注意：仅 3.3 V 周期方波，SPEC §4.7、§5.2.3，`DL16_PROTOCOL` §9、§12/§12.5/§12.6）。因为进程退出后 PWM 仍持续输出，测试完毕务必 `--disable` 关闭。

真机回环核对并关闭示例（需先执行第 9 节生成 `pwm_ensure.sh`；期望退出码 `0`，输出 `PWM0_VERIFIED` 与 `"enabled":false`）：

<!-- qr:device id=dev_recipe_pwm_stimulus exit=0 expect="PWM0_VERIFIED" expect="\"enabled\":false" -->
```bash
source ./pwm_ensure.sh
pwm_ensure 0 100k 50
# 此处保持 PWM0 输出并执行对被测板通道的 capture ...
atk-cli pwm --ch 0 --disable --json
```
