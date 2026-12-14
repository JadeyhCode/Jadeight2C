#!/usr/bin/env bash
# ============================================================================
# run_lib_test.sh —— --lib / --externs 路径对拍（外部共享库里的 extern）
# ============================================================================
# 编译 tools/lib_test/foo_lib.c 成 .so，用 j8c 编 foo_lib.j8，
# 分别用 C 版 jadeightc 与 C++ 版 j8run 以 --externs + --lib 运行并逐字节对拍。
#
# 用法: tools/run_lib_test.sh        （J8C / J8RUN 可覆盖）
# ============================================================================
set -u
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
J8C="${J8C:-$ROOT/../JadeightCompiler/build/j8c}"
J8RUN="${J8RUN:-$ROOT/../JadeightCompiler/build/j8run}"
CVM="$ROOT/build/jadeightc"
SRC="$ROOT/tools/lib_test"
OUT="$ROOT/build/lib_test"

if [ ! -x "$CVM" ]; then
    cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release >/dev/null || exit 2
    cmake --build "$ROOT/build" --target jadeightc -j"$(nproc)" >/dev/null || exit 2
fi
for exe in "$J8C" "$J8RUN"; do
    [ -x "$exe" ] || { echo "run_lib_test: 找不到 $exe" >&2; exit 2; }
done
mkdir -p "$OUT"
if ! gcc -shared -fPIC -O2 "$SRC/foo_lib.c" -o "$OUT/libfoo_lib.so"; then
    echo "run_lib_test: 共享库编译失败" >&2
    exit 2
fi
if ! "$J8C" "$SRC/foo_lib.j8" -o "$OUT/foo_lib.bc" -O0 >/dev/null; then
    echo "run_lib_test: j8c 编译失败" >&2
    exit 2
fi

timeout 60 "$CVM" "$OUT/foo_lib.bc" --externs "$SRC/foo_lib.ext" --lib "$OUT/libfoo_lib.so" \
    >"$OUT/c.out" 2>"$OUT/c.err"; rc=$?
timeout 60 "$J8RUN" "$OUT/foo_lib.bc" --externs "$SRC/foo_lib.ext" --lib "$OUT/libfoo_lib.so" \
    >"$OUT/j.full" 2>"$OUT/j.err"; rj=$?
tail -n +2 "$OUT/j.full" | grep -v 'registered extern' >"$OUT/j.out"

expect=$'4\n2'
if [ $rc -eq 0 ] && [ $rj -eq 0 ] && [ "$(cat "$OUT/c.out")" = "$expect" ] && cmp -s "$OUT/c.out" "$OUT/j.out"; then
    echo "===== --lib / --externs 对拍：1 通过 / 0 失败（输出 42，与 j8run 一致） ====="
    exit 0
fi
echo "===== --lib / --externs 对拍：0 通过 / 1 失败 ====="
echo "rc C=$rc C++=$rj"; echo "--- C stdout:"; cat "$OUT/c.out"; echo "--- C++ stdout:"; cat "$OUT/j.out"
echo "--- C stderr:"; cat "$OUT/c.err"; echo "--- C++ stderr:"; cat "$OUT/j.err"
exit 1
