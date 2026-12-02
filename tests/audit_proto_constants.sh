#!/usr/bin/env bash
# tests/audit_proto_constants.sh — SPEC §9「协议真实性」可复现审计（Gate 3 C8）。
#
# 用法: tests/audit_proto_constants.sh [repo-root]   # 默认取本脚本的上两级目录
#
# 规则（全部满足才退出 0；stdout 输出全部常量→出处清单作为 §9 审计证据）:
#   R1  src/proto/provisional.hpp 不得包含任何 constexpr（Gate 3 后必须为空占位）。
#   R2  src/proto 每一个 constexpr 命名常量都必须可溯源，满足其一：
#         a) 行内（含续行）或紧邻上方的连续注释块引用 DL16_PROTOCOL.md / SPEC / REQ-*；
#         b) 显式标注为非协议常量（「非协议」「纯数学」「纯单位」——纯单位换算/数学定标）；
#         c) 初始化表达式引用其它 k_* 常量（溯源继承自被引用的已溯源常量）。
#   R3  src/proto 中引用的每个 DL16_PROTOCOL.md §N[.M] 与 SPEC §N[.M] 小节号
#       必须存在于对应文档；REQ-* 需求编号必须出现在 docs/SPEC.md。
#   R4  src/ 与 tests/ 不含 bootloader / 固件升级 / MCU 重启指令码字面量
#       （REQ-PROTO-07；0x81 读版本允许）。全仓无排除项，扫描覆盖 src/ 与 tests/。
#       精确命令: grep -rnE '0x8[02-6]([^0-9a-fA-F]|$)' src tests

set -u

ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
PROTO="$ROOT/src/proto"
SPEC="$ROOT/docs/SPEC.md"
PROTO_DOC="$ROOT/docs/DL16_PROTOCOL.md"

fail=0
for f in "$PROTO_DOC" "$SPEC"; do
    [ -r "$f" ] || { printf 'FATAL: missing %s\n' "$f"; exit 2; }
done
[ -d "$PROTO" ] || { printf 'FATAL: missing %s\n' "$PROTO"; exit 2; }

esc_dots() { printf '%s' "$1" | sed 's/\./\\./g'; }

# ---------------------------------------------------------------- R1: provisional.hpp 为空 ---
pconst="$(grep -n 'constexpr' "$PROTO/provisional.hpp" 2>/dev/null)"
if [ -n "$pconst" ]; then
    printf 'R1 FAIL: provisional.hpp must not contain constexpr:\n%s\n' "$pconst"
    fail=1
else
    printf 'R1 OK: provisional.hpp has no constexpr (empty placeholder)\n'
fi

