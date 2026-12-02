#!/usr/bin/env bash
# tests/hil/run_gate3.sh — SPEC §8 Gate 3 Stream 模式真机 HIL（C1 / C2 / V12）。
#
# Not registered in ctest; run manually against a connected DL16 with the
# fixture PWM0→CH0 and PWM1→CH1 wired and grounded (SPEC §8 fixture).
#
# Usage:
#   tests/hil/run_gate3.sh [output-dir]
# Environment overrides:
#   ATK_CLI        atk-cli binary       (default: <repo>/build/debug/atk-cli —
#                  C1 要求 ASan/UBSan 构建零报错，故默认 debug 而非 release)
#   ATK_EDGE_CHECK stream edge checker  (default: <dir of ATK_CLI>/tests/hil_stream_edge_check)
#   ATK_EDGE_CMP   export edge comparer (default: <dir of ATK_CLI>/tests/hil_export_edge_compare)
#   ATK_SIGROK     sigrok-cli binary    (default: from PATH; required by G3-5)
#   ATK_DEVICE     USB port path        (default: 1-2)
#   ATK_HIL_OUT    output directory     (default: mktemp -d, never inside the repo)
#
# The script talks to the device only through atk-cli. It never issues
# bootloader / firmware-update / MCU-restart opcodes (REQ-PROTO-07) and never
# calls reset; the only persistent state it creates is the PWM configuration,
# and both channels are disabled again on exit (including on early abort).
# No capture artifacts are written inside the repository.
#
# Cases:
#   G3-1  C1(a): stream 100 MHz, 3 ch, 100M samples ×3 — exit 0, no loss
#         (every same-direction edge interval == period ±1 sample over the
#         WHOLE record, measured by hil_stream_edge_check), no sanitizer report.
#   G3-2  C1(b): stream 20 MHz, 16 ch, 20M samples ×3 — same criteria.
#   G3-3  C2: oversubscribed stream injection (rate×channels far above the
#         320 MHz SPEC §4.6 limit, via the hidden
#         --allow-stream-bandwidth-oversubscribe entry) ×3 + a 3 s host-stall
#         run. 2026-12-03 firmware (MCU 1.9 / FPGA 2.22) delivers these
#         losslessly with exit 0 / overflow=false (see DL16_PROTOCOL.md
#         §12.3 for the mechanism discussion). Offline coverage of exit 5
#         STREAM_OVERFLOW: replay fixture, test_capture_replay.
#   G3-4  C2 decisive: hidden host-stall injection (--stream-host-stall-ms,
#         OFF by default, not in --help) ×3 — stop reading the IN endpoint
#         for 10 s once data starts → the device reports order=6
#         payload[2]==1 ("采集的数据超出硬件容量上限", upstream
#         thread_work.cpp L338-L343/L563) → atk-cli must exit 5
#         STREAM_OVERFLOW with no .bin/.meta.json/.tmp residue, and a normal
#         capture right after each run must exit 0 without replug or reset
#         (device fully recovers).
#   G3-5  C5 export chain on real captures: one Buffer capture WITH a
#         hardware trigger (--trigger 0:rising --pre-trigger 10) and one
#         Stream capture (channels 0,1,3) are each exported to BOTH vcd and
#         sr. Every exported file is read back with sigrok-cli (--show
#         samplerate + -O csv:header=false levels) and every edge is
#         compared 1:1 against `atk-cli inspect` edges in the SAME window
#         (t_ns/ch/dir; sigrok sample offsets are converted to t_ns via the
#         window start sample and the sample period) by the helper
#         hil_export_edge_compare. The Buffer window spans negative times
#         through t=0 (trigger at t=0); the Stream exports use a
#         non-contiguous --channels subset (0,3). Windows are small enough
#         that inspect --limit 10000 returns ALL edges (truncated == false).
#   G3-6  C7 default-threshold evidence (DL16_PROTOCOL.md §12.5): PWM0/PWM1
#         at known frequency/duty, capture WITHOUT --threshold →
#         config.threshold_v == actual_threshold_v == 1.6 (0x11 wire byte
#         1 = 0x10 in the debug echo) and CH0/CH1 summary frequency/duty
#         error 0 vs the configured PWM values.
#   G3-7  C7/V10 threshold boundaries + 0.1 V step (DL16_PROTOCOL.md §12.6):
#         --threshold 5.0 / -5.0 / 1.1 must be ACCEPTED by the firmware
#         (exit 0, full data delivery) in BOTH stream and buffer mode, with
#         the 0x11 wire byte 1 = 0x32 / 0xB2 / 0x0B. Measured data behavior
#         on the 3.3 V CMOS fixture: -5.0 → constant high; positive
#         thresholds (1.1..5.0) all toggle 1 MHz/50% — the naive "constant
#         low at +5.0" comparator model was FALSIFIED on this device
#         (positive-side digitizer reference does not track the code; see
#         §12.6). Assertions encode the measured behavior.
#
# Fixture note: PWM1 uses 500 kHz/30% (400 PWM counts, 40 samples @ 20 MHz).
# 400 kHz/30% (500 PWM counts) is mathematically exact but exhibits a DL16
# sampling artifact at 20 MHz (1-sample spikes every 20.32 ms, buffer mode
# too — device behavior, not an atk-cli defect; see docs §12.3) and is
# therefore avoided for the no-loss criterion. G3-5/G3-6 reuse the same
# fixture values (PWM0 1 MHz/50% = 200 counts, PWM1 500 kHz/30% = 400
# counts), both clean at 20 MHz.

