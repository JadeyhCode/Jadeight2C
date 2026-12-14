/* ============================================================================
 * Jadeight2C / vm.h —— ISA v3 虚拟机（C11）的公开结构体与 API
 * ============================================================================
 * 结构体布局与语义对应 Jadeight2ReWrite/Jadeight2.cpp：
 *   save（模块 + 只读映射）/ Thread（寄存器+数据栈+作用域栈+帧栈+异常处理帧）
 *   / Process / VM / Manager（原子计数器在偏移 0）。
 * 结构体对 selftest 完全可见（自测要直接读线程栈验证结果），与 C++ 版一致。
 * ========================================================================== */
#ifndef JADEIGHT_VM_H
#define JADEIGHT_VM_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include <ffi.h>

#include "isa_c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Manager：跨线程/宿主共享的管理器（counter 固定在偏移 0）
 * ========================================================================== */
typedef struct Manager {
    _Atomic uint64_t counter; /* 偏移 0 —— 字节码用 GET_ADDRS + ATOMIC_* 访问 */
    uint64_t magic;           /* 偏移 8：'MANG' */
    void* hostData;           /* 偏移 16：宿主扩展槽 */
    void* shared;             /* 偏移 24 */
} Manager;

/* ============================================================================
 * save = 模块：连续字节码 + 函数目录
 * ========================================================================== */
typedef struct save_func {
    uint32_t offset;  /* 函数字节码在模块内的字节偏移 */
    uint32_t size;
    uint32_t argSize; /* 参数缓冲字节数 */
    uint32_t retSize; /* 返回值字节数 */
    uint32_t entry;   /* 入口偏移（相对模块起点） */
} save_func;

typedef struct save {
    uint8_t* build;   /* 构造期码流 */
    size_t buildSize;
    size_t buildCap;
    save_func* funcs;
    uint32_t funcCount;
    uint32_t funcCap;
    uint32_t entryFunc;
    uint8_t* frozen;   /* mmap 只读映射 */
    size_t frozenBytes;
    size_t sizeField;  /* 供 GET_ADDRS 取地址的稳定 size 字段 */
} save;

/* ============================================================================
 * Thread / Process / VM
 * ========================================================================== */
typedef struct Frame {
    const uint8_t* retP; /* 返回地址（调用点之后） */
    uint64_t stackPtr;   /* 调用者的 stackPtr = 被调函数的帧基址 */
    uint32_t scopeDepth;
    uint64_t r14, r15;
    uint32_t fnBase;
} Frame;

/* 异常处理帧：TRY_BEGIN 压入，TRY_END / 展开时弹出 */
typedef struct Handler {
    const uint8_t* retP; /* catch 的字节码地址 */
    uint32_t fnBase;
    uint64_t stackPtr;
    uint32_t scopeDepth;
    uint64_t r14, r15;
    uint32_t frameDepth; /* 装处理器时的帧数：展开时弹回它 */
} Handler;

typedef struct VM VM;
typedef struct Process Process;

typedef struct Thread {
    VM* vm;
    Process* proc;
    uint64_t tid;

    uint64_t regs[16]; /* R0..R15（R15=参数指针，R14=返回值指针） */
    uint8_t* stack;
    uint64_t stackSize;
    uint64_t stackPtr;
    uint64_t* scope;
    uint32_t scopeDepth;
    uint32_t scopeCap;
    uint64_t padStatics; /* 对齐填充：让 statics 位于偏移 192（编译器 kStaticsOff） */
    uint8_t* statics;    /* static 局部区（偏移 192，与编译器常量一致） */
    uint64_t closureEnv; /* 闭包环境指针（偏移 200，与编译器 kClosureEnvOff 一致） */

    Frame* frames; /* 帧栈，恒有 1 个根帧 */
    uint32_t frameCount;
    uint32_t frameCap;
    const uint8_t* base; /* 模块 code 基址 */
    const uint8_t* p;    /* 取指游标 */
    uint32_t fnBase;
    uint32_t frameFloor; /* 解释器 RET 的下界 */

    Handler* handlers;
    uint32_t handlerCount;
    uint32_t handlerCap;
    char errorMsg[256]; /* 最近一次错误消息 */

    atomic_int state; /* 0=运行 1=正常结束 2=非法 */
    int exitCode;
    pthread_t osThread;
    int joinable;
} Thread;

typedef struct Process {
    uint32_t pid;
    Manager* mgr;
    Thread** threadList;
    uint32_t threadCount;
    uint32_t threadCap;
    pthread_mutex_t mu;
} Process;

typedef struct VM {
    save module;
    Manager* mgr;
    pthread_mutex_t mu;
    Process** procs;
    size_t procCount;
    size_t procCap;
    Thread** threads;
    size_t threadCount;
    size_t threadCap;
    void** sharedRegions;
    size_t sharedCount;
    size_t sharedCap;
    uint64_t nextTid;
    uint32_t nextPid;
} VM;

/* ============================================================================
 * extern 表（libffi）—— 与 C++ 版同名同布局
 * ========================================================================== */
typedef struct ExternFn {
    const ffi_cif* cif;
    void* fn;
} ExternFn;

extern ExternFn externFn[256];

/* 宿主内建 extern：tid() / shared_buf()（j8run 同款） */
extern _Thread_local int jadeight_thread_id;
uint32_t jadeight_thunk_tid(void);
uint64_t jadeight_thunk_shared_buf(void);

/* ============================================================================
 * 模块 API
 * ========================================================================== */
void saveInit(save* s);
void saveFree(save* s);
uint16_t saveAddFunction(save* s, const uint8_t* bc, size_t n, uint32_t argSize, uint32_t retSize,
                         uint32_t entry);
void saveFreeze(save* s);
bool saveLoadImage(save* s, const ModuleImage* img);
bool saveLoadFile(save* s, const char* path);
const save_func* saveFn(const save* s, uint16_t i);

/* ============================================================================
 * VM API
 * ========================================================================== */
void vmInit(VM* vm);
void vmFree(VM* vm);
Process* vmNewProcess(VM* vm);
Thread* vmCreateThread(VM* vm, Process* pr, uint16_t funcIdx, const uint8_t* args,
                       uint32_t argSize);
Thread* vmSpawnThread(VM* vm, Process* pr, uint16_t funcIdx, const uint8_t* args,
                      uint32_t argSize, bool async);
void vmLaunch(VM* vm, Thread* t, uint32_t funcIdx);
void vmJoinThread(VM* vm, Thread* self, uint64_t tid);
void vmJoinAll(VM* vm, Thread* self);

/* 解释器主循环（供 selftest 直接驱动；正常路径用 vmLaunch） */
void execute(Thread* t);

/* extern 注册：主机内建 + manifest（j8run 等价） */
void vmRegisterHostExterns(void);
int vmRegisterExterns(const char* manifestPath, const char* const* libs, int libCount);
int32_t dlRegister(void* fn, const char* sig);

/* 未捕获错误的统一出口（供 selftest 校验） */
void uncaughtError(Thread* t);

#ifdef __cplusplus
}
#endif

#endif /* JADEIGHT_VM_H */
