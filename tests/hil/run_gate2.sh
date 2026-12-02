#!/usr/bin/env bash
# tests/hil/run_gate2.sh — SPEC §8 Gate 2 real-hardware HIL (HIL-01..HIL-09).
#
# Not registered in ctest; run manually against a connected DL16 with the
# fixture PWM0→CH0 and PWM1→CH1 wired and grounded (SPEC §8 fixture).
#
# Usage:
#   tests/hil/run_gate2.sh [output-dir]
# Environment overrides:
#   ATK_CLI      atk-cli binary        (default: <repo>/build/release/atk-cli)
#   ATK_DEVICE   USB port path         (default: 1-2)
#   ATK_HIL_OUT  output directory      (default: mktemp -d, never inside the repo)
#   HIL_CC       C compiler used to build the HIL-07 LD_PRELOAD USB-call counter
#                (default: first available of cc, gcc, clang)
#
# The script talks to the device only through atk-cli. It never issues
# bootloader / firmware-update / MCU-restart opcodes (REQ-PROTO-07) and never
# calls reset; the only persistent state it creates is the PWM configuration,
# and both channels are disabled again on exit (including on early abort).
# No capture artifacts are written inside the repository.

set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CLI="${ATK_CLI:-$ROOT/build/release/atk-cli}"
DEV="${ATK_DEVICE:-1-2}"

OUT="${1:-${ATK_HIL_OUT:-}}"
if [ -z "$OUT" ]; then
    OUT="$(mktemp -d /tmp/atk-gate2.XXXXXX)"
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

# jget <json-file> <dotted.path> — print a JSON value ("a.b.0.c" style),
# exit non-zero when the path is missing. Dict keys may be numeric strings.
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

# dev_field <json-file> <field> — device entry whose usb_path == DEV (else devices.0).
dev_field() {
    python3 - "$1" "$2" "$DEV" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
devs = d.get("devices", [])
pick = None
for dev in devs:
    if dev.get("usb_path") == sys.argv[3]:
        pick = dev
        break
if pick is None and devs:
    pick = devs[0]
if pick is None:
    sys.exit(1)
v = pick.get(sys.argv[2])
if v is None:
    sys.exit(1)
if v is True:
    print("true")
elif v is False:
    print("false")
else:
    print(v)
PY
}

# within_pct <value> <nominal> <pct> — |value − nominal| ≤ pct% of nominal.
within_pct() {
    awk -v v="$1" -v n="$2" -v p="$3" 'BEGIN {
        d = v - n; if (d < 0) d = -d;
        lim = n * p / 100;
        exit (d <= lim + 1e-9) ? 0 : 1
    }' 2>/dev/null
}

# has_edge <inspect-json> <ch> <rising|falling> <max_abs_ns>
# prints the first matching edge and exits 0 when found within |t_ns| ≤ limit.
has_edge() {
    python3 - "$1" "$2" "$3" "$4" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
ch = int(sys.argv[2])
want = sys.argv[3]
lim = int(sys.argv[4])
for e in d.get("edges", []):
    if e.get("ch") == ch and e.get("dir") == want and abs(int(e.get("t_ns", 0))) <= lim:
        print("t_ns=%s ch=%s dir=%s" % (e.get("t_ns"), e.get("ch"), e.get("dir")))
        sys.exit(0)
sys.exit(1)
PY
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
# pwm_hz <freq-arg> — decimal Hz for suffix args like 100k / 1k / 10M.
pwm_hz() {
    local f="${1%[kKmMgG]}"
    local s="${1#${f}}"
    case "$s" in
        k|K) printf '%s000\n' "$f" ;;
        m|M) printf '%s000000\n' "$f" ;;
        g|G) printf '%s000000000\n' "$f" ;;
        *) printf '%s\n' "$f" ;;
    esac
}