set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CLI="${ATK_CLI:-$ROOT/build/debug/atk-cli}"
DEV="${ATK_DEVICE:-1-2}"
EDGE_CHECK="${ATK_EDGE_CHECK:-$(dirname "$CLI")/tests/hil_stream_edge_check}"
EDGE_CMP="${ATK_EDGE_CMP:-$(dirname "$CLI")/tests/hil_export_edge_compare}"
SIGROK="${ATK_SIGROK:-$(command -v sigrok-cli 2>/dev/null || true)}"

OUT="${1:-${ATK_HIL_OUT:-}}"
if [ -z "$OUT" ]; then
    OUT="$(mktemp -d /tmp/atk-gate3.XXXXXX)"
fi
mkdir -p "$OUT"
LOGS="$OUT/logs"
mkdir -p "$LOGS"

PASS_COUNT=0
FAIL_COUNT=0
declare -a SUMMARY=()
CASE_ID=""
CASE_TITLE=""
CASE_OK=1
RC=0
LAST_MS=0

cleanup() {
    local rc=$?
    "$CLI" pwm --ch 0 --disable --device "$DEV" --json >/dev/null 2>&1
    "$CLI" pwm --ch 1 --disable --device "$DEV" --json >/dev/null 2>&1
    exit "$rc"
}
trap cleanup EXIT

# ---------------------------------------------------------------- helpers ---

die() {
    printf 'FATAL: %s\n' "$*" >&2
    exit 2
}

now_ms() {
    printf '%s\n' "$(( ${EPOCHREALTIME/./} / 1000 ))"
}

# run_cli <tag> [args...] — run "$CLI" with wall-time measurement.
# Sets RC and LAST_MS; keeps stdout at $LOGS/<tag>.out, stderr at <tag>.err.
run_cli() {
    local tag="$1"
    shift
    local t0
    t0="$(now_ms)"
    printf 'cmd:'
    printf ' %q' "$CLI" "$@"
    printf '\n'
    "$CLI" "$@" >"$LOGS/$tag.out" 2>"$LOGS/$tag.err"
    RC=$?
    LAST_MS="$(( $(now_ms) - t0 ))"
    printf 'rc=%s  %s ms\n' "$RC" "$LAST_MS"
}

# jget <json-file> <dotted.path> — print a JSON value, exit non-zero when missing.
jget() {
    python3 - "$1" "$2" <<'PY'
import json, sys
try:
    with open(sys.argv[1], encoding="utf-8") as f:
        cur = json.load(f)
    for part in sys.argv[2].split("."):
        cur = cur[int(part)] if isinstance(cur, list) else cur[part]
    if cur is True:
        print("true")
    elif cur is False:
        print("false")
    elif cur is None:
        print("null")
    else:
        print(cur)
except Exception:
    sys.exit(1)
PY
}

# json_line <file> <path>... — one-line summary "path=value ..." (missing → skip).
json_line() {
    local f="$1"
    shift
    local out="" p v
    for p in "$@"; do
        if v="$(jget "$f" "$p" 2>/dev/null)"; then
            out+="$p=$v "
        fi
    done
    printf 'json: %s\n' "${out% }"
}

# leftover_count <bin-base> — 0 iff no .bin/.meta.json/.tmp artifacts remain.
leftover_count() {
    find "$OUT" -maxdepth 1 -name "$(basename "$1").bin*" 2>/dev/null | wc -l
}

ok() { printf '  PASS  %s\n' "$1"; }
bad() {
    printf '  FAIL  %s\n' "$1"
    CASE_OK=0
}
# chk <desc> <cond> — pass iff cond == 0.
chk() {
    if [ "$2" -eq 0 ]; then ok "$1"; else bad "$1"; fi
}
# eqchk <desc> <got> <want>
eqchk() {
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got: $2, want: $3)"; fi
}
# num_eq <got> <want> — numeric equality (accepts JSON doubles like "1e+06");
# prints 0 (equal) or 1 (not), for use with chk().
num_eq() {
    awk -v got="$1" -v want="$2" 'BEGIN { print ((got + 0) == (want + 0)) ? 0 : 1 }'
}

