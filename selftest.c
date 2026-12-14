/* ============================================================================
 * Jadeight2C / selftest.c —— C++ 版自测的 C11 移植（除 JIT 相关）+ 异常语义自测
 * ============================================================================
 * Jadeight2.cpp 的 main() 共 43 项 check：
 *   testMergedTypes 10 / testNativeFunctions 1 / testProcesses 2 / testThreads 1
 *   testScopeAndCallInd 2（+1 项 JIT）/ testJit 22 / testJitCompileBlob 3（全 JIT）
 *   testInstrLenTables 1
 * JIT 相关 26 项不移植（JIT_SUBMIT / JIT_COMPILE / CALL_NATIVE 在 C 版不支持）；
 * 其余 17 项逐项移植，另加 15 项异常语义自测（C++ 版没有异常自测）。
 * ========================================================================== */
#define _GNU_SOURCE
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vm.h"

/* ============================================================================
 * 迷你汇编器（对应 isa.hpp 的 Asm 编码器 / jadeight_asm.hpp 的落地格式）
 * ========================================================================== */
typedef struct Buf {
    uint8_t* b;
    size_t n;
    size_t cap;
} Buf;

static void* srealloc(void* p, size_t n) {
    void* q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "jadeight selftest: out of memory\n");
        abort();
    }
    return q;
}

static void bufInit(Buf* a) {
    a->b = NULL;
    a->n = 0;
    a->cap = 0;
}
static void bufFree(Buf* a) {
    free(a->b);
    bufInit(a);
}
static uint32_t here(const Buf* a) { return (uint32_t)a->n; }
static void raw(Buf* a, const void* p, size_t n) {
    if (a->n + n > a->cap) {
        size_t c = a->cap ? a->cap : 64;
        while (c < a->n + n) c *= 2;
        a->b = (uint8_t*)srealloc(a->b, c);
        a->cap = c;
    }
    memcpy(a->b + a->n, p, n);
    a->n += n;
}
static void u8(Buf* a, uint8_t v) { raw(a, &v, 1); }
static void u16(Buf* a, uint16_t v) {
    u8(a, (uint8_t)v);
    u8(a, (uint8_t)(v >> 8));
}
static void u32(Buf* a, uint32_t v) {
    u16(a, (uint16_t)v);
    u16(a, (uint16_t)(v >> 16));
}
static void u64(Buf* a, uint64_t v) {
    u32(a, (uint32_t)v);
    u32(a, (uint32_t)(v >> 32));
}
static void imm(Buf* a, uint8_t td, uint64_t v) {
    const uint8_t n = tdBytes(td);
    for (uint8_t i = 0; i < n; ++i) u8(a, (uint8_t)(v >> (8 * i)));
}
static void patchU32(Buf* a, uint32_t at, uint32_t v) {
    a->b[at] = (uint8_t)v;
    a->b[at + 1] = (uint8_t)(v >> 8);
    a->b[at + 2] = (uint8_t)(v >> 16);
    a->b[at + 3] = (uint8_t)(v >> 24);
}

