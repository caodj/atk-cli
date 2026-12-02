#!/usr/bin/env bash
# tests/quickref/run_quickref_examples.sh — docs/AGENT_QUICKREF.md 示例执行与覆盖率校验器
#
# 用法:
#   tests/quickref/run_quickref_examples.sh <offline|device|install|udev> [workdir]
#
# 环境变量:
#   ATK_CLI               被测 atk-cli 路径（默认 <repo>/build/release/atk-cli）
#   QUICKREF_FIXTURE_GEN  合成输入生成器路径（默认 <dirname(ATK_CLI)>/tests/quickref_gen_fixtures）
#   ATK_SIGROK_CLI        可选覆盖 sigrok-cli 路径（设为空串可测试无 sigrok-cli 时的 SKIP 语义）
#   ATK_QUICKREF_DOC      可选覆盖速查文档路径（默认 <repo>/docs/AGENT_QUICKREF.md）
#   ATK_QR_TIMEOUT        单块超时秒数（默认 install=600，其余=120）
#
# 契约:
#   - 按文档出现顺序依次在独立 bash 中执行带 `<!-- qr:<cat> id=<id> exit=<N> ... -->` 标记的
#     fenced 代码块（共享 workdir，不在脚本中复制或隐藏业务逻辑）。
#   - 覆盖率检查：文档中任何含 atk-cli / sigrok-cli / cmake / udevadm / "install " 的 fenced
#     代码块若缺少紧邻前一行的 qr 标记即判 FAIL。
#   - offline 模式在无 sigrok-cli 时，依赖 sigrok-cli 的块记为 SKIP（绝不记为 PASS），若无
#     FAIL 且存在 SKIP 则以 125 退出（与 ctest SKIP_RETURN_CODE 125 一致）。
#   - device 模式结束时（含失败/中断）始终关闭两路 PWM，且不向仓库内写入任何文件；
#     稳定性自证要求连续运行 3 次全部 PASS（期间不插拔、不手工 reset）。

set -u

usage() {
    printf 'usage: %s <offline|device|install|udev> [workdir]\n' "$0" >&2
    exit 2
}

[ "$#" -ge 1 ] && [ "$#" -le 2 ] || usage
MODE="$1"
case "$MODE" in
    offline|device|install|udev) ;;
    *) usage ;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
DOC="${ATK_QUICKREF_DOC:-$ROOT/docs/AGENT_QUICKREF.md}"
CLI="${ATK_CLI:-$ROOT/build/release/atk-cli}"
FIXTURE_GEN="${QUICKREF_FIXTURE_GEN:-$(dirname "$CLI")/tests/quickref_gen_fixtures}"

if [ "${ATK_SIGROK_CLI+set}" = "set" ]; then
    SIGROK_BIN="$ATK_SIGROK_CLI"
else
    SIGROK_BIN="$(command -v sigrok-cli 2>/dev/null || true)"
fi

if ! command -v python3 >/dev/null 2>&1; then
    printf 'FATAL: python3 is required\n' >&2
    exit 2
fi
[ -r "$DOC" ] || { printf 'FATAL: quickref doc not readable: %s\n' "$DOC" >&2; exit 2; }

USER_WORKDIR="${2:-}"
CREATED_TEMP=0
if [ -n "$USER_WORKDIR" ]; then
    WORKDIR="$USER_WORKDIR"
    mkdir -p "$WORKDIR"
else
    WORKDIR="$(mktemp -d "/tmp/atk-quickref-${MODE}.XXXXXX")"
    CREATED_TEMP=1
fi

cleanup() {
    local rc=$?
    if [ "$MODE" = "device" ] && [ -x "$CLI" ]; then
        "$CLI" pwm --ch 0 --disable --json >/dev/null 2>&1 || true
        "$CLI" pwm --ch 1 --disable --json >/dev/null 2>&1 || true
    fi
    if [ "$CREATED_TEMP" -eq 1 ] && [ -n "${WORKDIR:-}" ] && [ -d "$WORKDIR" ]; then
        rm -rf "$WORKDIR"
    fi
    exit "$rc"
}
trap cleanup EXIT

if [ "$MODE" = "offline" ]; then
    [ -x "$CLI" ] || { printf 'FATAL: atk-cli not executable: %s\n' "$CLI" >&2; exit 2; }
    [ -x "$FIXTURE_GEN" ] || { printf 'FATAL: fixture generator not executable: %s\n' "$FIXTURE_GEN" >&2; exit 2; }
    "$FIXTURE_GEN" "$WORKDIR"
    if [ "$?" -ne 0 ]; then
        printf 'FATAL: failed to generate offline fixtures in %s\n' "$WORKDIR" >&2
        exit 2
    fi
elif [ "$MODE" = "device" ]; then
    [ -x "$CLI" ] || { printf 'FATAL: atk-cli not executable: %s\n' "$CLI" >&2; exit 2; }
fi

export ATK_QR_ROOT="$ROOT"
export ATK_QR_DOC="$DOC"
export ATK_QR_MODE="$MODE"
export ATK_QR_WORKDIR="$WORKDIR"
export ATK_QR_CLI="$CLI"
export ATK_QR_SIGROK="$SIGROK_BIN"