# pwm_set <tag> <ch> <freq> <duty> — enable a PWM channel and VERIFY the device
# actually outputs the configured frequency via a quick 2M-sample stream probe;
# rewrite (disable→enable) up to 3 times until verified. Motivation: the DL16
# intermittently corrupts a PWM channel after repeated reconfiguration — high
# register stays exact while the period register shortens (DL16_PROTOCOL.md
# §12「PWM 一次性异常」; recurred 2026-12-03 during Gate 3 round 3, §12.5, and
# again in run_gate2.sh HIL-03: 1 kHz → 1015.6 Hz with duty 50.78%). It
# recovers on a fresh enable; verification keeps every frequency judgment
# downstream of pwm_set (HIL-02/03/05/06/08/09) honest.
pwm_set() {
    local tag="$1" ch="$2" freq="$3" duty="$4"
    local want
    want="$(pwm_hz "$freq")"
    local attempt=1 got vtag
    while [ "$attempt" -le 3 ]; do
        pwm_off "$tag-d" "$ch"
        if [ "$RC" -ne 0 ]; then
            bad "pwm$ch disable exit 0 (pre-enable hygiene)"
        fi
        run_cli "$tag" pwm --ch "$ch" --freq "$freq" --duty "$duty" --enable --device "$DEV" --json
        json_line "$LOGS/$tag.out" pwm.actual_freq_hz pwm.actual_duty_pct
        vtag="$tag-v$attempt"
        run_cli "$vtag" capture --out "$OUT/$vtag.bin" --mode stream --rate 20M \
            --samples 2M --channels "$ch" --summary --device "$DEV" --json
        if [ "$RC" -ne 0 ]; then
            bad "fixture probe capture exit 0 (pwm$ch attempt $attempt)"
            return 1
        fi
        got="$(jget "$LOGS/$vtag.out" "summary.$ch.freq_hz_median" 2>/dev/null || echo missing)"
        printf '  fixture verify: pwm%s freq_hz_median=%s (want %s)\n' "$ch" "$got" "$want"
        if within_pct "$got" "$want" 0; then
            if [ "$attempt" -gt 1 ]; then
                printf '  WARN: pwm%s recovered on attempt %s (device PWM period-register anomaly; see DL16_PROTOCOL.md §12/§12.5)\n' "$ch" "$attempt"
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

# pwm_off <tag> <ch>
pwm_off() {
    run_cli "$1" pwm --ch "$2" --disable --device "$DEV" --json
}

# Hil-02 assertion set (reused by HIL-08 follow-up). Assumes PWM0 = 100 kHz/30%.
hil02_capture_and_checks() {
    local tag="$1"
    local bin="$OUT/$tag.bin"
    run_cli "$tag" capture --out "$bin" --rate 20M --samples 1M --channels 0 \
        --trigger 0:rising --pre-trigger 10 --device "$DEV" --json
    eqchk "capture exit 0" "$RC" 0
    json_line "$LOGS/$tag.out" result.triggered result.trigger_source \
        result.trigger_sample_index result.captured_samples result.elapsed_ms \
        config.rle_enabled
    eqchk "trigger_source == hardware" \
        "$(jget "$LOGS/$tag.out" result.trigger_source 2>/dev/null || echo missing)" "hardware"
    eqchk "trigger_sample_index == 100000" \
        "$(jget "$LOGS/$tag.out" result.trigger_sample_index 2>/dev/null || echo missing)" "100000"

    run_cli "$tag-stats" stats --in "$bin" --channels 0 --json
    eqchk "stats exit 0" "$RC" 0
    local f d
    f="$(jget "$LOGS/$tag-stats.out" channels.0.freq_hz_median 2>/dev/null || echo missing)"
    d="$(jget "$LOGS/$tag-stats.out" channels.0.duty_pct_median 2>/dev/null || echo missing)"
    printf '  stats: freq_hz_median=%s duty_pct_median=%s\n' "$f" "$d"
    if within_pct "$f" 100000 1; then
        ok "CH0 freq 100 kHz within 1% ($f Hz)"
    else
        bad "CH0 freq 100 kHz within 1% (got: $f Hz)"
    fi
    if within_pct "$d" 30 2; then
        ok "CH0 duty 30% within 2% ($d %)"
    else
        bad "CH0 duty 30% within 2% (got: $d %)"
    fi

    run_cli "$tag-inspect" inspect --in "$bin" --from -1us --to 1us --channels 0 --json
    eqchk "inspect exit 0" "$RC" 0
    local edge
    if edge="$(has_edge "$LOGS/$tag-inspect.out" 0 rising 50)"; then
        ok "CH0 rising edge at t=0 ±50 ns ($edge)"
    else
        bad "no CH0 rising edge within ±50 ns of t=0"
    fi
}

# build_usb_counter — compile the HIL-07 LD_PRELOAD library that counts
# libusb calls (open / claim / submit / control / bulk / interrupt ...).
# Used instead of usbmon (needs root) or strace (not installed here): the
# counter proves that invalid-argument runs never open the device and never
# put a frame on the bus. Prints the .so path on success.
build_usb_counter() {
    local ccbin="${HIL_CC:-}"
    if [ -z "$ccbin" ]; then
        local c
        for c in cc gcc clang; do
            if command -v "$c" >/dev/null 2>&1; then
                ccbin="$c"
                break
            fi
        done
    fi
    [ -n "$ccbin" ] || return 1
    local src="$OUT/usb_count.c"
    local so="$OUT/usb_count.so"
    cat >"$src" <<'EOF'
/* HIL-07 audit aid: counts atk-cli's libusb entry points via LD_PRELOAD. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct libusb_context libusb_context;
typedef struct libusb_device libusb_device;
typedef struct libusb_device_handle libusb_device_handle;
typedef struct libusb_transfer libusb_transfer;

static unsigned long c_open, c_open_vidpid, c_claim, c_release;
static unsigned long c_submit, c_cancel, c_control, c_bulk, c_interrupt;

static void usb_count_dump(void) __attribute__((destructor));
static void usb_count_dump(void) {
    const char *path = getenv("HIL_USB_COUNT_FILE");
    FILE *f;
    if (path == NULL || path[0] == '\0') return;
    f = fopen(path, "w");
    if (f == NULL) return;
    fprintf(f, "open=%lu\nopen_vidpid=%lu\nclaim=%lu\nrelease=%lu\n"
               "submit=%lu\ncancel=%lu\ncontrol=%lu\nbulk=%lu\ninterrupt=%lu\n",
            c_open, c_open_vidpid, c_claim, c_release,
            c_submit, c_cancel, c_control, c_bulk, c_interrupt);
    fclose(f);
}

#define RESOLVE(name, failval)                                               \
    static void *real_##name;                                                \
    if (real_##name == NULL) {                                               \
        real_##name = dlsym(RTLD_NEXT, #name);                               \
        if (real_##name == NULL) return failval;                             \
    }

int libusb_open(libusb_device *dev, libusb_device_handle **handle) {
    ++c_open;
    RESOLVE(libusb_open, -99)
    return ((int (*)(libusb_device *, libusb_device_handle **))real_libusb_open)(dev, handle);
}

libusb_device_handle *libusb_open_device_with_vid_pid(libusb_context *ctx,
                                                      uint16_t vendor_id,
                                                      uint16_t product_id) {
    ++c_open_vidpid;
    RESOLVE(libusb_open_device_with_vid_pid, NULL)
    return ((libusb_device_handle *(*)(libusb_context *, uint16_t, uint16_t))
            real_libusb_open_device_with_vid_pid)(ctx, vendor_id, product_id);
}

int libusb_claim_interface(libusb_device_handle *handle, int interface_number) {
    ++c_claim;
    RESOLVE(libusb_claim_interface, -99)
    return ((int (*)(libusb_device_handle *, int))real_libusb_claim_interface)(handle, interface_number);
}

int libusb_release_interface(libusb_device_handle *handle, int interface_number) {
    ++c_release;
    RESOLVE(libusb_release_interface, -99)
    return ((int (*)(libusb_device_handle *, int))real_libusb_release_interface)(handle, interface_number);
}

int libusb_submit_transfer(libusb_transfer *transfer) {
    ++c_submit;
    RESOLVE(libusb_submit_transfer, -99)
    return ((int (*)(libusb_transfer *))real_libusb_submit_transfer)(transfer);
}

int libusb_cancel_transfer(libusb_transfer *transfer) {
    ++c_cancel;
    RESOLVE(libusb_cancel_transfer, -99)
    return ((int (*)(libusb_transfer *))real_libusb_cancel_transfer)(transfer);
}

int libusb_control_transfer(libusb_device_handle *handle, uint8_t request_type,
                            uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                            unsigned char *data, uint16_t wLength, unsigned int timeout) {
    ++c_control;
    RESOLVE(libusb_control_transfer, -99)
    return ((int (*)(libusb_device_handle *, uint8_t, uint8_t, uint16_t, uint16_t,
                     unsigned char *, uint16_t, unsigned int))real_libusb_control_transfer)
        (handle, request_type, bRequest, wValue, wIndex, data, wLength, timeout);
}

int libusb_bulk_transfer(libusb_device_handle *handle, unsigned char endpoint,
                         unsigned char *data, int length, int *transferred,
                         unsigned int timeout) {
    ++c_bulk;
    RESOLVE(libusb_bulk_transfer, -99)
    return ((int (*)(libusb_device_handle *, unsigned char, unsigned char *, int,
                     int *, unsigned int))real_libusb_bulk_transfer)
        (handle, endpoint, data, length, transferred, timeout);
}

int libusb_interrupt_transfer(libusb_device_handle *handle, unsigned char endpoint,
                              unsigned char *data, int length, int *transferred,
                              unsigned int timeout) {
    ++c_interrupt;
    RESOLVE(libusb_interrupt_transfer, -99)
    return ((int (*)(libusb_device_handle *, unsigned char, unsigned char *, int,
                     int *, unsigned int))real_libusb_interrupt_transfer)
        (handle, endpoint, data, length, transferred, timeout);
}
EOF
    "$ccbin" -shared -fPIC -O1 -o "$so" "$src" || return 1
    printf '%s\n' "$so"
}

# counts_all_zero <count-file> — true iff file exists and every counter is 0.
counts_all_zero() {
    [ -s "$1" ] || return 1
    local k v
    for k in open open_vidpid claim release submit cancel control bulk interrupt; do
        v="$(grep -o "^$k=[0-9]*" "$1" 2>/dev/null | head -1 | cut -d= -f2)"
        [ "${v:-}" = "0" ] || return 1
    done
    return 0
}

# ------------------------------------------------------------- environment ---

printf 'atk-cli: %s\n' "$CLI"
printf 'output:  %s\n' "$OUT"
printf 'device:  USB port %s (fixture: PWM0→CH0, PWM1→CH1, common ground)\n' "$DEV"

command -v python3 >/dev/null 2>&1 || die "python3 is required for JSON assertions"
[ -x "$CLI" ] || die "atk-cli is not executable: $CLI (override with ATK_CLI)"

# Always disable both PWM channels when the script exits (also on die()).
CLEANED=0
cleanup_pwm() {
    [ "$CLEANED" -eq 0 ] || return 0
    CLEANED=1
    "$CLI" pwm --ch 0 --disable --device "$DEV" --json >/dev/null 2>&1
    printf 'cleanup: pwm0 --disable rc=%s\n' "$?"
    "$CLI" pwm --ch 1 --disable --device "$DEV" --json >/dev/null 2>&1
    printf 'cleanup: pwm1 --disable rc=%s\n' "$?"
}
trap cleanup_pwm EXIT

begin_case "HIL-01" "list --json: device identification vs sysfs"
run_cli h01 list --json
eqchk "list exit 0" "$RC" 0
json_line "$LOGS/h01.out" devices.0.model devices.0.level devices.0.usb_path \
    devices.0.mcu_fw devices.0.fpga_fw devices.0.usb devices.0.accessible
eqchk "model == DL16" "$(dev_field "$LOGS/h01.out" model 2>/dev/null || echo missing)" "DL16"
eqchk "level == 0 (普通版)" "$(dev_field "$LOGS/h01.out" level 2>/dev/null || echo missing)" "0"
USB_PATH="$(dev_field "$LOGS/h01.out" usb_path 2>/dev/null || echo missing)"
SYSFS="/sys/bus/usb/devices/$USB_PATH"
if [ "$USB_PATH" != "missing" ] && [ -r "$SYSFS/idVendor" ] && [ -r "$SYSFS/idProduct" ]; then
    ok "usb_path $USB_PATH exists in /sys/bus/usb/devices/"
    eqchk "sysfs idVendor == 1a86" "$(cat "$SYSFS/idVendor")" "1a86"
    eqchk "sysfs idProduct == ffcc" "$(cat "$SYSFS/idProduct")" "ffcc"
else
    bad "usb_path $USB_PATH not found under /sys/bus/usb/devices/"
fi
end_case

# ---------------------------------------------------------------- HIL-02 ---

begin_case "HIL-02" "PWM0 100 kHz/30%; hardware rising-edge trigger, pre-trigger 10%"
pwm_set h02-pwm 0 100k 30
chk "pwm enable exit 0" "$RC"
hil02_capture_and_checks h02
end_case

# ---------------------------------------------------------------- HIL-03 ---

begin_case "HIL-03" "AND trigger 0:falling,1:high; PWM1→CH1 re-check; AND counter-proof"
# (a) PWM1→CH1 connectivity re-confirmation (records for DL16_PROTOCOL §12).
pwm_set h03-pwm1 1 1k 50
chk "pwm1 enable exit 0" "$RC"
run_cli h03-p1cap capture --out "$OUT/h03_p1.bin" --rate 20M --samples 1M \
    --channels 1 --trigger none --device "$DEV" --json
chk "PWM1-only capture exit 0" "$RC"
run_cli h03-p1stats stats --in "$OUT/h03_p1.bin" --channels 1 --json
eqchk "PWM1 stats exit 0" "$RC" 0
P1F="$(jget "$LOGS/h03-p1stats.out" channels.1.freq_hz_median 2>/dev/null || echo missing)"
P1D="$(jget "$LOGS/h03-p1stats.out" channels.1.duty_pct_median 2>/dev/null || echo missing)"
printf '  stats: CH1 freq_hz_median=%s duty_pct_median=%s\n' "$P1F" "$P1D"
if within_pct "$P1F" 1000 1; then
    ok "PWM1→CH1 connected: CH1 freq 1 kHz within 1% ($P1F Hz)"
else
    bad "PWM1→CH1 connected: CH1 freq 1 kHz within 1% (got: $P1F Hz)"
fi
if within_pct "$P1D" 50 2; then
    ok "PWM1→CH1 connected: CH1 duty 50% within 2% ($P1D %)"
else
    bad "PWM1→CH1 connected: CH1 duty 50% within 2% (got: $P1D %)"
fi

# (b) Main AND capture: CH0 falling ∧ CH1 high, both PWMs on.
pwm_set h03-pwm0 0 50k 50
chk "pwm0 enable exit 0" "$RC"
run_cli h03 capture --out "$OUT/h03.bin" --rate 20M --samples 1M --channels 0,1 \
    --trigger 0:falling,1:high --pre-trigger 10 --device "$DEV" --json
eqchk "AND capture exit 0" "$RC" 0
json_line "$LOGS/h03.out" result.triggered result.trigger_source \
    result.trigger_sample_index result.captured_samples result.elapsed_ms
eqchk "AND capture trigger_source == hardware" \
    "$(jget "$LOGS/h03.out" result.trigger_source 2>/dev/null || echo missing)" "hardware"
eqchk "AND capture trigger_sample_index == 100000" \
    "$(jget "$LOGS/h03.out" result.trigger_sample_index 2>/dev/null || echo missing)" "100000"
run_cli h03-inspect inspect --in "$OUT/h03.bin" --from -1us --to 1us --channels 0,1 --json
eqchk "AND inspect exit 0" "$RC" 0
E3="$(has_edge "$LOGS/h03-inspect.out" 0 falling 50 || true)"
if [ -n "$E3" ]; then
    ok "t=0 ±50 ns CH0 falling ($E3)"
else
    bad "no CH0 falling edge within ±50 ns of t=0"
fi
eqchk "AND levels_at_t0 CH1 == 1" \
    "$(jget "$LOGS/h03-inspect.out" levels_at_t0.1 2>/dev/null || echo missing)" "1"

# (c) AND counter-proof: PWM1 off → CH1 constant 0 → 1:high unsatisfiable.
pwm_off h03-pwm1off 1
chk "pwm1 disable exit 0" "$RC"
run_cli h03-c0 capture --out "$OUT/h03_c0.bin" --rate 20M --samples 1M --channels 0,1 \
    --trigger none --device "$DEV" --json
chk "constant-0 confirmation capture exit 0" "$RC"
run_cli h03-c0stats stats --in "$OUT/h03_c0.bin" --channels 1 --json
eqchk "constant-0 stats exit 0" "$RC" 0
C0E="$(jget "$LOGS/h03-c0stats.out" channels.1.edges 2>/dev/null || echo missing)"
C0L="$(jget "$LOGS/h03-c0stats.out" channels.1.idle_level 2>/dev/null || echo missing)"
printf '  stats: CH1 edges=%s idle_level=%s\n' "$C0E" "$C0L"
eqchk "CH1 constant 0: edges == 0" "$C0E" "0"
eqchk "CH1 constant 0: idle_level == 0" "$C0L" "0"
run_cli h03-andto capture --out "$OUT/h03_and_to.bin" --rate 20M --samples 1M \
    --channels 0,1 --trigger 0:falling,1:high --pre-trigger 10 --timeout-ms 1500 \
    --device "$DEV" --json
json_line "$LOGS/h03-andto.out" error.code
eqchk "AND unsatisfiable (0:falling,1:high) exits 4" "$RC" 4
eqchk "AND timeout error.code == TRIGGER_TIMEOUT" \
    "$(jget "$LOGS/h03-andto.out" error.code 2>/dev/null || echo missing)" "TRIGGER_TIMEOUT"
printf '  AND timeout elapsed: %s ms\n' "$LAST_MS"
run_cli h03-andlow capture --out "$OUT/h03_and_low.bin" --rate 20M --samples 1M \
    --channels 0,1 --trigger 0:falling,1:low --pre-trigger 10 --device "$DEV" --json
eqchk "AND satisfiable (0:falling,1:low) exits 0" "$RC" 0
run_cli h03-andlow-inspect inspect --in "$OUT/h03_and_low.bin" --from -1us --to 1us \
    --channels 0,1 --json
eqchk "0:falling,1:low inspect exit 0" "$RC" 0
E3L="$(has_edge "$LOGS/h03-andlow-inspect.out" 0 falling 50 || true)"
if [ -n "$E3L" ]; then
    ok "0:falling,1:low: t=0 ±50 ns CH0 falling ($E3L)"
else
    bad "0:falling,1:low: no CH0 falling edge within ±50 ns of t=0"
fi
eqchk "0:falling,1:low: levels_at_t0 CH1 == 0" \
    "$(jget "$LOGS/h03-andlow-inspect.out" levels_at_t0.1 2>/dev/null || echo missing)" "0"
end_case

# ----------------------------------------------------------- HIL-04 / 05 ---

HIL04_OK=1
HIL05_OK=1
printf '\n===== HIL-04 / HIL-05 : trigger timeout → immediate re-capture, 5 rounds =====\n'
for i in 1 2 3 4 5; do
    # HIL-04: PWM0 off, unsatisfiable rising trigger, 1500 ms timeout.
    pwm_off "h04-pwmoff-r$i" 0
    [ "$RC" -eq 0 ] || { printf '  FAIL  HIL-04 r%d pwm0 disable (rc=%s)\n' "$i" "$RC"; HIL04_OK=0; }
    run_cli "h04-r$i" capture --out "$OUT/h04_r$i.bin" --rate 20M --samples 1M \
        --channels 0 --trigger 0:rising --pre-trigger 10 --timeout-ms 1500 \
        --device "$DEV" --json
    json_line "$LOGS/h04-r$i.out" error.code
    if [ "$RC" -eq 4 ]; then
        printf '  PASS  HIL-04 r%d exit 4 (TRIGGER_TIMEOUT), %s ms\n' "$i" "$LAST_MS"
    else
        printf '  FAIL  HIL-04 r%d exit 4 (got: %s, %s ms)\n' "$i" "$RC" "$LAST_MS"
        HIL04_OK=0
    fi
    if [ "$(jget "$LOGS/h04-r$i.out" error.code 2>/dev/null || echo missing)" = "TRIGGER_TIMEOUT" ]; then
        printf '  PASS  HIL-04 r%d error.code == TRIGGER_TIMEOUT\n' "$i"
    else
        printf '  FAIL  HIL-04 r%d error.code == TRIGGER_TIMEOUT\n' "$i"
        HIL04_OK=0
    fi
    if [ "$LAST_MS" -ge 1500 ] && [ "$LAST_MS" -le 3500 ]; then
        printf '  PASS  HIL-04 r%d elapsed %s ms in [1500, 3500]\n' "$i" "$LAST_MS"
    else
        printf '  FAIL  HIL-04 r%d elapsed %s ms outside [1500, 3500]\n' "$i" "$LAST_MS"
        HIL04_OK=0
    fi
    LEFT="$(leftover_count "$OUT/h04_r$i.bin")"
    if [ "$LEFT" -eq 0 ]; then
        printf '  PASS  HIL-04 r%d no .bin/.meta.json/.tmp leftovers\n' "$i"
    else
        printf '  FAIL  HIL-04 r%d %s leftover file(s)\n' "$i" "$LEFT"
        HIL04_OK=0
    fi

    # HIL-05: no replug, no reset — enable PWM0 10 kHz and capture immediately.
    pwm_set "h05-pwm-r$i" 0 10k 50
    [ "$RC" -eq 0 ] || { printf '  FAIL  HIL-05 r%d pwm enable (rc=%s)\n' "$i" "$RC"; HIL05_OK=0; }
    run_cli "h05-r$i" capture --out "$OUT/h05_r$i.bin" --rate 20M --samples 1M \
        --channels 0 --trigger 0:rising --pre-trigger 10 --device "$DEV" --json
    json_line "$LOGS/h05-r$i.out" result.triggered result.trigger_source \
        result.trigger_sample_index result.captured_samples result.elapsed_ms
    if [ "$RC" -eq 0 ]; then
        printf '  PASS  HIL-05 r%d exit 0\n' "$i"
    else
        printf '  FAIL  HIL-05 r%d exit 0 (got: %s)\n' "$i" "$RC"
        HIL05_OK=0
    fi
    T5="$(jget "$LOGS/h05-r$i.out" result.trigger_sample_index 2>/dev/null || echo missing)"
    if [ "$T5" = "100000" ]; then
        printf '  PASS  HIL-05 r%d trigger_sample_index == pre (100000)\n' "$i"
    else
        printf '  FAIL  HIL-05 r%d trigger_sample_index == pre (got: %s)\n' "$i" "$T5"
        HIL05_OK=0
    fi
    run_cli "h05-r$i-inspect" inspect --in "$OUT/h05_r$i.bin" --from -1us --to 1us \
        --channels 0 --json
    E5="$(has_edge "$LOGS/h05-r$i-inspect.out" 0 rising 50 || true)"
    if [ -n "$E5" ]; then
        printf '  PASS  HIL-05 r%d t=0 ±50 ns CH0 rising (%s)\n' "$i" "$E5"
    else
        printf '  FAIL  HIL-05 r%d no CH0 rising within ±50 ns of t=0\n' "$i"
        HIL05_OK=0
    fi
    run_cli "h05-r$i-stats" stats --in "$OUT/h05_r$i.bin" --channels 0 --json
    F5="$(jget "$LOGS/h05-r$i-stats.out" channels.0.freq_hz_median 2>/dev/null || echo missing)"
    if within_pct "$F5" 10000 1; then
        printf '  PASS  HIL-05 r%d CH0 freq 10 kHz within 1%% (%s Hz)\n' "$i" "$F5"
    else
        printf '  FAIL  HIL-05 r%d CH0 freq 10 kHz within 1%% (got: %s Hz)\n' "$i" "$F5"
        HIL05_OK=0
    fi
done
if [ "$HIL04_OK" -eq 0 ]; then
    printf -- '=> HIL-04 FAIL\n'; SUMMARY+=("HIL-04  FAIL"); FAIL_COUNT=$((FAIL_COUNT + 1))
else
    printf -- '=> HIL-04 PASS (5/5 rounds)\n'; SUMMARY+=("HIL-04  PASS"); PASS_COUNT=$((PASS_COUNT + 1))
fi
if [ "$HIL05_OK" -eq 0 ]; then
    printf -- '=> HIL-05 FAIL\n'; SUMMARY+=("HIL-05  FAIL"); FAIL_COUNT=$((FAIL_COUNT + 1))
else
    printf -- '=> HIL-05 PASS (5/5 rounds)\n'; SUMMARY+=("HIL-05  PASS"); PASS_COUNT=$((PASS_COUNT + 1))
fi

# ---------------------------------------------------------------- HIL-06 ---

begin_case "HIL-06" "PWM0 10 MHz/50%; 250 MHz, 2M samples, defaults (ch 0-15, no trigger)"
pwm_set h06-pwm 0 10M 50
chk "pwm enable exit 0" "$RC"
run_cli h06 capture --out "$OUT/h06.bin" --rate 250M --samples 2M --device "$DEV" --json
eqchk "capture exit 0" "$RC" 0
json_line "$LOGS/h06.out" result.triggered result.trigger_sample_index \
    result.captured_samples result.elapsed_ms config.rle_enabled
eqchk "triggered == false" \
    "$(jget "$LOGS/h06.out" result.triggered 2>/dev/null || echo missing)" "false"
eqchk "trigger_sample_index == 0" \
    "$(jget "$LOGS/h06.out" result.trigger_sample_index 2>/dev/null || echo missing)" "0"
if grep -q '"trigger_source"' "$LOGS/h06.out"; then
    bad "JSON must not contain trigger_source for --trigger none"
else
    ok "JSON has no trigger_source field"
fi
run_cli h06-stats stats --in "$OUT/h06.bin" --channels 0 --json
eqchk "stats exit 0" "$RC" 0
F6="$(jget "$LOGS/h06-stats.out" channels.0.freq_hz_median 2>/dev/null || echo missing)"
D6="$(jget "$LOGS/h06-stats.out" channels.0.duty_pct_median 2>/dev/null || echo missing)"
printf '  stats: CH0 freq_hz_median=%s duty_pct_median=%s\n' "$F6" "$D6"
if within_pct "$F6" 10000000 1; then
    ok "CH0 freq 10 MHz within 1% ($F6 Hz)"
else
    bad "CH0 freq 10 MHz within 1% (got: $F6 Hz)"
fi
if within_pct "$D6" 50 5; then
    ok "CH0 duty 50% within 5% ($D6 %)"
else
    bad "CH0 duty 50% within 5% (got: $D6 %)"
fi
end_case

# ---------------------------------------------------------------- HIL-07 ---

begin_case "HIL-07" "invalid args → exit 2, never opens device / sends frames"
USB_SO="$(build_usb_counter)" || die "HIL-07 needs a C compiler (cc/gcc/clang) for the LD_PRELOAD USB-call counter; none found"
printf 'usb-call counter: %s\n' "$USB_SO"
# Positive control: a real `list` must be intercepted (open ≥ 1), proving the
# counter actually interposes libusb. strace is not installed and usbmon needs
# root; this LD_PRELOAD counter is the auditable equivalent (same method as
# the 2026-12-02 first round).
rm -f "$LOGS/h07-ctrl.count"
HIL_USB_COUNT_FILE="$LOGS/h07-ctrl.count" LD_PRELOAD="$USB_SO" \
    "$CLI" list --json >"$LOGS/h07-ctrl.out" 2>"$LOGS/h07-ctrl.err"
CTRL_RC=$?
CTRL_OPEN="$(grep -o '^open=[0-9]*' "$LOGS/h07-ctrl.count" 2>/dev/null | head -1 | cut -d= -f2)"
printf 'positive control: list rc=%s, %s\n' "$CTRL_RC" "$(tr '\n' ' ' <"$LOGS/h07-ctrl.count" 2>/dev/null || echo 'no counts')"
if [ -n "${CTRL_OPEN:-}" ] && [ "$CTRL_OPEN" -ge 1 ]; then
    ok "counter interposes libusb (list open=$CTRL_OPEN)"
else
    bad "counter interposes libusb (list open=${CTRL_OPEN:-none}; LD_PRELOAD not effective)"
fi

run_h07() { # run_h07 <tag> [args...] — counted capture run with invalid args
    local tag="$1"
    shift
    rm -f "$LOGS/$tag.count"
    printf 'cmd:'
    printf ' %q' "$CLI" capture --out "$OUT/h07_$tag.bin" --device "$DEV" --json "$@"
    printf '\n'
    HIL_USB_COUNT_FILE="$LOGS/$tag.count" LD_PRELOAD="$USB_SO" \
        "$CLI" capture --out "$OUT/h07_$tag.bin" --device "$DEV" --json "$@" \
        >"$LOGS/$tag.out" 2>"$LOGS/$tag.err"
    RC=$?
    json_line "$LOGS/$tag.out" error.code
    eqchk "[$tag] exit 2" "$RC" 2
    if counts_all_zero "$LOGS/$tag.count"; then
        ok "[$tag] no libusb open/claim/submit/transfer calls"
    else
        bad "[$tag] device access detected ($(tr '\n' ' ' <"$LOGS/$tag.count" 2>/dev/null || echo 'no count file'))"
    fi
}
run_h07 ch16     --rate 20M --samples 1M --channels 16
run_h07 rate300  --rate 300M --samples 1M
run_h07 rate500  --rate 500M --samples 1M
run_h07 edges2   --rate 20M --samples 1M --channels 0,1 --trigger 0:rising,1:falling
run_h07 chan0tr1 --rate 20M --samples 1M --channels 0 --trigger 1:rising
run_h07 thr6     --rate 20M --samples 1M --threshold 6
run_h07 pre95    --rate 20M --samples 1M --pre-trigger 95
run_h07 samp50   --rate 20M --samples 50
end_case

# ---------------------------------------------------------------- HIL-08 ---

begin_case "HIL-08" "SIGINT during long capture → exit 7, no leftovers, then HIL-02"
pwm_set h08-pwm 0 10k 50
chk "pwm enable exit 0" "$RC"
T0="$(now_ms)"
printf 'cmd:'
printf ' %q' "$CLI" capture --out "$OUT/h08.bin" --rate 20M --samples 60M \
    --channels 0-15 --trigger none --device "$DEV" --json
printf '\n'
"$CLI" capture --out "$OUT/h08.bin" --rate 20M --samples 60M \
    --channels 0-15 --trigger none --device "$DEV" --json \
    >"$LOGS/h08.out" 2>"$LOGS/h08.err" &
H08_PID=$!
sleep 0.8
H08_STATE="$(ps -o stat= -p "$H08_PID" 2>/dev/null || true)"
case "$H08_STATE" in
    Z*|"") bad "capture process still running 0.8 s after launch (state: ${H08_STATE:-gone})" ;;
    *) ok "capture process still running 0.8 s after launch (state: $H08_STATE)" ;;
esac
kill -INT "$H08_PID" 2>/dev/null
wait "$H08_PID"
H08_RC=$?
H08_MS="$(( $(now_ms) - T0 ))"
printf 'rc=%s  %s ms (launch → exit)\n' "$H08_RC" "$H08_MS"
eqchk "SIGINT → exit 7" "$H08_RC" "7"
LEFT8="$(leftover_count "$OUT/h08.bin")"
eqchk "no .bin/.meta.json/.tmp leftovers" "$LEFT8" "0"
# Follow-up must be a full HIL-02 pass (proves clean state after SIGINT).
pwm_set h08-fu-pwm 0 100k 30
chk "pwm enable exit 0" "$RC"
hil02_capture_and_checks h08fu
end_case

# ---------------------------------------------------------------- HIL-09 ---

begin_case "HIL-09" "RLE on: 100M samples, 16 channels, PWM0 1 kHz"
pwm_set h09-pwm 0 1k 50
chk "pwm enable exit 0" "$RC"
run_cli h09 capture --out "$OUT/h09.bin" --rate 20M --samples 100M --channels 0-15 \
    --rle on --device "$DEV" --json
eqchk "capture exit 0" "$RC" 0
json_line "$LOGS/h09.out" result.triggered result.trigger_sample_index \
    result.captured_samples result.elapsed_ms config.rle_enabled
eqchk "rle_enabled == true" \
    "$(jget "$LOGS/h09.out" config.rle_enabled 2>/dev/null || echo missing)" "true"
eqchk "trigger_sample_index == 0" \
    "$(jget "$LOGS/h09.out" result.trigger_sample_index 2>/dev/null || echo missing)" "0"
run_cli h09-stats stats --in "$OUT/h09.bin" --channels 0 --json
eqchk "stats exit 0" "$RC" 0
F9="$(jget "$LOGS/h09-stats.out" channels.0.freq_hz_median 2>/dev/null || echo missing)"
D9="$(jget "$LOGS/h09-stats.out" channels.0.duty_pct_median 2>/dev/null || echo missing)"
printf '  stats: CH0 freq_hz_median=%s duty_pct_median=%s\n' "$F9" "$D9"
if within_pct "$F9" 1000 1; then
    ok "CH0 freq 1 kHz within 1% ($F9 Hz)"
else
    bad "CH0 freq 1 kHz within 1% (got: $F9 Hz)"
fi
if within_pct "$D9" 50 2; then
    ok "CH0 duty 50% within 2% ($D9 %)"
else
    bad "CH0 duty 50% within 2% (got: $D9 %)"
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