# ------------------------------------------------ R2: 每个 constexpr k_* 常量可溯源 ---
printf '\nR2 constant provenance listing (constexpr named constants in src/proto):\n'
declare -a UNTRACED=()
while IFS= read -r file; do
    total=$(wc -l < "$file")
    lineno=0
    while IFS= read -r line; do
        lineno=$((lineno + 1))
        # 只看命名常量声明（k_*）；constexpr 函数无 k_ 前缀，自然跳过。
        printf '%s' "$line" | grep -qE 'constexpr' || continue
        # 提取被声明的常量名（k_* 后跟 = 或 {；跳过模板参数/枚举等非声明位置）。
        name="$(printf '%s' "$line" | grep -oE '\bk_[a-z0-9_]+[[:space:]]*(=|\{)' | head -1             | sed 's/[[:space:]]*=\{0,1\}$//')"
        [ -n "$name" ] || continue
        # 声明折行（行尾无分号）时把下一行纳入出处检查。
        ctx="$line"
        if ! printf '%s' "$line" | grep -q ';'; then
            if [ "$lineno" -lt "$total" ]; then
                ctx="$ctx $(sed -n "$((lineno + 1))p" "$file")"
            fi
        fi
        # a) 行内/续行出处注记
        if printf '%s' "$ctx" | grep -qE 'DL16_PROTOCOL\.md|\bSPEC\b|REQ-[A-Z]+-|§[0-9]|非协议|纯数学|纯单位'; then
            src="(inline)"
        else
            # b) 上方连续注释块
            blk=""
            i=$((lineno - 1))
            while [ "$i" -ge 1 ]; do
                prev="$(sed -n "${i}p" "$file")"
                printf '%s' "$prev" | grep -qE '^\s*//' || break
                blk="$prev $blk"
                i=$((i - 1))
            done
            if printf '%s' "$blk" | grep -qE 'DL16_PROTOCOL\.md|\bSPEC\b|REQ-[A-Z]+-|§[0-9]|非协议|纯数学|纯单位'; then
                src="(comment above)"
            elif printf '%s' "${ctx#*$name}" | grep -qE '\bk_[a-z0-9_]+'; then
                # c) 派生量：引用其它 k_* 常量，溯源继承
                src="(derived from $(printf '%s' "${ctx#*$name}" | grep -oE '\bk_[a-z0-9_]+' | head -1))"
            else
                src="UNTRACED"
                UNTRACED+=("$file:$lineno:$name")
            fi
        fi
        printf '  %s:%d  %-40s %s\n' "${file#"$ROOT"/}" "$lineno" "$name" "$src"
    done < "$file"
done < <(find "$PROTO" -maxdepth 1 \( -name '*.cpp' -o -name '*.hpp' \) | sort)
if [ "${#UNTRACED[@]}" -gt 0 ]; then
    printf 'R2 FAIL: %d untraced constant(s):\n' "${#UNTRACED[@]}"
    for u in "${UNTRACED[@]}"; do printf '  %s\n' "$u"; done
    fail=1
else
    printf 'R2 OK: every constexpr named constant in src/proto is traced\n'
fi

# ------------------------------------------------- R3: 引用的小节号/需求编号存在 ---
printf '\nR3 cross-reference check (cited sections must exist):\n'
r3fail=0
while IFS= read -r sec; do
    pat="$(esc_dots "$sec")"
    if ! grep -qE "^#{2,3} ${pat}( |\\.|$)" "$PROTO_DOC"; then
        printf 'R3 FAIL: DL16_PROTOCOL.md §%s cited in src/proto but no such heading\n' "$sec"
        r3fail=1
    fi
done < <(grep -rhoE 'DL16_PROTOCOL\.md §[0-9]+(\.[0-9]+)?' "$PROTO" \
          | grep -oE '[0-9]+(\.[0-9]+)?$' | sort -u)
while IFS= read -r sec; do
    pat="$(esc_dots "$sec")"
    if ! grep -qE "^#{2,3} ${pat}( |\\.|$)" "$SPEC"; then
        printf 'R3 FAIL: SPEC §%s cited in src/proto but no such heading\n' "$sec"
        r3fail=1
    fi
done < <(grep -rhoE 'SPEC §[0-9]+(\.[0-9]+)?' "$PROTO" \
          | grep -oE '[0-9]+(\.[0-9]+)?$' | sort -u)
# 裸 §N（简写引用）：至少在一份文档中存在对应小节
while IFS= read -r sec; do
    pat="$(esc_dots "$sec")"
    if ! grep -qE "^#{2,3} ${pat}( |\.|$)" "$PROTO_DOC" \
       && ! grep -qE "^#{2,3} ${pat}( |\.|$)" "$SPEC"; then
        printf 'R3 FAIL: §%s cited in src/proto but no heading in either doc\n' "$sec"
        r3fail=1
    fi
done < <(grep -rhoE '§[0-9]+(\.[0-9]+)?' "$PROTO" \
          | grep -oE '[0-9]+(\.[0-9]+)?$' | sort -u)
while IFS= read -r req; do
    if ! grep -q "$req" "$SPEC"; then
        printf 'R3 FAIL: %s cited in src/proto but not found in SPEC\n' "$req"
        r3fail=1
    fi
done < <(grep -rhoE 'REQ-(PROTO|ARCH|CLI|HAL|STOR|LIC)-[0-9]+' "$PROTO" | sort -u)
if [ "$r3fail" -eq 0 ]; then
    printf 'R3 OK: all cited §/REQ targets exist in the docs\n'
else
    fail=1
fi

# ------------------------------------- R4: 禁用指令码字面量（REQ-PROTO-07 设备安全）---
printf '\nR4 forbidden-opcode literal scan (bootloader/firmware-update/MCU-restart opcodes must not appear):\n'
hits="$(grep -rnE '0x8[02-6]([^0-9a-fA-F]|$)' "$ROOT/src" "$ROOT/tests" 2>/dev/null)"
if [ -n "$hits" ]; then
    printf 'R4 FAIL:\n%s\n' "$hits"
    fail=1
else
    printf 'R4 OK: no forbidden opcode literal in src/ or tests/\n'
    printf '  exact command: grep -rnE '"'"'0x8[02-6]([^0-9a-fA-F]|$)'"'"' src tests\n'
fi

printf '\n'
if [ "$fail" -eq 0 ]; then
    printf 'audit_proto_constants: OK\n'
    exit 0
fi
printf 'audit_proto_constants: FAILED\n'
exit 1