# pwm_ensure <tag> <ch> <freq> <duty> <want_freq_hz> — enable PWM and VERIFY the
# device actually outputs the configured frequency via a quick 2M-sample stream
# capture; rewrite (disable→enable) up to 3 times until verified. Motivation:
# the device intermittently corrupts a PWM channel after repeated reconfig
# under many USB sessions — period register short while high stays exact
# (DL16_PROTOCOL.md §12「PWM 一次性异常」; recurred 2026-12-03 during Gate 3
# round 3: period 200→192 counts on PWM0 across two full script runs, and
# PWM1 went silent in a probe; both recover on a fresh pwm --enable rewrite).
pwm_ensure() {
    local tag="$1" ch="$2" freq="$3" duty="$4" want="$5"
    local attempt=1 got vtag
    while [ "$attempt" -le 3 ]; do
        pwm_set "$tag-a$attempt" "$ch" "$freq" "$duty"
        if [ "$RC" -ne 0 ]; then
            bad "pwm$ch enable exit 0 (attempt $attempt)"
        fi
        vtag="$tag-v$attempt"
        run_cli "$vtag" capture --out "$OUT/$vtag.bin" --mode stream --rate 20M \
            --samples 2M --channels "$ch" --summary --device "$DEV" --json
        got="$(jget "$LOGS/$vtag.out" "summary.$ch.freq_hz_median" 2>/dev/null || echo missing)"
        printf '  fixture verify: pwm%s freq_hz_median=%s (want %s)\n' "$ch" "$got" "$want"
        if [ "$(num_eq "$got" "$want")" = "0" ]; then
            if [ "$attempt" -gt 1 ]; then
                printf '  WARN: pwm%s recovered on attempt %s (device PWM period-register anomaly; see DL16_PROTOCOL.md §12/§12.5/§12.6)\n' "$ch" "$attempt"
            fi
            ok "pwm$ch fixture verified at ${freq} (freq error 0, attempt $attempt)"
            return 0
        fi
        printf '  WARN: pwm%s not outputting configured frequency (attempt %s, got %s); rewriting\n' \
            "$ch" "$attempt" "$got"
        attempt=$((attempt + 1))
    done
    bad "pwm$ch fixture unverifiable after 3 rewrites (last got $got)"
    return 1
}

begin_case() {
    CASE_ID="$1"
    CASE_TITLE="$2"
    CASE_OK=1
    printf '\n===== %s : %s =====\n' "$CASE_ID" "$CASE_TITLE"
}

end_case() {
    if [ "$CASE_OK" -eq 0 ]; then
        printf -- '=> %s FAIL\n' "$CASE_ID"
        SUMMARY+=("$CASE_ID  FAIL")
        FAIL_COUNT=$((FAIL_COUNT + 1))
    else
        printf -- '=> %s PASS\n' "$CASE_ID"
        SUMMARY+=("$CASE_ID  PASS")
        PASS_COUNT=$((PASS_COUNT + 1))
    fi
}

# pwm_set <tag> <ch> <freq> <duty> — enable a PWM channel, print actuals.
# 先 --disable 再 --enable（夹具卫生）：直接对已运行的 PWM 重复 enable 曾两次
# 触发器件 PWM 周期寄存器异常（high 恰为设定值、period 变短，见 DL16_PROTOCOL.md
# §12「PWM 一次性异常」与 §12.5 第三轮复发记录；2026-12-03 第二次：period
# 200→192 counts，贯穿 10 次采集与休眠/唤醒，再次 disable→enable 后恢复）。
pwm_set() {
    run_cli "$1-d" pwm --ch "$2" --disable --device "$DEV" --json
    if [ "$RC" -ne 0 ]; then
        bad "pwm$2 disable exit 0 (pre-enable hygiene)"
    fi
    run_cli "$1" pwm --ch "$2" --freq "$3" --duty "$4" --enable --device "$DEV" --json
    json_line "$LOGS/$1.out" pwm.actual_freq_hz pwm.actual_duty_pct
}

# no_sanitizer_report <tag> — 0 iff stderr has no ASan/UBSan/SealGuard/abort noise.
no_sanitizer_report() {
    if grep -Eq 'ERROR: AddressSanitizer|ERROR: LeakSanitizer|SUMMARY: UndefinedBehaviorSanitizer|runtime error|SealGuard|Aborted' \
        "$LOGS/$1.err" 2>/dev/null; then
        return 1
    fi
    return 0
}

# assert_stream_run <tag> <bin> <expected-samples> — capture JSON contract for
# a no-trigger stream run (exit 0 already asserted by the caller via RC).
assert_stream_run() {
    local tag="$1" bin="$2" want_samples="$3"
    json_line "$LOGS/$tag.out" result.captured_samples result.overflow \
        result.triggered result.trigger_sample_index result.elapsed_ms
    eqchk "exit 0" "$RC" "0"
    eqchk "captured_samples == $want_samples" \
        "$(jget "$LOGS/$tag.out" result.captured_samples 2>/dev/null || echo missing)" "$want_samples"
    eqchk "overflow == false" \
        "$(jget "$LOGS/$tag.out" result.overflow 2>/dev/null || echo missing)" "false"
    eqchk "triggered == false" \
        "$(jget "$LOGS/$tag.out" result.triggered 2>/dev/null || echo missing)" "false"
    eqchk "trigger_sample_index == 0" \
        "$(jget "$LOGS/$tag.out" result.trigger_sample_index 2>/dev/null || echo missing)" "0"
    if grep -q '"trigger_source"' "$LOGS/$tag.out"; then
        bad "JSON must not contain trigger_source for --trigger none"
    else
        ok "JSON has no trigger_source field"
    fi
    if no_sanitizer_report "$tag"; then
        ok "no sanitizer/SealGuard report on stderr"
    else
        bad "sanitizer/SealGuard/abort noise found on stderr"
    fi
    chk "no stray .tmp artifacts" \
        "$(find "$OUT" -maxdepth 1 -name "$(basename "$bin").tmp*" 2>/dev/null | wc -l)"
}

