# Jadeight2C —— Jadeight 字节码虚拟机 ISA v3 的 C11 重写

把 [`Jadeight2ReWrite/Jadeight2.cpp`](../Jadeight2ReWrite/Jadeight2.cpp)（C++ / 模板 JIT / std::thread）
重写成 C11：同一份 ISA v3、同一种模块格式、同一套执行语义，行为与 C++ 版几乎完全等效。
**JIT 不移植**（`jit.hpp` 是 x86-64 模板机器码，不适合 C 版）。

> 本目录是本次改动的唯一写入范围。`Jadeight2ReWrite/`、`JadeightCompiler/`、
> `JadeightAbstractionCode/`、`JadeightPoject/` 只被读取，未做任何修改。

## 文件清单

| 文件 | 说明 |
|---|---|
| `isa_c.h` | ISA v3 的 C11 镜像：opcode(71)、TypeDesc、`td*`、`opName`/`tdName`、`instrLen`/`opLenFixed`、模块格式 v3（magic `J3BC`）+ 序列化/反序列化 |
| `vm.h` | `Manager` / `save` / `Frame` / `Handler` / `Thread` / `Process` / `VM` / `externFn` 与全部 API |
| `vm.c` | 模块装载（mmap 只读 + 3×`OP_TRAP` 哨兵 + mprotect）、computed-goto 解释器、线程/进程/原子、extern/libffi、`DL_REG`/`DL_CALL`、异常展开 |
| `main.c` | CLI `jadeightc <file.bc> [--externs manifest] [--lib path] [--threads N] [--selftest]` |
| `selftest.c` | C++ 版 43 项自测中**除 JIT 外**的 17 项逐项移植 + 20 项异常语义自测（共 37 项） |
| `CMakeLists.txt` | `-std=c11 -O2 -Wall`；链接 `ffi`、`pthread`、`m`、`dl` |
| `tools/isa_dump.cpp` | ISA 零漂移检查器：同进程 include `../../Jadeight2ReWrite/isa.hpp` 与 `isa_c.h`，逐项对照 |
| `tools/check_isa.sh` | 构建并运行 isa_dump，产出真值 dump（`build/isa_truth_dump.txt`） |
| `tools/difftest.c` | 差分测试器：随机字节码 → C 版 vs C++ `j8run` 逐字节对拍 |
| `tools/run_regression.sh` | `JadeightCompiler/tests/*.j8` × `-O0/-O2` 回归 + 与 `j8run` 对拍 + `--externs` 路径 |
| `tools/run_jasm_exceptions.sh` | 手写 `.jasm` 异常/间接跳转/extern 夹具的 C vs C++ 对拍 |
| `tools/run_lib_test.sh` | `--lib` + `--externs` 路径：编译共享库 `foo_lib.c`，与 `j8run` 对拍 |
| `tools/exception_jasm/*.jasm` | 9 个夹具（捕获/未捕获/跨函数展开/除零/JMP_IND/未注册 extern/DL_REG） |

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

产物：`build/jadeightc`（运行器）、`build/isa_dump`（ISA 对照）、`build/difftest`（差分测试）。

标准库 `.so` 的编译期默认路径为 `../JadeightCompiler/build/libj8std.so`，可用
`cmake -S . -B build -DJ8_STDLIB_LIB=/path/libj8std.so` 覆盖；运行时也可用环境变量
`J8_STDLIB_LIB` 指定（两者都存在的路径都会被尝试 dlopen）。

## 用法

```bash
build/jadeightc prog.bc                        # 跑模块的 entryFunc
build/jadeightc prog.bc --threads 4            # SPMD（j8run 同款）
build/jadeightc prog.bc --externs ext.txt      # j8c -emit-externs 产出的清单
build/jadeightc prog.bc --lib ./libfoo.so      # 额外共享库（缺省 dlsym + libc.so.6）
build/jadeightc --selftest                     # 自测
```

stdout 只输出程序本身的输出（**不打印 banner**，`registered extern` 诊断走 stderr），
因此可以直接与 `.expected` 逐字节 `cmp`。

## 精确复刻的语义（踩过坑的点）

1. `SCOPE_POP` 先读 `scope[depth-1]` 再减 depth。
2. `CALL`/`CALL_IND`/`RET` 用每线程帧栈：被调帧基址 = 调用者 `CALL` 时的 `stackPtr`；
   `RET` 还原 sp/scopeDepth/R14/R15/fnBase；`frameFloor` 是重入解释器时的下界；
   `CALL_IND` 目标取**寄存器**；`JMP_IND` 落点重算 fnBase。
3. `LOAD`/`STORE` 的 `mode0` = 槽本身，`mode1` = 以槽内指针为目标。
4. `MOVI`/`PUSH_IMM` 立即数宽度 = `tdBytes(td)`（`ptr` 8 字节），有符号窄类型符号扩展。
5. 整数 `DIV`/`REM` 除零 → 抛异常（负数 min/-1 的特例与 C++ 一致）；浮点除零保持 IEEE。
6. 异常三件套：`TRY_BEGIN` 压处理器帧（retP/fnBase/sp/scopeDepth/R14/R15/frames.size()），
   `THROW` 从码流取 NUL 结尾消息，`TRY_END` 弹出；展开时弹处理器 → 弹帧到记录深度 →
   恢复 sp/scopeDepth/R14/R15/fnBase → 跳 retP；`RET` 弹掉 `frameDepth > frames.size()` 的残留处理器；
   没有处理器 → stderr `jadeight: uncaught error: <msg>`，线程置非法、退出码 3。