static void op_(Buf* a, uint8_t o) { u8(a, o); }
static void typed(Buf* a, uint8_t o, uint8_t td) {
    op_(a, o);
    u8(a, td);
}
static void nop(Buf* a) { op_(a, OP_NOP); }
static void halt(Buf* a) { op_(a, OP_HALT); }
static void retOp(Buf* a) { op_(a, OP_RET); }
static void trapOp(Buf* a) { op_(a, OP_TRAP); }
static void jmpLabel(Buf* a, uint32_t l) {
    op_(a, OP_JMP);
    u32(a, l);
}
static void branchLabel(Buf* a, uint32_t l) {
    op_(a, OP_BRANCH);
    u32(a, l);
}
static void tryBegin(Buf* a, uint32_t l) {
    op_(a, OP_TRY_BEGIN);
    u32(a, l);
}
static void throwOp(Buf* a, uint32_t off) {
    op_(a, OP_THROW);
    u32(a, off);
}
static void tryEnd(Buf* a) { op_(a, OP_TRY_END); }
static void call(Buf* a, uint16_t fn, uint32_t argOff, uint32_t retOff) {
    op_(a, OP_CALL);
    u16(a, fn);
    u32(a, argOff);
    u32(a, retOff);
}
static void callInd(Buf* a, uint8_t reg, uint32_t argOff, uint32_t retOff) {
    op_(a, OP_CALL_IND);
    u8(a, reg);
    u32(a, argOff);
    u32(a, retOff);
}
static void stackInit(Buf* a, uint32_t size, uint32_t scopeSize) {
    op_(a, OP_STACK_INIT);
    u32(a, size);
    u32(a, scopeSize);
}
static void stackMove(Buf* a, uint32_t n) {
    op_(a, OP_STACK_MOVE);
    u32(a, n);
}
static void stackAlloc(Buf* a, uint64_t n) {
    op_(a, OP_STACK_ALLOC);
    u64(a, n);
}
static void scopePush(Buf* a) { op_(a, OP_SCOPE_PUSH); }
static void scopePop(Buf* a) { op_(a, OP_SCOPE_POP); }
static void movi(Buf* a, uint8_t td, uint8_t reg, uint64_t v) {
    op_(a, OP_MOVI);
    u8(a, td);
    u8(a, reg);
    imm(a, td, v);
}
static void mov(Buf* a, uint8_t dst, uint8_t src) {
    op_(a, OP_MOV);
    u8(a, dst);
    u8(a, src);
}
static void pushReg(Buf* a, uint8_t td, uint8_t reg) {
    op_(a, OP_PUSH_REG);
    u8(a, td);
    u8(a, reg);
}
static void popReg(Buf* a, uint8_t td, uint8_t reg) {
    op_(a, OP_POP_REG);
    u8(a, td);
    u8(a, reg);
}
static void pushImm(Buf* a, uint8_t td, uint64_t v) {
    op_(a, OP_PUSH_IMM);
    u8(a, td);
    imm(a, td, v);
}
static void load(Buf* a, uint8_t td, uint8_t reg, uint8_t mode, uint32_t off) {
    op_(a, OP_LOAD);
    u8(a, td);
    u8(a, reg);
    u8(a, mode);
    u32(a, off);
}
static void store(Buf* a, uint8_t td, uint8_t reg, uint8_t mode, uint32_t off) {
    op_(a, OP_STORE);
    u8(a, td);
    u8(a, reg);
    u8(a, mode);
    u32(a, off);
}
static void leaOp(Buf* a, uint8_t mode, uint32_t off) {
    op_(a, OP_LEA);
    u8(a, mode);
    u32(a, off);
}
static void newHeap(Buf* a, uint32_t off, uint64_t size) {
    op_(a, OP_NEW_HEAP);
    u32(a, off);
    u64(a, size);
}
static void delHeap(Buf* a, uint32_t off) {
    op_(a, OP_DEL_HEAP);
    u32(a, off);
}
static void newArray(Buf* a, uint64_t size, uint32_t off) {
    op_(a, OP_NEW_ARRAY);
    u64(a, size);
    u32(a, off);
}
static void freeArray(Buf* a, uint32_t off) {
    op_(a, OP_FREE_ARRAY);
    u32(a, off);
}
static void memcpyOp(Buf* a, uint8_t dm, uint64_t dOff, uint8_t sm, uint64_t sOff, uint64_t n) {
    op_(a, OP_MEMCPY);
    u8(a, dm);
    u64(a, dOff);
    u8(a, sm);
    u64(a, sOff);
    u64(a, n);
}
static void getAddrs(Buf* a) { op_(a, OP_GET_ADDRS); }
static void coutTd(Buf* a, uint8_t td) { typed(a, OP_COUT, td); }
static void getSystem(Buf* a) { op_(a, OP_GET_SYSTEM); }
static void funcAddr(Buf* a, uint16_t fn) {
    op_(a, OP_FUNC_ADDR);
    u16(a, fn);
}
static void cmp(Buf* a, uint8_t sub, uint8_t td) {
    op_(a, OP_CMP);
    u8(a, sub);
    u8(a, td);
}
static void cvt(Buf* a, uint8_t src, uint8_t dst) {
    op_(a, OP_CVT);
    u8(a, src);
    u8(a, dst);
}
static void atomicOp(Buf* a, uint8_t o, uint8_t td, uint8_t reg, uint8_t mode, uint32_t off) {
    op_(a, o);
    u8(a, td);
    u8(a, reg);
    u8(a, mode);
    u32(a, off);
}
static void threadSpawn(Buf* a, uint16_t fn, uint32_t argOff, uint32_t tidOutOff) {
    op_(a, OP_THREAD_SPAWN);
    u16(a, fn);
    u32(a, argOff);
    u32(a, tidOutOff);
}
static void threadJoin(Buf* a, uint32_t tidOff) {
    op_(a, OP_THREAD_JOIN);
    u32(a, tidOff);
}
static void threadExit(Buf* a) { op_(a, OP_THREAD_EXIT); }
static void threadSelf(Buf* a, uint32_t outOff) {
    op_(a, OP_THREAD_SELF);
    u32(a, outOff);
}
static void threadYield(Buf* a) { op_(a, OP_THREAD_YIELD); }
static void procSpawn(Buf* a, uint16_t fn, uint32_t argOff) {
    op_(a, OP_PROC_SPAWN);
    u16(a, fn);
    u32(a, argOff);
}
static void procWait(Buf* a, uint32_t pidOff, uint32_t statusOff) {
    op_(a, OP_PROC_WAIT);
    u32(a, pidOff);
    u32(a, statusOff);
}
static void procExit(Buf* a) { op_(a, OP_PROC_EXIT); }
static void procSelf(Buf* a, uint32_t outOff) {
    op_(a, OP_PROC_SELF);
    u32(a, outOff);
}
static void procShare(Buf* a, uint64_t size, uint32_t outOff) {
    op_(a, OP_PROC_SHARE);
    u64(a, size);
    u32(a, outOff);
}
static void jitSubmit(Buf* a, uint16_t fn, uint32_t outOff) {
    op_(a, OP_JIT_SUBMIT);
    u16(a, fn);
    u32(a, outOff);
}
static void jitCompileBlob(Buf* a, uint32_t ptrOff, uint32_t lenOff, uint32_t outOff) {
    op_(a, OP_JIT_COMPILE);
    u32(a, ptrOff);
    u32(a, lenOff);
    u32(a, outOff);
}
static void callNative(Buf* a, uint8_t reg, uint32_t argOff, uint32_t retOff) {
    op_(a, OP_CALL_NATIVE);
    u8(a, reg);
    u32(a, argOff);
    u32(a, retOff);
}
static void externCall(Buf* a, uint8_t idx, uint32_t argBase, uint32_t retOff) {
    op_(a, OP_EXTERN_CALL);
    u8(a, idx);
    u32(a, argBase);
    u32(a, retOff);
}
static void dlReg(Buf* a, uint32_t fnOff, uint32_t sigOff, uint32_t outOff) {
    op_(a, OP_DL_REG);
    u32(a, fnOff);
    u32(a, sigOff);
    u32(a, outOff);
}
static void dlCall(Buf* a, uint32_t idxOff, uint32_t argBase, uint32_t retOff) {
    op_(a, OP_DL_CALL);
    u32(a, idxOff);
    u32(a, argBase);
    u32(a, retOff);
}

/* ============================================================================
 * 检查器
 * ========================================================================== */
static int g_fail = 0;
static int g_total = 0;

static void check(const char* name, bool ok, const char* detail) {
    ++g_total;
    printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, (detail && detail[0]) ? " — " : "",
           (detail && detail[0]) ? detail : "");
    if (!ok) ++g_fail;
}