# edge_check <tag> <bin> <samples> <rate> <spec0> <spec1> — whole-record
# same-direction edge interval check (period ±1 sample) via hil_stream_edge_check.
edge_check() {
    local tag="$1" bin="$2" samples="$3" rate="$4" spec0="$5" spec1="$6"
    if [ ! -x "$EDGE_CHECK" ]; then
        bad "edge checker missing/not executable: $EDGE_CHECK"
        return
    fi
    local t0
    t0="$(now_ms)"
    printf 'cmd:'
    printf ' %q' "$EDGE_CHECK" "$bin" "$samples" "$rate" "$spec0" "$spec1"
    printf '\n'
    "$EDGE_CHECK" "$bin" "$samples" "$rate" "$spec0" "$spec1" \
        >"$LOGS/$tag.edges" 2>"$LOGS/$tag.edges.err"
    RC=$?
    printf 'rc=%s  %s ms\n' "$RC" "$(( $(now_ms) - t0 ))"
    sed -n '2,20p' "$LOGS/$tag.edges"
    eqchk "edge intervals == period ±1 sample over whole record (exit 0)" "$RC" "0"
}

# edges_in <got> <lo> <hi> — 0 iff lo <= got <= hi (float-safe via awk).
edges_in() {
    awk -v g="$1" -v lo="$2" -v hi="$3" 'BEGIN { exit (g >= lo && g <= hi) ? 0 : 1 }'
}

# ----------------------------------------------------- G3-1 : C1(a) 100 MHz --

begin_case "G3-1" "stream 100 MHz, 3 ch (0-2), 100M samples ×3; PWM0 1M/50, PWM1 500k/30"
pwm_ensure g31-pwm0 0 1M 50 1000000
pwm_ensure g31-pwm1 1 500k 30 500000

for run in 1 2 3; do
    tag="g31-r$run"
    if [ "$run" -eq 1 ]; then
        # 首轮带 --log-level debug：回显下发的 0x11 / 0x12 载荷字节（V12 证据）。
        run_cli "$tag" capture --out "$OUT/g31_r$run.bin" --mode stream --rate 100M \
            --samples 100M --channels 0-2 --device "$DEV" --log-level debug --json
        printf '  0x11 frame bytes (debug log): '
        grep -o '0x11 payload: .*' "$LOGS/$tag.err" | head -1
        P11="$(grep -o '0x11 payload: .*' "$LOGS/$tag.err" | head -1)"
        if printf '%s' "$P11" | grep -q '00 10 0a 00 e1 f5 05 00 00 00 00 00 00'; then
            ok "stream 0x11 payload matches: byte0=0(stream) byte2=0a(100M) bytes8-12=00 (V12)"
        else
            bad "stream 0x11 payload unexpected: $P11"
        fi
    else
        run_cli "$tag" capture --out "$OUT/g31_r$run.bin" --mode stream --rate 100M \
            --samples 100M --channels 0-2 --device "$DEV" --json
    fi
    assert_stream_run "$tag" "$OUT/g31_r$run.bin" 100000000
    edge_check "$tag" "$OUT/g31_r$run.bin" 100000000 100000000 0:100:50 1:200:60
done
end_case

# ----------------------------------------------------- G3-2 : C1(b) 20 MHz --

begin_case "G3-2" "stream 20 MHz, 16 ch (0-15), 20M samples ×3"
pwm_ensure g32-pwm0 0 1M 50 1000000
pwm_ensure g32-pwm1 1 500k 30 500000
for run in 1 2 3; do
    tag="g32-r$run"
    run_cli "$tag" capture --out "$OUT/g32_r$run.bin" --mode stream --rate 20M \
        --samples 20M --channels 0-15 --device "$DEV" --json
    assert_stream_run "$tag" "$OUT/g32_r$run.bin" 20000000
    edge_check "$tag" "$OUT/g32_r$run.bin" 20000000 20000000 0:20:10 1:40:12
done
end_case

# ------------------------------------------- G3-3 : C2 overflow injection --

begin_case "G3-3" "C2 injection: oversubscribed stream (hidden entry) ×3 + host-stall run"
printf '  note: 2026-12-03 firmware (MCU 1.9 / FPGA 2.22) delivers oversubscribed\n'
printf '  stream injection LOSSLESSLY with exit 0 / overflow=false when atk-cli paces\n'
printf '  the reads (the device throttles/stretches; see DL16_PROTOCOL.md §12.3).\n'
printf '  The decisive order=6 payload[2]==1 overflow is reproduced by G3-4 below\n'
printf '  (hidden host-stall injection).\n'

pwm_ensure g33-pwm0 0 1M 50 1000000
pwm_ensure g33-pwm1 1 500k 30 500000

for run in 1 2 3; do
    tag="g33-r$run"
    run_cli "$tag" capture --out "$OUT/g33_r$run.bin" --mode stream --rate 100M \
        --samples 100M --channels 0-15 --timeout-ms 20000 \
        --allow-stream-bandwidth-oversubscribe --device "$DEV" --log-level debug --json
    printf '  0x11 frame bytes (debug log): '
    grep -o '0x11 payload: .*' "$LOGS/$tag.err" | head -1
    json_line "$LOGS/$tag.out" result.captured_samples result.overflow \
        result.triggered result.trigger_sample_index
    eqchk "injection run $run: exit 0 (device flow-controls instead of overflowing)" "$RC" "0"
    eqchk "injection run $run: overflow == false (device never asserted order=6)" \
        "$(jget "$LOGS/$tag.out" result.overflow 2>/dev/null || echo missing)" "false"
    eqchk "injection run $run: captured_samples == 100000000" \
        "$(jget "$LOGS/$tag.out" result.captured_samples 2>/dev/null || echo missing)" "100000000"
    if no_sanitizer_report "$tag"; then
        ok "injection run $run: no sanitizer/SealGuard report on stderr"
    else
        bad "injection run $run: sanitizer/SealGuard/abort noise on stderr"
    fi
    edge_check "$tag" "$OUT/g33_r$run.bin" 100000000 100000000 0:100:50 1:200:60
    # 紧接的正常 Stream 采集（不插拔、不 reset）必须退出 0。
    fu="g33-fu$run"
    run_cli "$fu" capture --out "$OUT/g33_fu$run.bin" --mode stream --rate 20M \
        --samples 2M --channels 0-15 --device "$DEV" --json
    eqchk "follow-up capture after injection $run: exit 0" "$RC" "0"
    eqchk "follow-up captured_samples == 2000000" \
        "$(jget "$LOGS/$fu.out" result.captured_samples 2>/dev/null || echo missing)" "2000000"