7. `ATOMIC_ADD` 返回**旧值**（测试里每轮重置加数）；`GET_ADDRS` 压 code/size&/Thread\*/Manager\* 四个 u64。
8. 数据栈扩容修正仍指向旧栈的 `R14`/`R15`。

另外与 C++ 版逐字一致：`withIntType`/`withFpType` 的**接受集合**（含 `TD_PTR`，带 EXT 位的非法
TD 一律 TRAP）、`CVT` 的 `long double` 中间值、`COUT` 的 `%g` 格式、`EXTERN_CALL`/`DL_CALL` 在
签名/函数缺失时**抛异常**（C++ 版在 2026-12-12 17:59 的修订加的两个 guard，本版已跟进）。

## 不移植的部分

- `jit.hpp`、任何 C++ 模板 / `OP_JIT_SUBMIT`(0x85) / `OP_JIT_COMPILE`(0x86) / `OP_CALL_NATIVE`(0x87)。
  这三条在 C 版里打印 `jadeight: unsupported instruction: <name> (JIT not ported in the C VM)`
  到 stderr，线程置非法、退出码 1（j8c 生成的程序不会出现它们）。`JMP_IND` 正常实现。

## 验证（数字均为本机实跑）

| 项目 | 命令 | 结果 |
|---|---|---|
| ISA 零漂移 | `build/isa_dump` | **5239 项检查，0 项不一致**（opcode 71 项、TD/名称/长度全 256×、编码器长度 70 条、模块格式交叉序列化） |
| 自测 | `build/jadeightc --selftest` | **37 项，失败 0** = C++ 43 项中除 JIT 外 17 项 + 新增异常语义 20 项 |
| 回归（`JadeightCompiler/tests/*.j8` × `-O0/-O2`） | `tools/run_regression.sh` | **96/96 与 `.expected` 逐字节一致** |
| 与 C++ `j8run` 对拍 | `tools/run_regression.sh` | **96/96 输出 + 退出码一致** |
| `--externs` 路径 | `tools/run_regression.sh` | **96/96**（含 `t10_atomic --threads 4`，manifest 由 `j8c -emit-externs` 生成） |
| 手写 `.jasm` 对拍 | `tools/run_jasm_exceptions.sh` | **9/9**（捕获 / 未捕获 THROW / 未捕获除零 / 跨函数展开 / JMP_IND / 未注册 EXTERN_CALL、DL_CALL / DL_REG+DL_CALL） |
| 差分测试 | `build/difftest build/jadeightc ../JadeightCompiler/build/j8run 500 <seed>` | 4 个种子共 **2000 个随机程序，0 处不一致**（stdout/stderr/退出码） |
| `--lib` 路径 | `tools/run_lib_test.sh` | **1/1**（共享库 extern `foo_lib(41)=42`，与 `j8run` 一致） |

`tools/check_isa.sh` 生成的 `build/isa_truth_dump.txt` 是 isa.hpp 侧的真值 dump（opcode 数值/长度、TD 属性、模块布局）。

## 已知差异（都不影响程序输出）

1. **不打印 banner**；`registered extern[i]` 走 stderr（j8run 走 stdout）。这是任务要求。
2. **未捕获错误的 stderr 第二行**：`jadeightc: program exited abnormally (trap)` vs
   `j8run: program exited abnormally (trap)`（只有程序名前缀不同，首行 `jadeight: uncaught error: …` 逐字节相同）。
3. **JIT**：三条 JIT 指令不支持（见上）；`--jit` 开关不提供。
4. `std::atomic_ref` → C11 `__atomic_*`（seq_cst），`std::vector` → 可增长数组，`std::thread` → `pthread`；
   这些实现细节不改变可观察行为。
5. ~~`dl_reg` 内建签名串问题~~（**已修复，2026-12**）：ISA 约定 `DL_REG` 的 `sigOff` 直接指向帧内
   签名字节（手写 `.jasm` 夹具如此）。j8c 的 `dl_reg` 内建原先把字符串指针压进槽再传槽偏移，
   两个 VM 都读到非字符串 → `idx=-1`。现由编译器把签名字节内联压进调用作用域并传其偏移（VM 语义不变）；
   `t51_dl_reg` 在 `j8run` 解释器/JIT 与 `jadeightc` 均通过。

## 对照的参考版本

**历史快照**（移植时参考版本；md5 已随并行修改过时，仅作记录）：

| 文件 | md5 |
|---|---|
| `Jadeight2ReWrite/isa.hpp` | `4e23f6694c2633a385e24e3105a8b512`（71 条 opcode 注释版） |
| `Jadeight2ReWrite/Jadeight2.cpp` | `6baba06e2e7c463ac1eaa89181e9b83c`（含 EXTERN_CALL/DL_CALL 抛异常 guard） |
| `JadeightCompiler/build/j8run` | `9fb2e3328633dd001f8c5624a4c643ac` |
| `JadeightCompiler/build/j8c` | `1abb62f6b7f5dd63fd13fe78106aa9a1` |
| `JadeightAbstractionCode/build/jasm` | `1e7e3d802684a10a800665a09cb01e76` |

若 `isa.hpp`/`Jadeight2.cpp` 再变，先跑 `tools/check_isa.sh` 与 `tools/run_regression.sh` 复验。