static uint64_t rd64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static Thread* runModule(VM* vm, uint16_t entryFn) {
    Process* pr = vmNewProcess(vm);
    return vmSpawnThread(vm, pr, entryFn, NULL, 0, false);
}

/* ============================================================================
 * 测试 1：宽度/符号合并
 * ========================================================================== */
static Buf buildMergedTypes(void) {
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 256); /* 预留本地槽区 [0,256) */

#define KEEP(td, off) do { popReg(&a, (td), 0); store(&a, TD_U64, 0, 0, (off)); } while (0)

    pushImm(&a, TD_U8, 200);
    pushImm(&a, TD_U8, 100);
    typed(&a, OP_ADD, TD_U8);
    KEEP(TD_U8, 0); /* 回绕 → 44 */
    pushImm(&a, TD_I8, 127);
    pushImm(&a, TD_I8, 1);
    typed(&a, OP_ADD, TD_I8);
    KEEP(TD_I8, 8); /* 回绕 → -128 */
    pushImm(&a, TD_I8, (uint64_t)(int64_t)-7);
    pushImm(&a, TD_I8, 2);
    typed(&a, OP_DIV, TD_I8);
    KEEP(TD_I8, 16); /* -3 */
    pushImm(&a, TD_U8, 7);
    pushImm(&a, TD_U8, 2);
    typed(&a, OP_DIV, TD_U8);
    KEEP(TD_U8, 24); /* 3 */
    pushImm(&a, TD_I8, (uint64_t)(int64_t)-1);
    pushImm(&a, TD_I8, 0);
    cmp(&a, CMP_LT, TD_I8);
    KEEP(TD_U8, 32); /* 1 */
    pushImm(&a, TD_U8, 255);
    pushImm(&a, TD_U8, 0);
    cmp(&a, CMP_LT, TD_U8);
    KEEP(TD_U8, 40); /* 0 */
    pushImm(&a, TD_I8, (uint64_t)(int64_t)-128);
    pushImm(&a, TD_U8, 1);
    typed(&a, OP_SHR, TD_I8);
    KEEP(TD_I8, 48); /* -64 */
    pushImm(&a, TD_U8, 128);
    pushImm(&a, TD_U8, 1);
    typed(&a, OP_SHR, TD_U8);
    KEEP(TD_U8, 56); /* 64 */
    pushImm(&a, TD_F32, 0x3FC00000u);
    pushImm(&a, TD_F32, 0x40000000u);
    typed(&a, OP_ADD, TD_F32);
    KEEP(TD_F32, 64); /* 3.5f */
    movi(&a, TD_PTR, 1, 0x1000);
    movi(&a, TD_PTR, 2, 0x18);
    pushReg(&a, TD_PTR, 1);
    pushReg(&a, TD_PTR, 2);
    typed(&a, OP_ADD, TD_PTR);
    KEEP(TD_PTR, 72); /* 0x1018 */
#undef KEEP
    halt(&a);
    return a;
}

static void checkMergedTypes(const Thread* t, const char* tag) {
    char name[320];
    char detail[128];

#define PLAIN(fmt) (snprintf(name, sizeof(name), "%s%s", tag, fmt), name)
    check(PLAIN("u8 回绕 200+100=44"), rd64(t->stack + 0) == 44, "");
    snprintf(detail, sizeof(detail), "got %llu", (unsigned long long)rd64(t->stack + 8));
    check(PLAIN("i8 回绕 127+1=-128"), (int64_t)rd64(t->stack + 8) == -128, detail);
    check(PLAIN("i8 除法 -7/2=-3（同一 OP_DIV，sign 生效）"),
          (int64_t)rd64(t->stack + 16) == -3, "");
    check(PLAIN("u8 除法 7/2=3（同一 OP_DIV）"), rd64(t->stack + 24) == 3, "");
    check(PLAIN("i8 比较 -1<0=1"), rd64(t->stack + 32) == 1, "");
    check(PLAIN("u8 比较 255<0=0（同一 OP_CMP，sign 生效）"), rd64(t->stack + 40) == 0, "");
    check(PLAIN("i8 算术右移 -128>>1=-64"), (int64_t)rd64(t->stack + 48) == -64, "");
    check(PLAIN("u8 逻辑右移 128>>1=64"), rd64(t->stack + 56) == 64, "");
    {
        float f;
        const uint32_t bits = (uint32_t)rd64(t->stack + 64);
        memcpy(&f, &bits, 4);
        check(PLAIN("f32 加法 1.5+2.0=3.5（同一 OP_ADD）"), f == 3.5f, "");
    }
    check(PLAIN("ptr 加法 0x1000+0x18（同一 OP_ADD）"), rd64(t->stack + 72) == 0x1018, "");
#undef PLAIN
}

static void testMergedTypes(void) {
    Buf a = buildMergedTypes();
    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    checkMergedTypes(runModule(&vm, 0), "");
    vmFree(&vm);
    bufFree(&a);
}

/* ============================================================================
 * 测试 2：原生多函数 + 递归（帧栈 CALL/RET）
 * ========================================================================== */