done

# 主机停顿 3 s（SIGSTOP atk-cli）：设备节流/缓冲适配主机节奏，恢复后数据无损。
# （超过 2 s 的停顿会触发 atk-cli 自身的 2 s 空窗守卫 → exit 5 USB_IO —— 主机侧
# 判定，非设备侧 order=6；≥5 s 的完全停读由 G3-4 的隐藏停读注入绕开该守卫复现
# 设备侧 order=6 payload[2]==1。）
tag="g33-stall"
printf 'cmd:'
printf ' %q' "$CLI" capture --out "$OUT/g33_stall.bin" --mode stream --rate 100M \
    --samples 100M --channels 0-15 --timeout-ms 30000 \
    --allow-stream-bandwidth-oversubscribe --device "$DEV" --json
printf '\n'
T0="$(now_ms)"
"$CLI" capture --out "$OUT/g33_stall.bin" --mode stream --rate 100M \
    --samples 100M --channels 0-15 --timeout-ms 30000 \
    --allow-stream-bandwidth-oversubscribe --device "$DEV" --json \
    >"$LOGS/$tag.out" 2>"$LOGS/$tag.err" &
CAP_PID=""
for _ in 1 2 3 4 5 6 7 8 9 10; do
    sleep 0.2
    CAP_PID="$(pgrep -x "$(basename "$CLI")" | head -1)"
    [ -n "$CAP_PID" ] && break
done
if [ -n "$CAP_PID" ]; then
    kill -STOP "$CAP_PID"
    sleep 3
    kill -CONT "$CAP_PID"
    printf '  host stalled (SIGSTOP) for 3 s at pid %s\n' "$CAP_PID"
else
    printf '  WARN: could not find capture pid for stall sub-step\n'
fi
wait
RC=$?
LAST_MS="$(( $(now_ms) - T0 ))"
printf 'rc=%s  %s ms\n' "$RC" "$LAST_MS"
eqchk "3 s host stall mid-stream: exit 0 (device throttles, no overflow)" "$RC" "0"
eqchk "stall run: overflow == false" \
    "$(jget "$LOGS/$tag.out" result.overflow 2>/dev/null || echo missing)" "false"
edge_check "$tag" "$OUT/g33_stall.bin" 100000000 100000000 0:100:50 1:200:60
end_case

# ------------------------------------- G3-4 : C2 decisive host-stall overflow --

begin_case "G3-4" "C2 decisive: hidden host-stall injection ×3 → exit 5 STREAM_OVERFLOW; device recovers"
printf '  note: hidden --stream-host-stall-ms (OFF by default, not in --help) stops\n'
printf '  reading the IN endpoint for 10 s once data starts. MCU 1.9 / FPGA 2.22\n'
printf '  then reports order=6 payload[2]==1 (hardware capacity exceeded) and\n'
printf '  atk-cli must exit 5 STREAM_OVERFLOW with no output residue. A normal\n'
printf '  capture right after each run must exit 0 without replug or reset.\n'
for run in 1 2 3; do
    tag="g34-r$run"
    run_cli "$tag" capture --out "$OUT/g34_r$run.bin" --mode stream --rate 100M \
        --samples 500M --channels 0-15 --timeout-ms 60000 --max-bytes 2GiB \
        --allow-stream-bandwidth-oversubscribe --stream-host-stall-ms 10000 \
        --device "$DEV" --json
    eqchk "stall injection $run: exit 5 (device-reported stream overflow)" "$RC" "5"
    eqchk "stall injection $run: JSON error.code == STREAM_OVERFLOW" \
        "$(jget "$LOGS/$tag.out" error.code 2>/dev/null || echo missing)" "STREAM_OVERFLOW"
    chk "stall injection $run: no .bin/.meta.json/.tmp residue" \
        "$(find "$OUT" -maxdepth 1 -name "g34_r$run.*" 2>/dev/null | wc -l)"
    if no_sanitizer_report "$tag"; then
        ok "stall injection $run: no sanitizer/SealGuard report on stderr"
    else
        bad "stall injection $run: sanitizer/SealGuard/abort noise on stderr"
    fi
    # 紧接的正常 Stream 采集（不插拔、不 reset）必须退出 0 且无损（设备完全恢复）。
    fu="g34-fu$run"
    run_cli "$fu" capture --out "$OUT/g34_fu$run.bin" --mode stream --rate 20M \
        --samples 2M --channels 0-15 --device "$DEV" --json
    eqchk "follow-up capture after overflow $run: exit 0" "$RC" "0"
    eqchk "follow-up captured_samples == 2000000" \
        "$(jget "$LOGS/$fu.out" result.captured_samples 2>/dev/null || echo missing)" "2000000"
    eqchk "follow-up overflow == false" \
        "$(jget "$LOGS/$fu.out" result.overflow 2>/dev/null || echo missing)" "false"
