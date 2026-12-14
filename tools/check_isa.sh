#!/usr/bin/env bash
# ============================================================================
# check_isa.sh —— ISA 零漂移对比脚本
# ============================================================================
# 构建 tools/isa_dump.cpp（同时 include ../../Jadeight2ReWrite/isa.hpp 与 ../../isa_c.h），
# 逐项对比 opcode / TypeDesc / 长度表 / 模块格式，并留下人类可读的真值 dump。
#
# 用法: tools/check_isa.sh              （BUILD_DIR 可覆盖，默认 build）
# ============================================================================
set -u
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
BUILD="${BUILD_DIR:-$ROOT/build}"

if ! cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release >/dev/null; then
    echo "check_isa: cmake configure 失败" >&2
    exit 2
fi
if ! cmake --build "$BUILD" --target isa_dump -j"$(nproc)" >/dev/null; then
    echo "check_isa: isa_dump 构建失败" >&2
    exit 2
fi

mkdir -p "$ROOT/build"
"$BUILD/isa_dump" --dump > "$ROOT/build/isa_truth_dump.txt"
"$BUILD/isa_dump"
rc=$?
if [ $rc -eq 0 ]; then
    echo "check_isa: isa.hpp ↔ isa_c.h 零漂移（真值 dump 见 build/isa_truth_dump.txt）"
fi
exit $rc