static void buildFactModule(save* mod) {
    Buf f;
    bufInit(&f);
    stackInit(&f, 512, 16);
    stackAlloc(&f, 64);
    store(&f, TD_U64, 15, 0, 0); /* slot0 = 参数指针 */
    store(&f, TD_U64, 14, 0, 8); /* slot8 = 返回值指针 */
    load(&f, TD_U64, 0, 1, 0);   /* R0 = n */
    store(&f, TD_U64, 0, 0, 40); /* slot40 = n（跨调用保存） */
    pushReg(&f, TD_U64, 0);
    pushImm(&f, TD_U64, 2);
    cmp(&f, CMP_LT, TD_U64); /* n < 2 ? */
    const uint32_t brPos = here(&f);
    branchLabel(&f, 0);
    /* n * fact(n-1) */
    load(&f, TD_U64, 0, 0, 40);
    pushReg(&f, TD_U64, 0);
    pushImm(&f, TD_U64, 1);
    typed(&f, OP_SUB, TD_U64);
    popReg(&f, TD_U64, 1);
    store(&f, TD_U64, 1, 0, 16); /* slot16 = n-1 */
    call(&f, 1, 16, 24);         /* 原生递归调用（破坏 R0..R13） */
    load(&f, TD_U64, 2, 0, 24);  /* R2 = fact(n-1) */
    load(&f, TD_U64, 0, 0, 40);
    pushReg(&f, TD_U64, 0);
    pushReg(&f, TD_U64, 2);
    typed(&f, OP_MUL, TD_U64);
    popReg(&f, TD_U64, 3);
    load(&f, TD_U64, 4, 0, 8); /* R4 = 返回值指针 */
    store(&f, TD_U64, 4, 0, 32);
    store(&f, TD_U64, 3, 1, 32);
    retOp(&f);
    /* 基准：n < 2 → *retPtr = n */
    const uint32_t basePos = here(&f);
    load(&f, TD_U64, 4, 0, 8);
    store(&f, TD_U64, 4, 0, 32);
    load(&f, TD_U64, 0, 0, 40);
    store(&f, TD_U64, 0, 1, 32);
    retOp(&f);
    patchU32(&f, brPos + 1, basePos);

    Buf m;
    bufInit(&m);
    stackInit(&m, 8192, 32);
    stackAlloc(&m, 64);
    pushImm(&m, TD_U64, 10);
    popReg(&m, TD_U64, 0);
    store(&m, TD_U64, 0, 0, 0); /* slot0 = 10（参数） */
    call(&m, 1, 0, 8);          /* fact(10) → slot8 */
    load(&m, TD_U64, 0, 0, 8);
    store(&m, TD_U64, 0, 0, 0);
    halt(&m);

    saveAddFunction(mod, m.b, m.n, 0, 0, 0); /* func0 */
    saveAddFunction(mod, f.b, f.n, 8, 8, 0); /* func1 */
    bufFree(&f);
    bufFree(&m);
}

static void testNativeFunctions(void) {
    VM vm;
    vmInit(&vm);
    buildFactModule(&vm.module);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    const uint64_t got = rd64(t->stack + 0);
    char detail[64];
    snprintf(detail, sizeof(detail), "result=%llu", (unsigned long long)got);
    check("原生多函数 + 递归：fact(10)=3628800", got == 3628800ULL, detail);
    vmFree(&vm);
}

/* ============================================================================
 * 测试 3：原生进程（fork）+ MAP_SHARED
 * ========================================================================== */
static void testProcesses(void) {
    /* func1 = 子进程：读参数块里的共享内存指针，写 42，退出码 7 */
    Buf c;
    bufInit(&c);
    stackInit(&c, 512, 16);
    stackAlloc(&c, 64);
    store(&c, TD_U64, 15, 0, 0); /* slot0 = 参数指针 */
    load(&c, TD_U64, 0, 1, 0);   /* R0 = 共享内存指针 */
    store(&c, TD_U64, 0, 0, 8);
    movi(&c, TD_U64, 1, 42);
    store(&c, TD_U64, 1, 1, 8); /* *shared = 42 */
    pushImm(&c, TD_U64, 7);
    procExit(&c);

    /* func0 = 父进程 */
    Buf m;
    bufInit(&m);
    stackInit(&m, 4096, 32);
    stackAlloc(&m, 128);
    procShare(&m, 8, 0);
    load(&m, TD_U64, 1, 0, 0);
    store(&m, TD_U64, 1, 0, 64);
    procSpawn(&m, 1, 64); /* 压 pid */
    popReg(&m, TD_U64, 2);
    store(&m, TD_U64, 2, 0, 8);
    procWait(&m, 8, 16); /* slot16 = 退出码 */
    halt(&m);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, m.b, m.n, 0, 0, 0);
    saveAddFunction(&vm.module, c.b, c.n, 8, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    const uint64_t status = rd64(t->stack + 16);
    char detail[64];
    snprintf(detail, sizeof(detail), "status=%llu", (unsigned long long)status);
    check("原生进程：子进程退出码 = 7", status == 7, detail);
    const uint64_t sharedPtr = rd64(t->stack + 0);
    check("原生进程：MAP_SHARED 跨地址空间写回 42",
          sharedPtr != 0 && rd64((const uint8_t*)(uintptr_t)sharedPtr) == 42, "");
    vmFree(&vm);
    bufFree(&c);
    bufFree(&m);
}

/* ============================================================================
 * 测试 4：原生线程 + 原子指令
 * ========================================================================== */
static void testThreads(void) {
    const uint64_t kIters = 200;

    /* func1 = worker：GET_ADDRS 拿 Manager*，循环 ATOMIC_ADD Manager->counter */
    Buf w;
    bufInit(&w);
    stackInit(&w, 512, 32);
    stackAlloc(&w, 64);
    getAddrs(&w);
    popReg(&w, TD_U64, 0); /* Manager* */
    popReg(&w, TD_U64, 1); /* Thread* */
    popReg(&w, TD_U64, 2); /* &size */
    popReg(&w, TD_U64, 3); /* code base */
    store(&w, TD_U64, 0, 0, 0);
    movi(&w, TD_U64, 5, kIters);
    const uint32_t loop = here(&w);
    movi(&w, TD_U64, 4, 1);
    atomicOp(&w, OP_ATOMIC_ADD, TD_U64, 4, 1, 0);
    pushReg(&w, TD_U64, 5);
    pushImm(&w, TD_U64, 1);
    typed(&w, OP_SUB, TD_U64);
    popReg(&w, TD_U64, 5);
    pushReg(&w, TD_U64, 5);
    pushImm(&w, TD_U64, 0);
    cmp(&w, CMP_GT, TD_U64);
    branchLabel(&w, loop);
    threadExit(&w);

    /* func0 = main：起 4 个线程，各自跑 worker，再依次 join */
    Buf m;
    bufInit(&m);
    stackInit(&m, 4096, 64);
    stackAlloc(&m, 128);
    threadSpawn(&m, 1, 0, 0);
    threadSpawn(&m, 1, 0, 8);
    threadSpawn(&m, 1, 0, 16);
    threadSpawn(&m, 1, 0, 24);
    threadJoin(&m, 0);
    threadJoin(&m, 8);
    threadJoin(&m, 16);
    threadJoin(&m, 24);
    halt(&m);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, m.b, m.n, 0, 0, 0);
    saveAddFunction(&vm.module, w.b, w.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Process* pr = vmNewProcess(&vm);
    Thread* t = vmSpawnThread(&vm, pr, 0, NULL, 0, false);
    vmJoinAll(&vm, t);
    const uint64_t got = atomic_load(&vm.mgr->counter);
    char detail[64];
    snprintf(detail, sizeof(detail), "counter=%llu", (unsigned long long)got);
    check("原生线程：4 线程 × 200 次原子加 = 800", got == 4 * kIters, detail);
    vmFree(&vm);
    bufFree(&w);
    bufFree(&m);
}