done
end_case

# -------------------------------- G3-5 : C5 export chain on real captures --

# compare_export <tag> <bin> <fmt> <from_ns> <to_ns> <channels> <rate_hz> <trig_idx>
# Exports one window/channel subset with atk-cli export, then cross-checks the
# file with hil_export_edge_compare: sigrok-cli --show samplerate == capture
# rate; sigrok-cli csv readback edges == atk-cli inspect edges 1:1 in the same
# window (truncated == false asserted by the helper).
compare_export() {
    local tag="$1" bin="$2" fmt="$3" from="$4" to="$5" chans="$6" rate="$7" trig="$8"
    local exp="$OUT/${tag}.${fmt}"
    run_cli "$tag" export --in "$bin" --format "$fmt" --out "$exp" \
        --channels "$chans" --from "${from}ns" --to "${to}ns" --json
    eqchk "export $fmt exit 0 (channels $chans)" "$RC" "0"
    if [ "$RC" -ne 0 ]; then
        return
    fi
    local t0
    t0="$(now_ms)"
    printf 'cmd:'
    printf ' %q' "$EDGE_CMP" "$CLI" "$SIGROK" "$bin" "$exp" "$from" "$to" "$chans" "$rate" "$trig"
    printf '\n'
    "$EDGE_CMP" "$CLI" "$SIGROK" "$bin" "$exp" "$from" "$to" "$chans" "$rate" "$trig" \
        >"$LOGS/$tag.cmp" 2>"$LOGS/$tag.cmp.err"
    RC=$?
    printf 'rc=%s  %s ms\n' "$RC" "$(( $(now_ms) - t0 ))"
    grep -E 'PASS:|FAIL:' "$LOGS/$tag.cmp" | sed -n '1,6p'
    eqchk "sigrok edges == inspect edges 1:1 (same window, $fmt, ch $chans)" "$RC" "0"
}

begin_case "G3-5" "C5 export chain: buffer(hw trigger)+stream → vcd+sr → sigrok edges == inspect edges"
if [ -z "$SIGROK" ] || [ ! -x "$EDGE_CMP" ]; then
    bad "sigrok-cli or hil_export_edge_compare missing (sigrok='$SIGROK', cmp='$EDGE_CMP')"
    end_case
else
pwm_ensure g35-pwm0 0 1M 50 1000000
pwm_ensure g35-pwm1 1 500k 30 500000

# (i) Buffer 采集 + 硬件触发（含预触发，导出窗口覆盖负时间与 t=0）。
run_cli g35-buf capture --out "$OUT/g35_buf.bin" --rate 20M --samples 2M \
    --channels 0,1,3 --trigger 0:rising --pre-trigger 10 --device "$DEV" --json
json_line "$LOGS/g35-buf.out" result.triggered result.trigger_sample_index \
    result.captured_samples result.trigger_source result.elapsed_ms
eqchk "buffer capture exit 0" "$RC" "0"
eqchk "buffer triggered == true" \
    "$(jget "$LOGS/g35-buf.out" result.triggered 2>/dev/null || echo missing)" "true"
eqchk "buffer trigger_sample_index == 200000 (pre = 10% of 2M)" \
    "$(jget "$LOGS/g35-buf.out" result.trigger_sample_index 2>/dev/null || echo missing)" "200000"
eqchk "buffer trigger_source == hardware" \
    "$(jget "$LOGS/g35-buf.out" result.trigger_source 2>/dev/null || echo missing)" "hardware"

# (ii) Stream 采集（含通道 0、1；trigger none → trigger_sample_index = 0）。
run_cli g35-str capture --out "$OUT/g35_str.bin" --mode stream --rate 20M \
    --samples 2M --channels 0,1,3 --device "$DEV" --json
json_line "$LOGS/g35-str.out" result.captured_samples result.overflow \
    result.triggered result.trigger_sample_index result.elapsed_ms
eqchk "stream capture exit 0" "$RC" "0"
eqchk "stream captured_samples == 2000000" \
    "$(jget "$LOGS/g35-str.out" result.captured_samples 2>/dev/null || echo missing)" "2000000"
eqchk "stream trigger_sample_index == 0" \
    "$(jget "$LOGS/g35-str.out" result.trigger_sample_index 2>/dev/null || echo missing)" "0"

# Buffer：窗口 -25us..+25us（含负时间与 t=0），通道 0,1；窗口 1001 采样、
# 边沿约 150 条（PWM0 1 MHz 周期 20 采样、PWM1 500 kHz 周期 40 采样），
# 远小于 inspect --limit 10000（truncated == false）。
compare_export g35-buf-vcd "$OUT/g35_buf.bin" vcd -25000 25000 "0,1" 20000000 200000
compare_export g35-buf-sr "$OUT/g35_buf.bin" sr -25000 25000 "0,1" 20000000 200000
# Stream：窗口 8us..108us，非连续通道子集 0,3（捕获启用 0,1,3）；窗口 2001 采样。
compare_export g35-str-vcd "$OUT/g35_str.bin" vcd 8000 108000 "0,3" 20000000 0
compare_export g35-str-sr "$OUT/g35_str.bin" sr 8000 108000 "0,3" 20000000 0
fi
end_case

