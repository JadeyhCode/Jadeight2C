#!/bin/sh
# 差分测试：C 虚拟机 vs C++ 解释器（j8run），随机字节码程序
# 用法: tools/run_difftest.sh [程序数] [种子]
set -e
cd "$(dirname "$0")/.."
J8RUN="${J8RUN:-$HOME/CLionProjects/JadeightCompiler/build/j8run}"
if [ ! -x "$J8RUN" ]; then echo "找不到 j8run: $J8RUN" >&2; exit 1; fi
WRAP=$(mktemp)
printf '#!/bin/sh\nexec %s "$@"\n' "$J8RUN" > "$WRAP"
chmod +x "$WRAP"
./build/difftest ./build/jadeightc "$WRAP" "${1:-200}" "${2:-71}"
rm -f "$WRAP"