/* ============================================================================
 * 测试 6：作用域栈 SCOPE_PUSH/POP 与寄存器间接调用 CALL_IND
 * ========================================================================== */
static void buildScopeCallInd(Buf* m) {
    stackInit(m, 4096, 64);
    stackAlloc(m, 256);
    pushImm(m, TD_U64, 111);
    scopePush(m);
    pushImm(m, TD_U64, 222);
    scopePush(m);
    pushImm(m, TD_U64, 333);
    popReg(m, TD_U64, 0);
    scopePop(m);
    popReg(m, TD_U64, 1);
    scopePop(m);
    popReg(m, TD_U64, 2);
    store(m, TD_U64, 0, 0, 64);
    store(m, TD_U64, 1, 0, 72);
    store(m, TD_U64, 2, 0, 80);
    funcAddr(m, 1);
    popReg(m, TD_U64, 5);
    scopePush(m);
    stackAlloc(m, 8);
    pushImm(m, TD_U64, 41);
    stackMove(m, 8 + 8);
    callInd(m, 5, 8, 0);
    load(m, TD_U64, 0, 0, 0);
    scopePop(m);
    store(m, TD_U64, 0, 0, 88);
    halt(m);
}

static void testScopeAndCallInd(void) {
    Buf f;
    bufInit(&f);
    stackAlloc(&f, 8 + 8 + 64);
    load(&f, TD_U64, 0, 0, 8);
    pushReg(&f, TD_U64, 0);
    pushImm(&f, TD_U64, 1);
    typed(&f, OP_ADD, TD_U64);
    popReg(&f, TD_U64, 1);
    store(&f, TD_U64, 1, 0, 0);
    retOp(&f);

    Buf m;
    bufInit(&m);
    buildScopeCallInd(&m);
    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, m.b, m.n, 0, 0, 0);
    saveAddFunction(&vm.module, f.b, f.n, 8, 8, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char detail[128];
    snprintf(detail, sizeof(detail), "got %llu/%llu/%llu", (unsigned long long)rd64(t->stack + 64),
             (unsigned long long)rd64(t->stack + 72), (unsigned long long)rd64(t->stack + 80));
    check("SCOPE_PUSH/POP：三层嵌套弹出值正确（333/222/111）",
          rd64(t->stack + 64) == 333 && rd64(t->stack + 72) == 222 &&
              rd64(t->stack + 80) == 111,
          detail);
    char detail2[64];
    snprintf(detail2, sizeof(detail2), "got %llu", (unsigned long long)rd64(t->stack + 88));
    check("CALL_IND：寄存器间接调用 addone(41)=42", rd64(t->stack + 88) == 42, detail2);
    vmFree(&vm);
    bufFree(&f);
    bufFree(&m);
}

/* ============================================================================
 * 测试 7：ISA 长度表与编码器逐条一致
 * ========================================================================== */
static int g_lenBad = 0;
static int g_lenCovered = 0;
static char g_lenFirstBad[256];

static void verifyLen(uint8_t o, const Buf* a, uint8_t tdFor) {
    ++g_lenCovered;
    const uint32_t enc = (uint32_t)a->n;
    const uint32_t il = instrLen(a->b);
    uint32_t fixed = opLenFixed(o);
    if (o == OP_MOVI || o == OP_PUSH_IMM) fixed += tdBytes(tdFor);
    if (il == enc && fixed == enc) return;
    if (g_lenBad == 0)
        snprintf(g_lenFirstBad, sizeof(g_lenFirstBad), "%s：编码器 %u 字节，instrLen=%u，opLenFixed=%u",
                 opName(o), enc, il, fixed);
    ++g_lenBad;
}

#define ONE(o, stmt, tdf) do { \
    Buf a; \
    bufInit(&a); \
    stmt; \
    verifyLen((uint8_t)(o), &a, (uint8_t)(tdf)); \
    bufFree(&a); \
} while (0)