python3 - <<'PY'
import os
import re
import subprocess
import sys

ROOT = os.environ["ATK_QR_ROOT"]
DOC = os.environ["ATK_QR_DOC"]
MODE = os.environ["ATK_QR_MODE"]
WORKDIR = os.environ["ATK_QR_WORKDIR"]
CLI = os.environ["ATK_QR_CLI"]
SIGROK = os.environ["ATK_QR_SIGROK"]

VALID_MODES = {"offline", "device", "install", "udev"}
MARKER_RE = re.compile(r"^<!--\s*qr:([a-z0-9_-]+)\s+(.*?)\s*-->$")
ATTR_RE = re.compile(
    r'([a-z_]+)=(?:"((?:\\.|[^"\\])*)"|\'([^\']*)\'|([^\s]+))'
)
CMD_TRIGGER_RE = re.compile(r"(?:atk-cli|sigrok-cli|cmake|udevadm|install )")


def unescape_double(val: str) -> str:
    return re.sub(r'\\(["\\])', r"\1", val)


def parse_marker(line: str, lineno: int):
    m = MARKER_RE.match(line.strip())
    if not m:
        return None
    category = m.group(1)
    rest = m.group(2)
    if category not in VALID_MODES:
        raise ValueError(f"line {lineno}: unknown qr category '{category}'")
    attrs = {"id": None, "exit": None, "expects": [], "requires": []}
    pos = 0
    while pos < len(rest):
        while pos < len(rest) and rest[pos].isspace():
            pos += 1
        if pos >= len(rest):
            break
        am = ATTR_RE.match(rest, pos)
        if not am:
            raise ValueError(f"line {lineno}: malformed qr attribute near: {rest[pos:]!r}")
        key = am.group(1)
        if am.group(2) is not None:
            val = unescape_double(am.group(2))
        elif am.group(3) is not None:
            val = am.group(3)
        else:
            val = am.group(4)
        pos = am.end()
        if key == "id":
            attrs["id"] = val
        elif key == "exit":
            attrs["exit"] = int(val)
        elif key == "expect":
            attrs["expects"].append(val)
        elif key == "requires":
            attrs["requires"].append(val)
        else:
            raise ValueError(f"line {lineno}: unknown qr attribute '{key}'")
    if not attrs["id"]:
        raise ValueError(f"line {lineno}: qr marker missing id")
    if attrs["exit"] is None:
        raise ValueError(f"line {lineno}: qr marker '{attrs['id']}' missing exit")
    return {"category": category, "line": lineno, **attrs}


def parse_doc(path: str):
    with open(path, encoding="utf-8") as fh:
        lines = fh.read().splitlines()

    blocks = []
    coverage_errors = []
    seen_ids = set()

    idx = 0
    while idx < len(lines):
        stripped = lines[idx].strip()
        if stripped.startswith("```"):
            open_line = idx + 1
            lang = stripped[3:].strip()
            prev_line = lines[idx - 1] if idx > 0 else ""
            marker = None
            if prev_line.strip().startswith("<!--") and "qr:" in prev_line:
                marker = parse_marker(prev_line, idx)
            body_lines = []
            idx += 1
            while idx < len(lines) and not lines[idx].strip().startswith("```"):
                body_lines.append(lines[idx])
                idx += 1
            if idx >= len(lines):
                raise ValueError(f"line {open_line}: unclosed fenced code block")
            body = "\n".join(body_lines)
            if marker is not None:
                if marker["id"] in seen_ids:
                    raise ValueError(f"line {marker['line']}: duplicate qr id '{marker['id']}'")
                seen_ids.add(marker["id"])
                blocks.append({**marker, "lang": lang, "body": body, "fence_line": open_line})
            else:
                if CMD_TRIGGER_RE.search(body):
                    first = next((l.strip() for l in body_lines if l.strip()), "")
                    coverage_errors.append(
                        f"line {open_line}: fenced block contains command token without qr marker: {first}"
                    )
        idx += 1

    return blocks, coverage_errors


def split_logical_commands(body: str):
    cmds = []
    buf = []
    for raw in body.splitlines():
        s = raw.strip()
        if not buf and (not s or s.startswith("#")):
            continue
        buf.append(raw)
        if not raw.rstrip().endswith("\\"):
            cmds.append("\n".join(buf))
            buf = []
    if buf:
        cmds.append("\n".join(buf))
    return cmds