# ------------------------------ G3-6 : C7 default threshold evidence --

begin_case "G3-6" "C7 default threshold (no --threshold): PWM0/PWM1 freq+duty error 0"
printf '  note: evidence for freezing the capture default threshold 1.6 V
'
printf '  (DL16_PROTOCOL.md §12.5; provisional k_default_threshold_uv → constants.hpp).
'
pwm_ensure g36-pwm0 0 1M 50 1000000
pwm_ensure g36-pwm1 1 500k 30 500000

# 不带 --threshold（默认 1.6 V）+ --log-level debug（回显 0x11 载荷字节）。
run_cli g36-cap capture --out "$OUT/g36.bin" --rate 20M --samples 2M --channels 0,1 \
    --trigger none --summary --device "$DEV" --log-level debug --json
json_line "$LOGS/g36-cap.out" config.threshold_v config.actual_threshold_v \
    result.captured_samples result.overflow
printf '  0x11 frame bytes (debug log): '
grep -o '0x11 payload: .*' "$LOGS/g36-cap.err" | head -1
eqchk "default-threshold capture exit 0" "$RC" "0"
eqchk "config.threshold_v == 1.6" \
    "$(jget "$LOGS/g36-cap.out" config.threshold_v 2>/dev/null || echo missing)" "1.6"
eqchk "config.actual_threshold_v == 1.6 (exact, no rounding)" \
    "$(jget "$LOGS/g36-cap.out" config.actual_threshold_v 2>/dev/null || echo missing)" "1.6"
P11="$(grep -o '0x11 payload: .*' "$LOGS/g36-cap.err" | head -1)"
if printf '%s' "$P11" | grep -q '80 10 06 80 84 1e 00 00 40 0d 03 00 00'; then
    ok "buffer 0x11 payload: byte1=0x10 (+1.6 V default threshold), depth=2M, pre=200000"
else
    bad "buffer 0x11 payload unexpected: $P11"
fi
# summary 频率/占空比对 PWM 设定值误差为 0（1 MHz/50%、500 kHz/30%）。
F0="$(jget "$LOGS/g36-cap.out" summary.0.freq_hz_median 2>/dev/null || echo missing)"
D0="$(jget "$LOGS/g36-cap.out" summary.0.duty_pct_median 2>/dev/null || echo missing)"
F1="$(jget "$LOGS/g36-cap.out" summary.1.freq_hz_median 2>/dev/null || echo missing)"
D1="$(jget "$LOGS/g36-cap.out" summary.1.duty_pct_median 2>/dev/null || echo missing)"
printf '  summary: CH0 freq=%s duty=%s  CH1 freq=%s duty=%s\n' "$F0" "$D0" "$F1" "$D1"
chk "CH0 freq error 0 vs PWM0 1 MHz (got $F0)" "$(num_eq "$F0" 1000000)"
chk "CH0 duty error 0 vs PWM0 50% (got $D0)" "$(num_eq "$D0" 50)"
chk "CH1 freq error 0 vs PWM1 500 kHz (got $F1)" "$(num_eq "$F1" 500000)"
chk "CH1 duty error 0 vs PWM1 30% (got $D1)" "$(num_eq "$D1" 30)"
if no_sanitizer_report "g36-cap"; then
    ok "no sanitizer/SealGuard report on stderr"
else
    bad "sanitizer/SealGuard/abort noise found on stderr"
fi
end_case

# ----------------------- G3-7 : C7/V10 threshold boundaries + 0.1 V step --

# assert_threshold_payload <tag> <expected-0x11-payload> — byte-1-centric wire check.
assert_threshold_payload() {
    local tag="$1" want="$2"
    local p11
    p11="$(grep -o '0x11 payload: .*' "$LOGS/$tag.err" 2>/dev/null | head -1)"
    if printf '%s' "$p11" | grep -q "$want"; then
        ok "0x11 payload matches threshold encoding: $want"
    else
        bad "0x11 payload unexpected: got '$p11', want substring '$want'"
    fi
}

begin_case "G3-7" "C7/V10: threshold ±5.0 V boundaries + 0.1 V step accepted by firmware"
pwm_ensure g37-pwm0 0 1M 50 1000000

# (i) Stream, --threshold 5.0（边界）：byte1=0x32；本机实测：3.3 V PWM 仍然翻转
# 1 MHz/50%（正阈值比较基准不随码值跟踪，§12.6；"恒低"预期被证伪）。
run_cli g37-p50 capture --out "$OUT/g37_p50.bin" --mode stream --rate 20M \
    --samples 2M --channels 0 --threshold 5.0 --trigger none --summary \
    --device "$DEV" --log-level debug --json
tag="g37-p50"
json_line "$LOGS/$tag.out" config.threshold_v config.actual_threshold_v \
    result.captured_samples result.overflow