static void testInstrLenTables(void) {
    ONE(OP_TRAP, trapOp(&a), 0);
    ONE(OP_NOP, nop(&a), 0);
    ONE(OP_HALT, halt(&a), 0);
    ONE(OP_JMP, jmpLabel(&a, 8), 0);
    ONE(OP_BRANCH, branchLabel(&a, 8), 0);
    ONE(OP_CALL, call(&a, 1, 2, 3), 0);
    ONE(OP_CALL_IND, callInd(&a, 1, 2, 3), 0);
    ONE(OP_RET, retOp(&a), 0);
    ONE(OP_STACK_INIT, stackInit(&a, 1, 2), 0);
    ONE(OP_SCOPE_PUSH, scopePush(&a), 0);
    ONE(OP_SCOPE_POP, scopePop(&a), 0);
    ONE(OP_STACK_MOVE, stackMove(&a, 8), 0);
    ONE(OP_STACK_ALLOC, stackAlloc(&a, 8), 0);
    ONE(OP_LOAD, load(&a, TD_U64, 1, 2, 3), 0);
    ONE(OP_STORE, store(&a, TD_U64, 1, 2, 3), 0);
    ONE(OP_LEA, leaOp(&a, 1, 2), 0);
    ONE(OP_NEW_HEAP, newHeap(&a, 1, 2), 0);
    ONE(OP_DEL_HEAP, delHeap(&a, 1), 0);
    ONE(OP_NEW_ARRAY, newArray(&a, 1, 2), 0);
    ONE(OP_FREE_ARRAY, freeArray(&a, 1), 0);
    ONE(OP_MEMCPY, memcpyOp(&a, 1, 2, 3, 4, 5), 0);
    ONE(OP_GET_ADDRS, getAddrs(&a), 0);
    ONE(OP_MOVI, movi(&a, TD_U64, 1, 2), TD_U64);
    ONE(OP_MOV, mov(&a, 1, 2), 0);
    ONE(OP_PUSH_REG, pushReg(&a, TD_U64, 1), 0);
    ONE(OP_POP_REG, popReg(&a, TD_U64, 1), 0);
    ONE(OP_PUSH_IMM, pushImm(&a, TD_U64, 2), TD_U64);
    ONE(OP_CMP, cmp(&a, CMP_EQ, TD_U64), 0);
    ONE(OP_CVT, cvt(&a, TD_U64, TD_I64), 0);
    ONE(OP_COUT, coutTd(&a, TD_U8), 0);
    ONE(OP_GET_SYSTEM, getSystem(&a), 0);
    ONE(OP_JIT_SUBMIT, jitSubmit(&a, 1, 2), 0);
    ONE(OP_ATOMIC_LOAD, atomicOp(&a, OP_ATOMIC_LOAD, TD_U64, 1, 2, 3), 0);
    ONE(OP_ATOMIC_STORE, atomicOp(&a, OP_ATOMIC_STORE, TD_U64, 1, 2, 3), 0);
    ONE(OP_ATOMIC_XCHG, atomicOp(&a, OP_ATOMIC_XCHG, TD_U64, 1, 2, 3), 0);
    ONE(OP_ATOMIC_CAS, atomicOp(&a, OP_ATOMIC_CAS, TD_U64, 1, 2, 3), 0);
    ONE(OP_ATOMIC_ADD, atomicOp(&a, OP_ATOMIC_ADD, TD_U64, 1, 2, 3), 0);
    ONE(OP_FUNC_ADDR, funcAddr(&a, 1), 0);
    ONE(OP_THREAD_SPAWN, threadSpawn(&a, 1, 2, 3), 0);
    ONE(OP_THREAD_JOIN, threadJoin(&a, 1), 0);
    ONE(OP_THREAD_EXIT, threadExit(&a), 0);
    ONE(OP_THREAD_SELF, threadSelf(&a, 1), 0);
    ONE(OP_THREAD_YIELD, threadYield(&a), 0);
    ONE(OP_PROC_SPAWN, procSpawn(&a, 1, 2), 0);
    ONE(OP_PROC_WAIT, procWait(&a, 1, 2), 0);
    ONE(OP_PROC_EXIT, procExit(&a), 0);
    ONE(OP_PROC_SELF, procSelf(&a, 1), 0);
    ONE(OP_PROC_SHARE, procShare(&a, 1, 2), 0);
    ONE(OP_JIT_COMPILE, jitCompileBlob(&a, 1, 2, 3), 0);
    ONE(OP_CALL_NATIVE, callNative(&a, 1, 2, 3), 0);
    ONE(OP_EXTERN_CALL, externCall(&a, 1, 2, 3), 0);
    ONE(OP_DL_REG, dlReg(&a, 1, 2, 3), 0);
    ONE(OP_DL_CALL, dlCall(&a, 1, 2, 3), 0);
    ONE(OP_TRY_BEGIN, tryBegin(&a, 8), 0);
    ONE(OP_THROW, throwOp(&a, 8), 0);
    ONE(OP_TRY_END, tryEnd(&a), 0);
    /* 类型化算术：长度只取决于 op + td */
    {
        static const uint8_t typedOps[] = {OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_REM, OP_NEG,
                                           OP_SHL, OP_SHR, OP_AND, OP_OR,  OP_XOR, OP_NOT,
                                           OP_SQRT, OP_LOG};
        for (size_t i = 0; i < sizeof(typedOps); ++i)
            ONE(typedOps[i], typed(&a, typedOps[i], TD_U64), 0);
    }
#undef ONE
    char detail[288];
    if (g_lenBad == 0)
        snprintf(detail, sizeof(detail), "覆盖 %d 条带编码器的指令（instrLen + opLenFixed）",
                 g_lenCovered);
    else
        snprintf(detail, sizeof(detail), "%s", g_lenFirstBad);
    check("ISA 长度表与编码器逐条一致", g_lenBad == 0, detail);
}

/* ============================================================================
 * 测试 8：异常语义（TRY_BEGIN / THROW / TRY_END / 整数除零 / 展开）
 * ========================================================================== */
static int g_stderrSaved = -1;

static void silenceStderr(void) {
    fflush(stderr);
    g_stderrSaved = dup(2);
    const int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, 2);
        close(devnull);
    }
}

static void restoreStderr(void) {
    fflush(stderr);
    if (g_stderrSaved >= 0) {
        dup2(g_stderrSaved, 2);
        close(g_stderrSaved);
        g_stderrSaved = -1;
    }
}

