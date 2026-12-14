#!/usr/bin/env bash
# ============================================================================
# run_regression.sh —— JadeightCompiler/tests 全量回归 + 与 C++ j8run 对拍
# ============================================================================
# 对每个 tests/t*.j8：
#   1. j8c 编成 .bc（-O0 / -O2）
#   2. C 版 jadeightc 运行，输出与同名 .expected 逐字节比对（cmp）
#   3. 同时跑 C++ 版 j8run，去掉首行 banner 后与 C 版输出逐字节对拍，并比较退出码
#   4. 额外覆盖 --externs 路径：j8c -emit-externs 生成清单 → jadeightc --externs
#
# 用法: tools/run_regression.sh        （J8C / J8RUN / TESTS_DIR 可覆盖）
# ============================================================================
set -u
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
TESTS="${TESTS_DIR:-$ROOT/../JadeightCompiler/tests}"
J8C="${J8C:-$ROOT/../JadeightCompiler/build/j8c}"
J8RUN="${J8RUN:-$ROOT/../JadeightCompiler/build/j8run}"
CVM="$ROOT/build/jadeightc"

if [ ! -x "$CVM" ]; then
    cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release >/dev/null || exit 2
    cmake --build "$ROOT/build" --target jadeightc -j"$(nproc)" >/dev/null || exit 2
fi
if [ ! -x "$J8C" ]; then
    echo "run_regression: 找不到 j8c: $J8C" >&2
    exit 2
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

pass=0; fail=0
cpp_same=0; cpp_diff=0
ext_pass=0; ext_fail=0

for src in "$TESTS"/*.j8; do
    [ -f "$src" ] || continue
    base="$(basename "$src" .j8)"
    exp="$TESTS/$base.expected"
    [ -f "$exp" ] || continue
    run_args=()
    if [ -f "$TESTS/$base.threads" ]; then
        run_args+=(--threads "$(head -1 "$TESTS/$base.threads")")
    fi
    for opt in 0 2; do
        bc="$TMP/$base-O$opt.bc"
        if ! "$J8C" "$src" -o "$bc" -O$opt 2>"$TMP/err"; then
            echo "FAIL $base -O$opt：j8c 编译失败（$(head -1 "$TMP/err")）"
            fail=$((fail + 1)); continue
        fi
        timeout 120 "$CVM" "$bc" "${run_args[@]}" >"$TMP/out" 2>"$TMP/cerr"
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "FAIL $base -O$opt：jadeightc 退出码 $rc（$(head -1 "$TMP/cerr")）"
            fail=$((fail + 1))
        elif cmp -s "$TMP/out" "$exp"; then
            pass=$((pass + 1))
        else
            echo "FAIL $base -O$opt：与 .expected 不一致"
            diff "$TMP/out" "$exp" | head -6
            fail=$((fail + 1))
        fi
        if [ -x "$J8RUN" ]; then
            timeout 120 "$J8RUN" "$bc" "${run_args[@]}" 2>"$TMP/jerr" >"$TMP/jfull"
            rcc=$?
            tail -n +2 "$TMP/jfull" | grep -v '^j8run: registered extern' >"$TMP/cppout"
            if [ $rcc -eq $rc ] && cmp -s "$TMP/out" "$TMP/cppout"; then
                cpp_same=$((cpp_same + 1))
            else
                echo "FAIL $base -O$opt：与 C++ j8run 对拍不一致（rc $rc vs $rcc）"
                diff "$TMP/out" "$TMP/cppout" | head -6
                cpp_diff=$((cpp_diff + 1))
            fi
        fi
        # ---- --externs 路径 ----
        if "$J8C" "$src" -o "$bc" -O$opt -emit-externs "$TMP/ext.txt" >/dev/null 2>&1 &&
           [ -s "$TMP/ext.txt" ]; then
            timeout 120 "$CVM" "$bc" --externs "$TMP/ext.txt" "${run_args[@]}" \
                >"$TMP/eout" 2>"$TMP/eerr"
            erc=$?
            if [ $erc -eq $rc ] && cmp -s "$TMP/eout" "$TMP/out"; then
                ext_pass=$((ext_pass + 1))
            else
                echo "FAIL $base -O$opt：--externs 路径输出与无 manifest 不一致"
                diff "$TMP/eout" "$TMP/out" | head -6
                ext_fail=$((ext_fail + 1))
            fi
        fi
    done
done

echo
echo "===== 回归（.expected 逐字节）：$pass 通过 / $fail 失败 ====="
echo "===== 与 C++ j8run 对拍：$cpp_same 一致 / $cpp_diff 不一致 ====="
echo "===== --externs 路径：$ext_pass 通过 / $ext_fail 失败 ====="
[ $fail -eq 0 ] && [ $cpp_diff -eq 0 ] && [ $ext_fail -eq 0 ]
