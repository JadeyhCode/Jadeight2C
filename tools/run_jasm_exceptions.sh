#!/usr/bin/env bash
# ============================================================================
# run_jasm_exceptions.sh —— 手写 .jasm 的异常语义对拍（C 版 vs C++ 版）
# ============================================================================
# 用 JadeightAbstractionCode/build/jasm 汇编 tools/exception_jasm/*.jasm，
# 分别用 C 版 jadeightc 与 C++ 版 j8run 运行，比较：
#   stdout（j8run 首行 banner 去掉）、stderr（把程序名前缀归一化成 RUN:）、退出码
# 覆盖：捕获（除零 + THROW + TRY_END 正常路径）/ 未捕获 THROW / 未捕获除零 / 跨函数展开。
#
# 用法: tools/run_jasm_exceptions.sh     （JASM / J8RUN 可覆盖）
# ============================================================================
set -u
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
JASM="${JASM:-$ROOT/../JadeightAbstractionCode/build/jasm}"
J8RUN="${J8RUN:-$ROOT/../JadeightCompiler/build/j8run}"
CVM="$ROOT/build/jadeightc"
FIX="$ROOT/tools/exception_jasm"

if [ ! -x "$CVM" ]; then
    cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release >/dev/null || exit 2
    cmake --build "$ROOT/build" --target jadeightc -j"$(nproc)" >/dev/null || exit 2
fi
for exe in "$JASM" "$J8RUN"; do
    if [ ! -x "$exe" ]; then
        echo "run_jasm_exceptions: 找不到 $exe" >&2
        exit 2
    fi
done

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

norm_err() { sed -e 's/^j8run:/RUN:/' -e 's/^jadeightc:/RUN:/' "$1"; }

pass=0; fail=0
for src in "$FIX"/*.jasm; do
    [ -f "$src" ] || continue
    base="$(basename "$src" .jasm)"
    bc="$TMP/$base.bc"
    if ! "$JASM" "$src" -o "$bc" >"$TMP/asm.out" 2>"$TMP/asm.err"; then
        echo "FAIL $base：jasm 汇编失败（$(head -1 "$TMP/asm.err")）"
        fail=$((fail + 1)); continue
    fi
    ext_args=()
    if [ -f "$FIX/$base.ext" ]; then ext_args=(--externs "$FIX/$base.ext"); fi
    timeout 60 "$CVM" "$bc" "${ext_args[@]}" >"$TMP/c.out" 2>"$TMP/c.err"; rc=$?
    timeout 60 "$J8RUN" "$bc" "${ext_args[@]}" >"$TMP/j.full" 2>"$TMP/j.err"; rj=$?
    # 去 banner；stdout 不再用 grep（grep 会改变无结尾换行的最后一行）；
    # stderr 里两边的 extern 注册诊断措辞不同（C 版 registered extern[i]，j8run extern[i]），都过滤掉
    tail -n +2 "$TMP/j.full" >"$TMP/j.out"
    norm_err "$TMP/c.err" | grep -v 'extern\[' >"$TMP/c.err.n"
    norm_err "$TMP/j.err" | grep -v 'extern\[' >"$TMP/j.err.n"
    if [ $rc -eq $rj ] && cmp -s "$TMP/c.out" "$TMP/j.out" && cmp -s "$TMP/c.err.n" "$TMP/j.err.n"; then
        pass=$((pass + 1))
        printf '  PASS %-24s rc=%d stdout=%d bytes stderr=%d bytes\n' "$base" "$rc" \
            "$(wc -c <"$TMP/c.out")" "$(wc -c <"$TMP/c.err")"
    else
        fail=$((fail + 1))
        echo "FAIL $base：与 C++ j8run 不一致（rc $rc vs $rj）"
        diff "$TMP/c.out" "$TMP/j.out" | head -6
        diff "$TMP/c.err.n" "$TMP/j.err.n" | head -6
    fi
done

echo
echo "===== 手写 .jasm 异常对拍：$pass 通过 / $fail 失败 ====="
[ $fail -eq 0 ]