/* (E0) TRY_END 正常路径：不捕获、弹掉处理器、继续执行 */
static void testTryEndNormal(void) {
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 128);
    const uint32_t tryPos = here(&a);
    tryBegin(&a, 0);
    movi(&a, TD_U64, 0, 5);
    store(&a, TD_U64, 0, 0, 0);
    tryEnd(&a);
    halt(&a);
    const uint32_t catchPos = here(&a);
    patchU32(&a, tryPos + 1, catchPos);
    movi(&a, TD_U64, 0, 9);
    store(&a, TD_U64, 0, 0, 0);
    halt(&a);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char d[64];
    snprintf(d, sizeof(d), "slot0=%llu", (unsigned long long)rd64(t->stack + 0));
    check("异常：TRY_END 正常路径不跳转（slot0=5）", rd64(t->stack + 0) == 5, d);
    snprintf(d, sizeof(d), "handlers=%u", t->handlerCount);
    check("异常：TRY_END 正常路径弹掉处理器", t->handlerCount == 0, d);
    vmFree(&vm);
    bufFree(&a);
}

/* (E1) 整数除零被 catch 捕获 */
static void testCaughtDivZero(void) {
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 128);
    const uint32_t tryPos = here(&a);
    tryBegin(&a, 0);
    pushImm(&a, TD_U64, 10);
    pushImm(&a, TD_U64, 0);
    typed(&a, OP_DIV, TD_U64);
    popReg(&a, TD_U64, 0);
    store(&a, TD_U64, 0, 0, 8); /* 不应到达 */
    halt(&a);
    const uint32_t catchPos = here(&a);
    patchU32(&a, tryPos + 1, catchPos);
    movi(&a, TD_U64, 0, 777);
    store(&a, TD_U64, 0, 0, 0);
    halt(&a);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char d[96];
    snprintf(d, sizeof(d), "slot0=%llu", (unsigned long long)rd64(t->stack + 0));
    check("异常：整数除零被捕获后继续执行（slot0=777）", rd64(t->stack + 0) == 777, d);
    check("异常：除零错误消息 = integer division by zero",
          !strcmp(t->errorMsg, "integer division by zero"), t->errorMsg);
    snprintf(d, sizeof(d), "handlers=%u", t->handlerCount);
    check("异常：捕获后处理器已弹出", t->handlerCount == 0, d);
    vmFree(&vm);
    bufFree(&a);
}

/* (E1b) 未注册的 EXTERN_CALL / DL_CALL 必须抛异常（可捕获），不是静默 trap */
static void testUnavailableExtern(void) {
    char d[96];

    /* 第一段：EXTERN_CALL 250 未注册 */
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 128);
    uint32_t tryPos = here(&a);
    tryBegin(&a, 0);
    externCall(&a, 250, 0, 8);
    halt(&a);
    uint32_t catchPos = here(&a);
    patchU32(&a, tryPos + 1, catchPos);
    movi(&a, TD_U64, 0, 1234);
    store(&a, TD_U64, 0, 0, 0);
    halt(&a);
    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    snprintf(d, sizeof(d), "slot0=%llu", (unsigned long long)rd64(t->stack + 0));
    check("异常：未注册 EXTERN_CALL 被捕获（slot0=1234）", rd64(t->stack + 0) == 1234, d);
    check("异常：EXTERN_CALL 错误消息 = 外部函数 #250 不可用：宿主没有注册它的签名",
          !strcmp(t->errorMsg, "外部函数 #250 不可用：宿主没有注册它的签名"), t->errorMsg);
    vmFree(&vm);
    bufFree(&a);

    /* 第二段：DL_CALL 索引 251 未注册 */
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 128);
    tryPos = here(&a);
    tryBegin(&a, 0);
    movi(&a, TD_U64, 0, 251);
    store(&a, TD_U64, 0, 0, 8);
    dlCall(&a, 8, 16, 24);
    halt(&a);
    catchPos = here(&a);
    patchU32(&a, tryPos + 1, catchPos);
    movi(&a, TD_U64, 1, 4321);
    store(&a, TD_U64, 1, 0, 8);
    halt(&a);
    VM vm2;
    vmInit(&vm2);
    saveAddFunction(&vm2.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm2.module);
    Thread* t2 = runModule(&vm2, 0);
    snprintf(d, sizeof(d), "slot8=%llu", (unsigned long long)rd64(t2->stack + 8));
    check("异常：未注册 DL_CALL 被捕获（slot8=4321）", rd64(t2->stack + 8) == 4321, d);
    check("异常：DL_CALL 错误消息 = 动态注册函数 #251 不可用（未注册或库未解析）",
          !strcmp(t2->errorMsg, "动态注册函数 #251 不可用（未注册或库未解析）"), t2->errorMsg);
    vmFree(&vm2);
    bufFree(&a);
}

/* (E2) THROW 被捕获 + 消息 + 栈指针复原 */
static void testCaughtThrow(void) {
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 128);
    const uint32_t tryPos = here(&a);
    tryBegin(&a, 0);
    pushImm(&a, TD_U64, 5); /* sp: 128 → 136 */
    const uint32_t throwPos = here(&a);
    throwOp(&a, 0);
    halt(&a);
    const uint32_t catchPos = here(&a);
    patchU32(&a, tryPos + 1, catchPos);
    movi(&a, TD_U64, 2, 42);
    store(&a, TD_U64, 2, 0, 8);
    halt(&a);
    const uint32_t msgPos = here(&a);
    patchU32(&a, throwPos + 1, msgPos);
    raw(&a, "boom", 5);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char d[96];
    snprintf(d, sizeof(d), "slot8=%llu", (unsigned long long)rd64(t->stack + 8));
    check("异常：THROW 捕获后跳到 handler（slot8=42）", rd64(t->stack + 8) == 42, d);
    check("异常：THROW 消息 = boom", !strcmp(t->errorMsg, "boom"), t->errorMsg);
    snprintf(d, sizeof(d), "stackPtr=%llu", (unsigned long long)t->stackPtr);
    check("异常：展开后 stackPtr 复原（128）", t->stackPtr == 128, d);
    vmFree(&vm);
    bufFree(&a);
}