def run_block(block, cwd: str, env: dict, timeout_s: int):
    expected_exit = block["exit"]
    body = block["body"]
    if expected_exit == 0:
        try:
            proc = subprocess.run(
                ["bash", "-eo", "pipefail", "-c", body],
                cwd=cwd,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=timeout_s,
            )
            return proc.returncode, proc.stdout, None
        except subprocess.TimeoutExpired as exc:
            out = exc.stdout if isinstance(exc.stdout, str) else (exc.stdout.decode("utf-8", "replace") if exc.stdout else "")
            return -1, out, f"command timed out after {timeout_s}s"

    cmds = split_logical_commands(body)
    if not cmds:
        return -1, "", "empty command block"
    combined = ""
    if len(cmds) > 1:
        setup_script = "\n".join(cmds[:-1])
        try:
            setup = subprocess.run(
                ["bash", "-eo", "pipefail", "-c", setup_script],
                cwd=cwd,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=timeout_s,
            )
        except subprocess.TimeoutExpired as exc:
            out = exc.stdout if isinstance(exc.stdout, str) else (exc.stdout.decode("utf-8", "replace") if exc.stdout else "")
            return -1, combined + out, f"preceding command timed out after {timeout_s}s"
        combined += setup.stdout
        if setup.returncode != 0:
            return setup.returncode, combined, f"preceding command failed with exit {setup.returncode}"
    try:
        final_proc = subprocess.run(
            ["bash", "-o", "pipefail", "-c", cmds[-1]],
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout_s,
        )
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout if isinstance(exc.stdout, str) else (exc.stdout.decode("utf-8", "replace") if exc.stdout else "")
        return -1, combined + out, f"command timed out after {timeout_s}s"
    combined += final_proc.stdout
    return final_proc.returncode, combined, None


def main():
    print(f"quickref runner: mode={MODE} doc={DOC} workdir={WORKDIR}")
    try:
        blocks, coverage_errors = parse_doc(DOC)
    except ValueError as exc:
        print(f"FAIL [parse]: {exc}")
        return 1

    if coverage_errors:
        for err in coverage_errors:
            print(f"FAIL [coverage]: {err}")
        print(f"SUMMARY: PASS=0 FAIL={len(coverage_errors)} SKIP=0 (coverage check failed)")
        return 1
    print(f"coverage check: OK ({len(blocks)} tagged command blocks in document)")

    selected = [b for b in blocks if b["category"] == MODE]
    if not selected:
        print(f"FAIL: no qr:{MODE} blocks found in {DOC}")
        return 1

    env = os.environ.copy()
    if MODE in ("offline", "device", "udev"):
        cli_dir = os.path.dirname(os.path.abspath(CLI))
        env["PATH"] = f"{cli_dir}:{env.get('PATH', '')}"
        if SIGROK:
            sigrok_dir = os.path.dirname(os.path.abspath(SIGROK))
            if sigrok_dir and sigrok_dir not in env["PATH"].split(":"):
                env["PATH"] = f"{env['PATH']}:{sigrok_dir}"
    elif MODE == "install":
        env["PREFIX"] = WORKDIR

    cwd = ROOT if MODE in ("install", "udev") else WORKDIR

    pass_count = 0
    fail_count = 0
    skip_count = 0

    default_timeout = 600 if MODE == "install" else 120
    timeout_s = int(os.environ.get("ATK_QR_TIMEOUT", str(default_timeout)))

    for block in selected:
        bid = block["id"]
        needs_sigrok = ("sigrok-cli" in block["requires"]) or ("sigrok-cli" in block["body"])
        print(f"\n--- [{MODE}] {bid} (line {block['fence_line']}) ---")
        print(block["body"])
        if MODE == "offline" and needs_sigrok and not SIGROK:
            print(f"result: SKIP (sigrok-cli not found)")
            skip_count += 1
            continue

        rc, output, setup_err = run_block(block, cwd, env, timeout_s)
        ok = True
        if setup_err is not None:
            print(f"  FAIL setup: {setup_err}")
            ok = False
        if rc != block["exit"]:
            print(f"  FAIL exit: got {rc}, want {block['exit']}")
            ok = False
        else:
            print(f"  exit: {rc} (expected {block['exit']}) OK")

        for needle in block["expects"]:
            if needle in output:
                print(f"  expect {needle!r}: MATCH")
            else:
                print(f"  expect {needle!r}: MISSING")
                ok = False

        if not ok:
            print("  --- captured output ---")
            print(output.rstrip())
            print("  -----------------------")
            print(f"result: FAIL ({bid})")
            fail_count += 1
        else:
            print(f"result: PASS ({bid})")
            pass_count += 1

    if MODE == "install" and fail_count == 0:
        installed = os.path.join(WORKDIR, "bin", "atk-cli")
        print(f"\n--- [install] verify installed binary: {installed} ---")
        for flag in ("--version", "--help"):
            proc = subprocess.run(
                [installed, flag],
                cwd=WORKDIR,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            first_line = proc.stdout.splitlines()[0] if proc.stdout.splitlines() else ""
            if proc.returncode == 0:
                print(f"  {installed} {flag}: exit 0 ({first_line}) PASS")
                pass_count += 1
            else:
                print(f"  {installed} {flag}: exit {proc.returncode} FAIL\n{proc.stdout}")
                fail_count += 1

    print(f"\nSUMMARY [{MODE}]: PASS={pass_count} FAIL={fail_count} SKIP={skip_count}")
    if fail_count > 0:
        return 1
    if MODE == "offline" and skip_count > 0:
        return 125
    return 0


sys.exit(main())
PY