printf '  0x11 frame bytes (debug log): '
grep -o '0x11 payload: .*' "$LOGS/$tag.err" | head -1
eqchk "stream threshold +5.0: exit 0 (firmware accepts boundary byte 0x32)" "$RC" "0"
assert_threshold_payload "$tag" '00 32 06 80 84 1e 00 00 00 00 00 00 00'
E0="$(jget "$LOGS/$tag.out" summary.0.edges 2>/dev/null || echo missing)"
F0="$(jget "$LOGS/$tag.out" summary.0.freq_hz_median 2>/dev/null || echo missing)"
D0="$(jget "$LOGS/$tag.out" summary.0.duty_pct_median 2>/dev/null || echo missing)"
# 窗口相位决定 edges 为 199999/200000/200001（2M 采样 @ 1 MHz 整周期计数，±1 边沿）。
if edges_in "$E0" 199999 200001; then
    ok "stream threshold +5.0: CH0 toggles (edges=$E0 in [199999..200001], measured §12.6)"
else
    bad "stream threshold +5.0: CH0 edges out of range: $E0"
fi
chk "stream threshold +5.0: CH0 freq == 1 MHz (got $F0)" "$(num_eq "$F0" 1000000)"
chk "stream threshold +5.0: CH0 duty == 50% (got $D0)" "$(num_eq "$D0" 50)"

# (ii) Stream, --threshold -5.0（边界）：byte1=0xB2；恒高（两电平均高于负基准）。
run_cli g37-m50 capture --out "$OUT/g37_m50.bin" --mode stream --rate 20M \
    --samples 2M --channels 0 --threshold -5.0 --trigger none --summary \
    --device "$DEV" --log-level debug --json
tag="g37-m50"
json_line "$LOGS/$tag.out" config.actual_threshold_v result.captured_samples
eqchk "stream threshold -5.0: exit 0 (firmware accepts boundary byte 0xB2)" "$RC" "0"
assert_threshold_payload "$tag" '00 b2 06 80 84 1e 00 00 00 00 00 00 00'
E0="$(jget "$LOGS/$tag.out" summary.0.edges 2>/dev/null || echo missing)"
I0="$(jget "$LOGS/$tag.out" summary.0.idle_level 2>/dev/null || echo missing)"
eqchk "stream threshold -5.0: constant high (edges == 0)" "$E0" "0"
eqchk "stream threshold -5.0: idle_level == 1" "$I0" "1"

# (iii) Stream, --threshold 1.1（0.1 V 非整步进）：byte1=0x0B；正常翻转 1 MHz/50%。
run_cli g37-step capture --out "$OUT/g37_step.bin" --mode stream --rate 20M \
    --samples 2M --channels 0 --threshold 1.1 --trigger none --summary \
    --device "$DEV" --log-level debug --json
tag="g37-step"
json_line "$LOGS/$tag.out" config.actual_threshold_v result.captured_samples
eqchk "stream threshold +1.1: exit 0 (0.1 V step accepted, byte 0x0B)" "$RC" "0"
assert_threshold_payload "$tag" '00 0b 06 80 84 1e 00 00 00 00 00 00 00'
E0="$(jget "$LOGS/$tag.out" summary.0.edges 2>/dev/null || echo missing)"
F0="$(jget "$LOGS/$tag.out" summary.0.freq_hz_median 2>/dev/null || echo missing)"
D0="$(jget "$LOGS/$tag.out" summary.0.duty_pct_median 2>/dev/null || echo missing)"
if edges_in "$E0" 199999 200001; then
    ok "stream threshold +1.1: CH0 toggles (edges=$E0 in [199999..200001])"
else
    bad "stream threshold +1.1: CH0 edges out of range: $E0"
fi
chk "stream threshold +1.1: CH0 freq == 1 MHz (got $F0)" "$(num_eq "$F0" 1000000)"
chk "stream threshold +1.1: CH0 duty == 50% (got $D0)" "$(num_eq "$D0" 50)"

# (iv) Buffer 模式边界复核（0x11 byte0 置 bit7 表示 Buffer，byte1 同为 0x32 / 0xB2）：固件同样接受。
run_cli g37-bp50 capture --out "$OUT/g37_bp50.bin" --rate 20M --samples 2M --channels 0 \
    --threshold 5.0 --trigger none --device "$DEV" --log-level debug --json
tag="g37-bp50"
eqchk "buffer threshold +5.0: exit 0" "$RC" "0"
assert_threshold_payload "$tag" '80 32 06 80 84 1e 00 00 40 0d 03 00 00'
run_cli g37-bm50 capture --out "$OUT/g37_bm50.bin" --rate 20M --samples 2M --channels 0 \
    --threshold -5.0 --trigger none --device "$DEV" --log-level debug --json
tag="g37-bm50"
eqchk "buffer threshold -5.0: exit 0" "$RC" "0"
assert_threshold_payload "$tag" '80 b2 06 80 84 1e 00 00 40 0d 03 00 00'
if no_sanitizer_report "g37-p50" && no_sanitizer_report "g37-m50" \
    && no_sanitizer_report "g37-step"; then
    ok "no sanitizer/SealGuard report on stderr (threshold sweeps)"
else
    bad "sanitizer/SealGuard/abort noise found on stderr (threshold sweeps)"
fi
end_case

# ---------------------------------------------------------------- summary ---

printf '\n===== summary =====\n'
for line in "${SUMMARY[@]}"; do
    printf '  %s\n' "$line"
done
printf '  total: %d pass, %d fail\n' "$PASS_COUNT" "$FAIL_COUNT"
printf 'output kept for audit: %s\n' "$OUT"

if [ "$FAIL_COUNT" -eq 0 ]; then
    exit 0
fi
exit 1