/* (E3) 跨函数展开：被调函数 THROW，调用者的 handler 捕获 */
static void testCrossFunctionUnwind(void) {
    Buf m;
    bufInit(&m);
    stackInit(&m, 4096, 64);
    stackAlloc(&m, 256);
    const uint32_t tryPos = here(&m);
    tryBegin(&m, 0);
    call(&m, 1, 0, 8);
    halt(&m);
    const uint32_t catchPos = here(&m);
    patchU32(&m, tryPos + 1, catchPos);
    movi(&m, TD_U64, 1, 99);
    store(&m, TD_U64, 1, 0, 16);
    halt(&m);

    Buf f;
    bufInit(&f);
    stackInit(&f, 512, 16);
    stackAlloc(&f, 64);
    const uint32_t throwPos = here(&f);
    throwOp(&f, 0);
    const uint32_t msgPos = here(&f);
    patchU32(&f, throwPos + 1, msgPos);
    raw(&f, "x", 2);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, m.b, m.n, 0, 0, 0);
    saveAddFunction(&vm.module, f.b, f.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char d[96];
    snprintf(d, sizeof(d), "slot16=%llu", (unsigned long long)rd64(t->stack + 16));
    check("异常：跨函数展开回调用者 handler（slot16=99）", rd64(t->stack + 16) == 99, d);
    snprintf(d, sizeof(d), "frames=%u", t->frameCount);
    check("异常：跨函数展开后帧栈深度复原（1）", t->frameCount == 1, d);
    check("异常：跨函数展开后线程正常结束", atomic_load(&t->state) == 1, "");
    vmFree(&vm);
    bufFree(&m);
    bufFree(&f);
}

/* (E4) 未捕获 → stderr + state=2 + exitCode=3 */
static void testUncaughtThrow(void) {
    Buf a;
    bufInit(&a);
    stackInit(&a, 1024, 64);
    stackAlloc(&a, 64);
    const uint32_t throwPos = here(&a);
    throwOp(&a, 0);
    const uint32_t msgPos = here(&a);
    patchU32(&a, throwPos + 1, msgPos);
    raw(&a, "oops", 5);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, a.b, a.n, 0, 0, 0);
    saveFreeze(&vm.module);
    silenceStderr();
    Thread* t = runModule(&vm, 0);
    restoreStderr();
    check("异常：未捕获 THROW → 线程非法", atomic_load(&t->state) == 2, "");
    char d[64];
    snprintf(d, sizeof(d), "exitCode=%d", t->exitCode);
    check("异常：未捕获错误退出码 = 3", t->exitCode == 3, d);
    check("异常：未捕获消息 = oops", !strcmp(t->errorMsg, "oops"), t->errorMsg);
    vmFree(&vm);
    bufFree(&a);
}

/* (E5) RET 弹掉残留处理器：被调函数 try 里 RET，不得抢走调用者的 handler */
static void testStaleHandlerOnRet(void) {
    Buf m;
    bufInit(&m);
    stackInit(&m, 4096, 64);
    stackAlloc(&m, 256);
    movi(&m, TD_U64, 0, 0);
    store(&m, TD_U64, 0, 0, 40); /* slot40 预置 0（malloc 内存不保证为零） */
    const uint32_t tryPos = here(&m);
    tryBegin(&m, 0); /* main handler，frameDepth = 1 */
    call(&m, 1, 0, 0);
    pushImm(&m, TD_U64, 0);
    const uint32_t throwPos = here(&m);
    throwOp(&m, 0);
    halt(&m);
    const uint32_t catchPos = here(&m);
    patchU32(&m, tryPos + 1, catchPos);
    movi(&m, TD_U64, 0, 555);
    store(&m, TD_U64, 0, 0, 32);
    halt(&m);
    const uint32_t msgPos = here(&m);
    patchU32(&m, throwPos + 1, msgPos);
    raw(&m, "s", 2);

    Buf f;
    bufInit(&f);
    stackInit(&f, 512, 16);
    stackAlloc(&f, 64);
    const uint32_t fTry = here(&f);
    tryBegin(&f, 0); /* func1 handler，frameDepth = 2 */
    retOp(&f);
    const uint32_t fCatch = here(&f);
    patchU32(&f, fTry + 1, fCatch);
    movi(&f, TD_U64, 0, 666);
    store(&f, TD_U64, 0, 0, 40);
    halt(&f);

    VM vm;
    vmInit(&vm);
    saveAddFunction(&vm.module, m.b, m.n, 0, 0, 0);
    saveAddFunction(&vm.module, f.b, f.n, 0, 0, 0);
    saveFreeze(&vm.module);
    Thread* t = runModule(&vm, 0);
    char d[96];
    snprintf(d, sizeof(d), "slot32=%llu slot40=%llu", (unsigned long long)rd64(t->stack + 32),
             (unsigned long long)rd64(t->stack + 40));
    check("异常：RET 弹掉残留处理器（主函数 handler 正常捕获）", rd64(t->stack + 32) == 555, d);
    check("异常：残留处理器未被执行（slot40 仍为 0）", rd64(t->stack + 40) == 0, d);
    vmFree(&vm);
    bufFree(&m);
    bufFree(&f);
}

/* ============================================================================
 * 入口
 * ========================================================================== */
int runSelftest(void) {
    printf("=== Jadeight2C — 合并式指令集 ISA v3 自测（C11，JIT 不移植） ===\n\n");
    testMergedTypes();
    printf("\n");
    testNativeFunctions();
    printf("\n");
    testProcesses(); /* 进程测试放在线程测试之前：fork 前不残留线程 */
    printf("\n");
    testThreads();
    printf("\n");
    testScopeAndCallInd();
    printf("\n");
    testInstrLenTables();
    printf("\n");
    testTryEndNormal();
    testCaughtDivZero();
    testUnavailableExtern();
    testCaughtThrow();
    testCrossFunctionUnwind();
    testUncaughtThrow();
    testStaleHandlerOnRet();
    printf("\n=== %s（共 %d 项，失败 %d） ===\n", g_fail == 0 ? "全部通过" : "存在失败", g_total,
           g_fail);
    return g_fail == 0 ? 0 : 1;
}
