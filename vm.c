/* ============================================================================
 * Jadeight2C / vm.c —— ISA v3 虚拟机（C11）
 * ============================================================================
 * 逐段移植 Jadeight2ReWrite/Jadeight2.cpp：
 *   Manager / save（模块 + mmap 只读 + 3 个 OP_TRAP 哨兵 + mprotect）
 *   Thread（数据栈 / 作用域栈 / 每线程帧栈 / 异常处理帧）
 *   Process / VM / execute()（computed goto 解释器）
 *   extern / libffi / DL_REG / DL_CALL / ATOMIC_* / THREAD_* / PROC_*
 * 唯一有意不移植的是 JIT（jit.hpp）：JIT_SUBMIT / JIT_COMPILE / CALL_NATIVE
 * 按"不支持"处理——打 stderr 并让线程异常退出（JMP_IND 仍正常实现）。
 * ========================================================================== */
#define _GNU_SOURCE
#include "vm.h"

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/* ============================================================================
 * 基础内存工具（对齐安全，宽度可变；指令流操作数一律小端）
 * ========================================================================== */
#define JD_AI __attribute__((always_inline))

static inline JD_AI uint64_t loadRaw(const uint8_t* src, uint8_t width) {
    uint64_t r = 0;
    for (uint8_t i = 0; i < width; ++i) r |= (uint64_t)src[i] << (8 * i);
    return r;
}
static inline JD_AI void storeRaw(uint8_t* dst, uint64_t raw, uint8_t width) {
    for (uint8_t i = 0; i < width; ++i) dst[i] = (uint8_t)(raw >> (8 * i));
}
static inline JD_AI uint64_t signExtend(uint64_t v, uint8_t width) {
    const uint8_t bits = (uint8_t)(width * 8);
    return (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
}

static void* xrealloc(void* p, size_t n) {
    void* q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    return q;
}

/* ============================================================================
 * save = 模块：连续字节码 + 函数目录（原生存多个函数）
 * ========================================================================== */
static size_t pageSize(void) {
    static size_t p = 0;
    if (!p) p = (size_t)sysconf(_SC_PAGESIZE);
    return p;
}
static size_t roundUp(size_t n) {
    const size_t pg = pageSize();
    return (n + pg - 1) & ~(pg - 1);
}

void saveInit(save* s) { memset(s, 0, sizeof(*s)); }

static void saveReleaseFrozen(save* s) {
    if (s->frozen) {
        munmap(s->frozen, s->frozenBytes);
        s->frozen = NULL;
        s->frozenBytes = 0;
    }
}

void saveFree(save* s) {
    saveReleaseFrozen(s);
    free(s->build);
    free(s->funcs);
    memset(s, 0, sizeof(*s));
}

uint16_t saveAddFunction(save* s, const uint8_t* bc, size_t n, uint32_t argSize, uint32_t retSize,
                         uint32_t entry) {
    if (s->funcCount == s->funcCap) {
        s->funcCap = s->funcCap ? s->funcCap * 2 : 8;
        s->funcs = (save_func*)xrealloc(s->funcs, (size_t)s->funcCap * sizeof(save_func));
    }
    if (s->buildSize + n > s->buildCap) {
        size_t cap = s->buildCap ? s->buildCap : 256;
        while (cap < s->buildSize + n) cap *= 2;
        s->build = (uint8_t*)xrealloc(s->build, cap);
        s->buildCap = cap;
    }
    save_func e;
    e.offset = (uint32_t)s->buildSize;
    e.size = (uint32_t)n;
    e.argSize = argSize;
    e.retSize = retSize;
    e.entry = e.offset + entry;
    if (n) memcpy(s->build + s->buildSize, bc, n);
    s->buildSize += n;
    s->funcs[s->funcCount++] = e;
    return (uint16_t)(s->funcCount - 1);
}

/* 冻结：拷进页对齐映射 + 追加 3 个 OP_TRAP 哨兵 + mprotect 只读 */
void saveFreeze(save* s) {
    saveReleaseFrozen(s);
    s->sizeField = s->buildSize + 3;
    s->frozenBytes = roundUp(s->sizeField);
    void* m = mmap(NULL, s->frozenBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        perror("[save] mmap");
        abort();
    }
    s->frozen = (uint8_t*)m;
    if (s->buildSize) memcpy(s->frozen, s->build, s->buildSize);
    s->frozen[s->buildSize] = (uint8_t)OP_TRAP;
    s->frozen[s->buildSize + 1] = (uint8_t)OP_TRAP;
    s->frozen[s->buildSize + 2] = (uint8_t)OP_TRAP;
    if (mprotect(s->frozen, s->frozenBytes, PROT_READ) != 0) perror("[save] mprotect");
}

const save_func* saveFn(const save* s, uint16_t i) { return &s->funcs[i]; }

/* 从 v3 模块镜像装载（j8c / jasm 产出的 .bc） */
bool saveLoadImage(save* s, const ModuleImage* img) {
    if (img->funcCount == 0) return false;
    s->entryFunc = img->entryFunc < img->funcCount ? img->entryFunc : 0;
    if (s->buildSize + img->codeSize > s->buildCap) {
        s->build = (uint8_t*)xrealloc(s->build, img->codeSize ? img->codeSize : 1);
        s->buildCap = img->codeSize;
    }
    if (img->codeSize) memcpy(s->build, img->code, img->codeSize);
    s->buildSize = img->codeSize;
    if (s->funcCap < img->funcCount) {
        s->funcs = (save_func*)xrealloc(s->funcs, (size_t)img->funcCount * sizeof(save_func));
        s->funcCap = img->funcCount;
    }
    s->funcCount = img->funcCount;
    for (uint32_t i = 0; i < img->funcCount; ++i) {
        s->funcs[i].offset = img->funcs[i].offset;
        s->funcs[i].size = img->funcs[i].size;
        s->funcs[i].argSize = img->funcs[i].argSize;
        s->funcs[i].retSize = img->funcs[i].retSize;
        s->funcs[i].entry = img->funcs[i].entry;
    }
    saveFreeze(s);
    return true;
}

bool saveLoadFile(save* s, const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    const long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n <= 0) {
        fclose(fp);
        return false;
    }
    uint8_t* buf = (uint8_t*)malloc((size_t)n);
    if (!buf) {
        fclose(fp);
        return false;
    }
    const size_t got = fread(buf, 1, (size_t)n, fp);
    fclose(fp);
    if (got != (size_t)n) {
        free(buf);
        return false;
    }
    ModuleImage img;
    jdImageInit(&img);
    bool ok = jdImageDeserialize(&img, buf, (size_t)n);
    free(buf);
    if (!ok) {
        jdImageFree(&img);
        return false;
    }
    ok = saveLoadImage(s, &img);
    jdImageFree(&img);
    return ok;
}

/* ============================================================================
 * Thread：栈 / 作用域栈 / 帧栈 / 异常处理帧
 * ========================================================================== */
static void ensureStack(Thread* t, uint64_t need) {
    if (need <= t->stackSize) return;
    uint64_t ns = t->stackSize ? t->stackSize : 4096;
    while (ns < need) ns *= 2;
    uint8_t* nb = (uint8_t*)malloc((size_t)ns);
    if (!nb) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    if (t->stack && t->stackPtr) memcpy(nb, t->stack, (size_t)t->stackPtr);
    /* 栈搬迁后修正仍指向旧栈的 R14/R15 */
    for (int r = 14; r <= 15; ++r) {
        const uint64_t v = t->regs[r];
        if (t->stack && v >= (uint64_t)(uintptr_t)t->stack &&
            v < (uint64_t)(uintptr_t)t->stack + t->stackSize)
            t->regs[r] = (uint64_t)(uintptr_t)nb + (v - (uint64_t)(uintptr_t)t->stack);
    }
    free(t->stack);
    t->stack = nb;
    t->stackSize = ns;
}

static void ensureScope(Thread* t, uint32_t need) {
    if (need <= t->scopeCap) return;
    uint32_t ns = t->scopeCap ? t->scopeCap * 2 : 64;
    while (ns < need) ns *= 2;
    uint64_t* nsc = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)ns);
    if (!nsc) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    if (t->scope && t->scopeDepth) memcpy(nsc, t->scope, sizeof(uint64_t) * t->scopeDepth);
    free(t->scope);
    t->scope = nsc;
    t->scopeCap = ns;
}

static inline JD_AI uint64_t scopeBase(const Thread* t) {
    return t->scopeDepth ? t->scope[t->scopeDepth - 1] : 0;
}
static inline JD_AI uint8_t* slotOf(Thread* t, uint32_t off) {
    return t->stack + scopeBase(t) + off;
}

static void pushFrame(Thread* t, const uint8_t* retP, uint64_t stackPtr, uint32_t scopeDepth,
                      uint64_t r14, uint64_t r15, uint32_t fnBase) {
    if (t->frameCount == t->frameCap) {
        t->frameCap = t->frameCap ? t->frameCap * 2 : 8;
        t->frames = (Frame*)xrealloc(t->frames, (size_t)t->frameCap * sizeof(Frame));
    }
    Frame* f = &t->frames[t->frameCount++];
    f->retP = retP;
    f->stackPtr = stackPtr;
    f->scopeDepth = scopeDepth;
    f->r14 = r14;
    f->r15 = r15;
    f->fnBase = fnBase;
}

static void pushHandler(Thread* t, const Handler* h) {
    if (t->handlerCount == t->handlerCap) {
        t->handlerCap = t->handlerCap ? t->handlerCap * 2 : 8;
        t->handlers = (Handler*)xrealloc(t->handlers, (size_t)t->handlerCap * sizeof(Handler));
    }
    t->handlers[t->handlerCount++] = *h;
}

static void threadRelease(Thread* t) {
    free(t->stack);
    t->stack = NULL;
    t->stackSize = 0;
    free(t->scope);
    t->scope = NULL;
    t->scopeCap = 0;
    t->statics = NULL;
    free(t->frames);
    t->frames = NULL;
    t->frameCount = t->frameCap = 0;
    free(t->handlers);
    t->handlers = NULL;
    t->handlerCount = t->handlerCap = 0;
}

/* ============================================================================
 * 栈 / 寄存器读写 helper（宽度由 TD 决定）
 * ========================================================================== */
static inline JD_AI void pushRaw(Thread* t, uint8_t td, uint64_t v) {
    const uint8_t w = tdBytes(td);
    ensureStack(t, t->stackPtr + w);
    storeRaw(t->stack + t->stackPtr, v, w);
    t->stackPtr += w;
}
static inline JD_AI uint64_t popRaw(Thread* t, uint8_t td) {
    const uint8_t w = tdBytes(td);
    t->stackPtr -= w;
    uint64_t r = loadRaw(t->stack + t->stackPtr, w);
    if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && w < 8) r = signExtend(r, w);
    return r;
}
static inline void pushU8(Thread* t, uint8_t v) {
    ensureStack(t, t->stackPtr + 1);
    t->stack[t->stackPtr++] = v;
}
static inline uint8_t popU8(Thread* t) {
    t->stackPtr -= 1;
    return t->stack[t->stackPtr];
}
static inline void pushU64(Thread* t, uint64_t v) {
    ensureStack(t, t->stackPtr + 8);
    storeRaw(t->stack + t->stackPtr, v, 8);
    t->stackPtr += 8;
}
static inline uint64_t popU64(Thread* t) {
    t->stackPtr -= 8;
    return loadRaw(t->stack + t->stackPtr, 8);
}
static inline float popF32(Thread* t) {
    t->stackPtr -= 4;
    float v;
    memcpy(&v, t->stack + t->stackPtr, 4);
    return v;
}
static inline double popF64(Thread* t) {
    t->stackPtr -= 8;
    double v;
    memcpy(&v, t->stack + t->stackPtr, 8);
    return v;
}
static inline void pushF32(Thread* t, float v) {
    ensureStack(t, t->stackPtr + 4);
    memcpy(t->stack + t->stackPtr, &v, 4);
    t->stackPtr += 4;
}
static inline void pushF64(Thread* t, double v) {
    ensureStack(t, t->stackPtr + 8);
    memcpy(t->stack + t->stackPtr, &v, 8);
    t->stackPtr += 8;
}

/* 与 withIntType / withFpType 的接受集合严格一致（含 TD_PTR） */
static inline bool tdIsInt(uint8_t td) {
    switch (td) {
        case TD_U8: case TD_U16: case TD_U32: case TD_U64:
        case TD_I8: case TD_I16: case TD_I32: case TD_I64:
        case TD_PTR: return true;
        default: return false;
    }
}
static inline bool tdIsFp(uint8_t td) { return td == TD_F32 || td == TD_F64; }

/* ============================================================================
 * EXTERN_CALL / DL_REG / DL_CALL：libffi 原样透传
 * ========================================================================== */
ExternFn externFn[256];

typedef struct DynReg {
    ffi_cif cif;
    ffi_type* atypes[32];
} DynReg;
static DynReg g_dynReg[256];

static ffi_type* ffiTypeFromName(const char* t) {
    if (!t) return NULL;
    if (!strcmp(t, "u8") || !strcmp(t, "i8")) return &ffi_type_uint8;
    if (!strcmp(t, "u16") || !strcmp(t, "i16")) return &ffi_type_uint16;
    if (!strcmp(t, "u32") || !strcmp(t, "i32")) return &ffi_type_uint32;
    if (!strcmp(t, "u64") || !strcmp(t, "i64")) return &ffi_type_uint64;
    if (!strcmp(t, "f32")) return &ffi_type_float;
    if (!strcmp(t, "f64")) return &ffi_type_double;
    if (!strcmp(t, "ptr")) return &ffi_type_pointer;
    if (!strcmp(t, "void")) return &ffi_type_void;
    return NULL;
}

/* 解析 "ret(a,b,...)"；成功返回 0 */
static int parseSigString(const char* sig, ffi_type** rtype, ffi_type** atypes, unsigned* nargs) {
    *rtype = NULL;
    *nargs = 0;
    if (!sig) return 1;
    const size_t len = strlen(sig);
    if (len == 0 || sig[len - 1] != ')') return 1;
    const char* lp = strchr(sig, '(');
    if (!lp) return 1;
    char ret[32];
    const size_t rn = (size_t)(lp - sig);
    if (rn >= sizeof(ret)) return 2;
    memcpy(ret, sig, rn);
    ret[rn] = '\0';
    *rtype = ffiTypeFromName(ret);
    if (!*rtype) return 2;
    const char* args = lp + 1;
    const size_t argsLen = len - (size_t)(args - sig) - 1; /* 去掉结尾 ')' */
    if (argsLen == 0) return 0;
    char buf[512];
    if (argsLen >= sizeof(buf)) return 2;
    memcpy(buf, args, argsLen);
    buf[argsLen] = '\0';
    size_t start = 0;
    for (;;) {
        char* comma = strchr(buf + start, ',');
        if (comma) *comma = '\0';
        ffi_type* ft = ffiTypeFromName(buf + start);
        if (!ft) return 2;
        if (*nargs >= 32) return 2;
        atypes[(*nargs)++] = ft;
        if (!comma) break;
        start = (size_t)(comma - buf) + 1;
    }
    return 0;
}

int32_t dlRegister(void* fn, const char* sig) {
    if (!fn || !sig) return -1;
    ffi_type* rtype = NULL;
    ffi_type* atypes[32];
    unsigned nargs = 0;
    if (parseSigString(sig, &rtype, atypes, &nargs) != 0) return -1;
    unsigned idx = 0;
    while (idx < 256 && externFn[idx].cif != NULL) ++idx;
    if (idx >= 256) return -1;
    DynReg* slot = &g_dynReg[idx];
    for (unsigned i = 0; i < nargs; ++i) slot->atypes[i] = atypes[i];
    if (ffi_prep_cif(&slot->cif, FFI_DEFAULT_ABI, nargs, rtype, slot->atypes) != FFI_OK) return -1;
    externFn[idx].cif = &slot->cif;
    externFn[idx].fn = fn;
    return (int32_t)idx;
}

/* ============================================================================
 * 宿主内建 extern：tid() / shared_buf()
 * ========================================================================== */
_Thread_local int jadeight_thread_id = 0;
_Alignas(8) static uint64_t g_sharedBuf[16]; /* 128 字节共享缓冲区（所有线程同一地址） */

uint32_t jadeight_thunk_tid(void) { return (uint32_t)jadeight_thread_id; }
uint64_t jadeight_thunk_shared_buf(void) { return (uint64_t)(uintptr_t)g_sharedBuf; }

void vmRegisterHostExterns(void) {
    static ffi_cif cifTid, cifBuf;
    static int prepared = 0;
    if (!prepared) {
        ffi_prep_cif(&cifTid, FFI_DEFAULT_ABI, 0, &ffi_type_uint32, NULL);
        ffi_prep_cif(&cifBuf, FFI_DEFAULT_ABI, 0, &ffi_type_uint64, NULL);
        prepared = 1;
    }
    for (int i = 0; i < 256; ++i) {
        if (externFn[i].fn == NULL) {
            externFn[i].cif = &cifTid;
            externFn[i].fn = (void*)&jadeight_thunk_tid;
            break;
        }
    }
    for (int i = 0; i < 256; ++i) {
        if (externFn[i].fn == NULL) {
            externFn[i].cif = &cifBuf;
            externFn[i].fn = (void*)&jadeight_thunk_shared_buf;
            break;
        }
    }
}

/* ============================================================================
 * manifest 解析 + 注册（j8run 的等价实现）
 * ============================================================================
 * 格式：每行 name:rettype(arg1,arg2,...)；# 开头注释。
 * 输出走 stderr（C 版约定：stdout 只留程序本身的输出）。
 */
typedef struct ExternSig {
    char name[128];
    char ret[32];
    char args[16][32];
    int nargs;
} ExternSig;

static int parseManifest(const char* path, ExternSig* sigs, int maxSigs) {
    FILE* fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "jadeightc: cannot open extern manifest: %s\n", path);
        return 0;
    }
    int n = 0;
    char line[1024];
    while (fgets(line, sizeof(line), fp) && n < maxSigs) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;
        char* colon = strchr(line, ':');
        if (!colon) continue;
        char* lparen = strchr(colon, '(');
        char* rparen = lparen ? strchr(lparen, ')') : NULL;
        if (!lparen || !rparen) continue;
        ExternSig* s = &sigs[n];
        memset(s, 0, sizeof(*s));
        const size_t nameLen = (size_t)(colon - line);
        if (nameLen >= sizeof(s->name)) continue;
        memcpy(s->name, line, nameLen);
        s->name[nameLen] = '\0';
        const size_t retLen = (size_t)(lparen - colon - 1);
        if (retLen >= sizeof(s->ret)) continue;
        memcpy(s->ret, colon + 1, retLen);
        s->ret[retLen] = '\0';
        /* 参数表 */
        char argbuf[512];
        const size_t argsLen = (size_t)(rparen - lparen - 1);
        if (argsLen >= sizeof(argbuf)) continue;
        memcpy(argbuf, lparen + 1, argsLen);
        argbuf[argsLen] = '\0';
        if (argsLen > 0) {
            size_t pos = 0;
            while (pos <= argsLen && s->nargs < 16) {
                char* comma = strchr(argbuf + pos, ',');
                if (comma) *comma = '\0';
                const char* a = argbuf + pos;
                if (*a) {
                    size_t alen = strlen(a);
                    if (alen >= sizeof(s->args[0])) break;
                    memcpy(s->args[s->nargs], a, alen + 1);
                    s->nargs++;
                }
                if (!comma) break;
                pos = (size_t)(comma - argbuf) + 1;
            }
        }
        ++n;
    }
    fclose(fp);
    return n;
}

static void* hostExtern(const char* name) {
    if (!strcmp(name, "tid")) return (void*)&jadeight_thunk_tid;
    if (!strcmp(name, "shared_buf")) return (void*)&jadeight_thunk_shared_buf;
    return NULL;
}

int vmRegisterExterns(const char* manifestPath, const char* const* libs, int libCount) {
    static ExternSig sigs[256];
    const int n = parseManifest(manifestPath, sigs, 256);
    static void* handles[8];
    int handleCount = 0;
    int registered = 0;
    for (int idx = 0; idx < n && idx < 256; ++idx) {
        const ExternSig* s = &sigs[idx];
        void* fn = hostExtern(s->name);
        if (!fn) {
            for (int li = 0; li < libCount; ++li) {
                const char* lib = libs[li];
                if (!lib || !lib[0]) {
                    fn = dlsym(RTLD_DEFAULT, s->name);
                } else {
                    void* h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
                    if (h) {
                        fn = dlsym(h, s->name);
                        if (handleCount < 8) handles[handleCount++] = h;
                    }
                }
                if (fn) break;
            }
        }
        /* 符号没找到也要登记签名：这样 EXTERN_CALL 会抛"库不可用"（可 try/catch），
         * 而不是让 vmRegisterHostExterns 占位填进来的 tid/shared_buf 被当成它调用。 */
        if (!fn) fprintf(stderr, "jadeightc: extern[%d] '%s' not found（调用时会抛异常）\n", idx, s->name);
        ffi_type* rtype = ffiTypeFromName(s->ret);
        ffi_type* atypes[16];
        bool ok = (rtype != NULL);
        for (int i = 0; i < s->nargs && ok; ++i) {
            atypes[i] = ffiTypeFromName(s->args[i]);
            if (!atypes[i]) ok = false;
        }
        if (!ok) {
            fprintf(stderr, "jadeightc: bad signature for '%s'\n", s->name);
            continue;
        }
        /* cif 与 arg_types 必须长期存活：静态池 */
        static ffi_cif cifs[256];
        static ffi_type* argSets[256][16];
        for (int i = 0; i < s->nargs; ++i) argSets[idx][i] = atypes[i];
        if (ffi_prep_cif(&cifs[idx], FFI_DEFAULT_ABI, (unsigned)s->nargs, rtype, argSets[idx]) !=
            FFI_OK) {
            fprintf(stderr, "jadeightc: ffi_prep_cif failed for '%s'\n", s->name);
            continue;
        }
        externFn[idx].cif = &cifs[idx];
        externFn[idx].fn = fn;
        if (fn) fprintf(stderr, "jadeightc: registered extern[%d] %s\n", idx, s->name);
        ++registered;
    }
    (void)handles;
    (void)handleCount;
    return registered;
}

/* ============================================================================
 * 异常展开 / 未捕获错误
 * ========================================================================== */
void uncaughtError(Thread* t) {
    fprintf(stderr, "jadeight: uncaught error: %s\n",
            t->errorMsg[0] ? t->errorMsg : "unknown error");
    atomic_store(&t->state, 2);
    t->exitCode = 3;
}

/* 没有处理器时返回 NULL（调用方负责报错并终止线程） */
static const uint8_t* unwindToHandler(Thread* t, const char* msg) {
    if (msg) snprintf(t->errorMsg, sizeof(t->errorMsg), "%s", msg);
    if (t->handlerCount == 0) return NULL;
    const Handler h = t->handlers[--t->handlerCount];
    while (t->frameCount > h.frameDepth) t->frameCount--;
    t->stackPtr = h.stackPtr;
    t->scopeDepth = h.scopeDepth;
    t->regs[14] = h.r14;
    t->regs[15] = h.r15;
    t->fnBase = h.fnBase;
    return h.retP;
}

/* JIT 指令：C 版不支持 */
static void unsupportedInstr(Thread* t, const char* name) {
    fprintf(stderr, "jadeight: unsupported instruction: %s (JIT not ported in the C VM)\n", name);
    atomic_store(&t->state, 2);
    t->exitCode = 1;
}

/* ============================================================================
 * 解释器：computed goto
 * ========================================================================== */
void execute(Thread* t) {
    VM* vm = t->vm;
    const save* mod = &vm->module;
    const uint8_t* base = t->base;
    const uint8_t* p = t->p;
    uint64_t* regs = t->regs;

    static void* tbl[256];
    static atomic_int tblInit = 0;
    if (!atomic_load_explicit(&tblInit, memory_order_acquire)) {
        for (int i = 0; i < 256; ++i) tbl[i] = &&L_TRAP;
        tbl[OP_NOP] = &&L_NOP;           tbl[OP_HALT] = &&L_HALT;
        tbl[OP_JMP] = &&L_JMP;           tbl[OP_BRANCH] = &&L_BRANCH;
        tbl[OP_CALL] = &&L_CALL;
        tbl[OP_CALL_IND] = &&L_CALL_IND; tbl[OP_RET] = &&L_RET;
        tbl[OP_JMP_IND] = &&L_JMP_IND;
        tbl[OP_TRY_BEGIN] = &&L_TRY_BEGIN; tbl[OP_THROW] = &&L_THROW;
        tbl[OP_TRY_END] = &&L_TRY_END;
        tbl[OP_STACK_INIT] = &&L_STACK_INIT; tbl[OP_SCOPE_PUSH] = &&L_SCOPE_PUSH;
        tbl[OP_SCOPE_POP] = &&L_SCOPE_POP;   tbl[OP_STACK_MOVE] = &&L_STACK_MOVE;
        tbl[OP_STACK_ALLOC] = &&L_STACK_ALLOC;
        tbl[OP_LOAD] = &&L_LOAD;         tbl[OP_STORE] = &&L_STORE;
        tbl[OP_LEA] = &&L_LEA;           tbl[OP_NEW_HEAP] = &&L_NEW_HEAP;
        tbl[OP_DEL_HEAP] = &&L_DEL_HEAP; tbl[OP_NEW_ARRAY] = &&L_NEW_ARRAY;
        tbl[OP_FREE_ARRAY] = &&L_FREE_ARRAY; tbl[OP_MEMCPY] = &&L_MEMCPY;
        tbl[OP_GET_ADDRS] = &&L_GET_ADDRS;
        tbl[OP_MOVI] = &&L_MOVI;         tbl[OP_MOV] = &&L_MOV;
        tbl[OP_PUSH_REG] = &&L_PUSH_REG; tbl[OP_POP_REG] = &&L_POP_REG;
        tbl[OP_PUSH_IMM] = &&L_PUSH_IMM;
        tbl[OP_ADD] = &&L_ADD; tbl[OP_SUB] = &&L_SUB; tbl[OP_MUL] = &&L_MUL;
        tbl[OP_DIV] = &&L_DIV; tbl[OP_REM] = &&L_REM; tbl[OP_NEG] = &&L_NEG;
        tbl[OP_SHL] = &&L_SHL; tbl[OP_SHR] = &&L_SHR; tbl[OP_AND] = &&L_AND;
        tbl[OP_OR] = &&L_OR;   tbl[OP_XOR] = &&L_XOR; tbl[OP_NOT] = &&L_NOT;
        tbl[OP_CMP] = &&L_CMP; tbl[OP_SQRT] = &&L_SQRT; tbl[OP_LOG] = &&L_LOG;
        tbl[OP_CVT] = &&L_CVT; tbl[OP_COUT] = &&L_COUT;
        tbl[OP_GET_SYSTEM] = &&L_GET_SYSTEM; tbl[OP_EXTERN_CALL] = &&L_EXTERN_CALL;
        tbl[OP_DL_REG] = &&L_DL_REG; tbl[OP_DL_CALL] = &&L_DL_CALL;
        tbl[OP_JIT_SUBMIT] = &&L_JIT_SUBMIT;
        tbl[OP_JIT_COMPILE] = &&L_JIT_COMPILE; tbl[OP_CALL_NATIVE] = &&L_CALL_NATIVE;
        tbl[OP_ATOMIC_LOAD] = &&L_ATOMIC_LOAD; tbl[OP_ATOMIC_STORE] = &&L_ATOMIC_STORE;
        tbl[OP_ATOMIC_XCHG] = &&L_ATOMIC_XCHG; tbl[OP_ATOMIC_CAS] = &&L_ATOMIC_CAS;
        tbl[OP_ATOMIC_ADD] = &&L_ATOMIC_ADD;
        tbl[OP_FUNC_ADDR] = &&L_FUNC_ADDR;
        tbl[OP_THREAD_SPAWN] = &&L_THREAD_SPAWN; tbl[OP_THREAD_JOIN] = &&L_THREAD_JOIN;
        tbl[OP_THREAD_EXIT] = &&L_THREAD_EXIT;   tbl[OP_THREAD_SELF] = &&L_THREAD_SELF;
        tbl[OP_THREAD_YIELD] = &&L_THREAD_YIELD;
        tbl[OP_PROC_SPAWN] = &&L_PROC_SPAWN; tbl[OP_PROC_WAIT] = &&L_PROC_WAIT;
        tbl[OP_PROC_EXIT] = &&L_PROC_EXIT;   tbl[OP_PROC_SELF] = &&L_PROC_SELF;
        tbl[OP_PROC_SHARE] = &&L_PROC_SHARE;
        atomic_store_explicit(&tblInit, 1, memory_order_release);
    }

#define DISPATCH do { goto *tbl[*p]; } while (0)
#define NEXT(n)  do { p += (n); DISPATCH; } while (0)
#define SCOPE_BASE (scopeBase(t))
#define SLOT(off)  (t->stack + SCOPE_BASE + (off))
#define RAISE(msg) do { \
    const uint8_t* tg_ = unwindToHandler(t, (msg)); \
    if (!tg_) { uncaughtError(t); goto L_END; } \
    p = tg_; DISPATCH; \
} while (0)

    DISPATCH;

    /* ---------------- 控制流 ---------------- */
    L_NOP: NEXT(1);
    L_HALT:
        atomic_store(&t->state, 1);
        t->exitCode = 0;
        goto L_END;
    L_TRAP:
        atomic_store(&t->state, 2);
        t->exitCode = 1;
        goto L_END;

    L_JMP: {
        const uint32_t target = (uint32_t)loadRaw(p + 1, 4);
        p = base + t->fnBase + target;
        DISPATCH;
    }
    L_BRANCH: {
        const uint32_t target = (uint32_t)loadRaw(p + 1, 4);
        const uint8_t cond = popU8(t);
        p = cond ? base + t->fnBase + target : p + 5;
        DISPATCH;
    }
    L_JMP_IND: {
        const uint64_t abs = popU64(t);
        p = (const uint8_t*)(uintptr_t)abs;
        t->fnBase = (uint32_t)(p - base);
        DISPATCH;
    }

    /* TRY_BEGIN(label)：压异常处理帧；THROW(msgOff)：抛错；TRY_END：正常结束 try */
    L_TRY_BEGIN: {
        Handler h;
        h.retP = base + t->fnBase + (uint32_t)loadRaw(p + 1, 4);
        h.fnBase = t->fnBase;
        h.stackPtr = t->stackPtr;
        h.scopeDepth = t->scopeDepth;
        h.r14 = regs[14];
        h.r15 = regs[15];
        h.frameDepth = t->frameCount;
        pushHandler(t, &h);
        NEXT(5);
    }
    L_TRY_END: {
        if (t->handlerCount > 0) t->handlerCount--;
        NEXT(1);
    }
    L_THROW: {
        const uint32_t msgOff = (uint32_t)loadRaw(p + 1, 4);
        const char* msg = (const char*)(base + t->fnBase + msgOff);
        RAISE(msg);
    }

    /* CALL(funcIdx:u16, argBaseOff:u32, retOff:u32) */
    L_CALL: {
        const uint16_t idx = (uint16_t)loadRaw(p + 1, 2);
        const uint32_t argOff = (uint32_t)loadRaw(p + 3, 4);
        const uint32_t retOff = (uint32_t)loadRaw(p + 7, 4);
        if (idx >= (uint16_t)mod->funcCount) goto L_TRAP;
        p += 11;
        const uint64_t sb = SCOPE_BASE;
        pushFrame(t, p, t->stackPtr, t->scopeDepth, regs[14], regs[15], t->fnBase);
        regs[15] = (uint64_t)(uintptr_t)(t->stack + sb + argOff); /* 参数基址 */
        regs[14] = (uint64_t)(uintptr_t)(t->stack + sb + retOff); /* 返回值地址 */
        t->fnBase = mod->funcs[idx].entry;
        p = base + t->fnBase;
        DISPATCH;
    }
    L_CALL_IND: {
        const uint8_t reg = (uint8_t)(p[1] & 0x0F);
        const uint32_t argOff = (uint32_t)loadRaw(p + 2, 4);
        const uint32_t retOff = (uint32_t)loadRaw(p + 6, 4);
        const uint64_t target = regs[reg];
        p += 10;
        const uint64_t sb = SCOPE_BASE;
        pushFrame(t, p, t->stackPtr, t->scopeDepth, regs[14], regs[15], t->fnBase);
        regs[15] = (uint64_t)(uintptr_t)(t->stack + sb + argOff);
        regs[14] = (uint64_t)(uintptr_t)(t->stack + sb + retOff);
        p = (const uint8_t*)(uintptr_t)target;
        t->fnBase = (uint32_t)(p - base);
        DISPATCH;
    }
    L_RET: {
        /* 帧数降到 frameFloor（本函数入口深度）＝ 本函数返回 */
        if (t->frameCount <= t->frameFloor) {
            atomic_store(&t->state, 1);
            t->exitCode = 0;
            goto L_END;
        }
        const Frame f = t->frames[--t->frameCount];
        while (t->handlerCount > 0 && t->handlers[t->handlerCount - 1].frameDepth > t->frameCount)
            t->handlerCount--;
        p = f.retP;
        t->stackPtr = f.stackPtr;
        t->scopeDepth = f.scopeDepth;
        t->fnBase = f.fnBase;
        regs[14] = f.r14;
        regs[15] = f.r15;
        DISPATCH;
    }

    /* ---------------- 栈 / 作用域 ---------------- */
    L_STACK_INIT: {
        const uint32_t size = (uint32_t)loadRaw(p + 1, 4);
        const uint32_t scopeSize = (uint32_t)loadRaw(p + 5, 4);
        const uint64_t fb = t->frames[t->frameCount - 1].stackPtr;
        ensureStack(t, fb + size);
        t->stackPtr = fb;
        ensureScope(t, t->scopeDepth + scopeSize + 1);
        t->scope[t->scopeDepth] = fb;
        t->scopeDepth++;
        NEXT(9);
    }
    L_SCOPE_PUSH: {
        ensureScope(t, t->scopeDepth + 1);
        t->scope[t->scopeDepth] = t->stackPtr;
        t->scopeDepth++;
        NEXT(1);
    }
    L_SCOPE_POP: {
        /* 必须先读 scope[depth-1] 再减 depth（顺序反了会退到外层作用域） */
        if (t->scopeDepth > 0) {
            t->stackPtr = SCOPE_BASE;
            t->scopeDepth--;
        }
        NEXT(1);
    }
    L_STACK_MOVE: {
        t->stackPtr -= (uint32_t)loadRaw(p + 1, 4);
        NEXT(5);
    }
    L_STACK_ALLOC: {
        const uint64_t n = loadRaw(p + 1, 8);
        ensureStack(t, t->stackPtr + n);
        t->stackPtr += n;
        NEXT(9);
    }

    /* ---------------- 内存 ---------------- */
    L_LOAD: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        if (!tdValid(td)) goto L_TRAP;
        const uint8_t* addr = (mode == 0) ? SLOT(off)
                                          : (const uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        uint64_t raw = loadRaw(addr, tdBytes(td));
        if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && tdBytes(td) < 8)
            raw = signExtend(raw, tdBytes(td));
        regs[r] = raw;
        NEXT(8);
    }
    L_STORE: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        if (!tdValid(td)) goto L_TRAP;
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        storeRaw(addr, regs[r], tdBytes(td));
        NEXT(8);
    }
    L_LEA: {
        const uint8_t mode = p[1];
        const uint32_t off = (uint32_t)loadRaw(p + 2, 4);
        const uint64_t v = (mode == 0) ? (uint64_t)(uintptr_t)SLOT(off) : loadRaw(SLOT(off), 8);
        pushU64(t, v);
        NEXT(6);
    }
    L_NEW_HEAP: {
        const uint32_t off = (uint32_t)loadRaw(p + 1, 4);
        const uint64_t size = loadRaw(p + 5, 8);
        uint8_t* mem = (uint8_t*)malloc((size_t)(size ? size : 1));
        storeRaw(SLOT(off), (uint64_t)(uintptr_t)mem, 8);
        NEXT(13);
    }
    L_DEL_HEAP: {
        const uint32_t off = (uint32_t)loadRaw(p + 1, 4);
        free((void*)(uintptr_t)loadRaw(SLOT(off), 8));
        NEXT(5);
    }
    L_NEW_ARRAY: {
        const uint64_t size = loadRaw(p + 1, 8);
        const uint32_t off = (uint32_t)loadRaw(p + 9, 4);
        uint8_t* mem = (uint8_t*)malloc((size_t)(size ? size : 1));
        storeRaw(SLOT(off), (uint64_t)(uintptr_t)mem, 8);
        NEXT(13);
    }
    L_FREE_ARRAY: {
        const uint32_t off = (uint32_t)loadRaw(p + 1, 4);
        free((void*)(uintptr_t)loadRaw(SLOT(off), 8));
        NEXT(5);
    }
    L_MEMCPY: {
        const uint8_t dm = p[1];
        const uint64_t dOff = loadRaw(p + 2, 8);
        const uint8_t sm = p[10];
        const uint64_t sOff = loadRaw(p + 11, 8);
        const uint64_t n = loadRaw(p + 19, 8);
        uint8_t* dst = (dm == 0) ? SLOT(dOff) : (uint8_t*)(uintptr_t)loadRaw(SLOT(dOff), 8);
        const uint8_t* src = (sm == 0) ? SLOT(sOff)
                                       : (const uint8_t*)(uintptr_t)loadRaw(SLOT(sOff), 8);
        memcpy(dst, src, (size_t)n);
        NEXT(27);
    }
    L_GET_ADDRS: {
        pushU64(t, (uint64_t)(uintptr_t)base);
        pushU64(t, (uint64_t)(uintptr_t)&mod->sizeField);
        pushU64(t, (uint64_t)(uintptr_t)t);
        pushU64(t, (uint64_t)(uintptr_t)vm->mgr);
        NEXT(1);
    }

    /* ---------------- 移动 / 立即数 ---------------- */
    L_MOVI: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        if (!tdValid(td)) goto L_TRAP;
        const uint8_t w = tdBytes(td);
        uint64_t v = loadRaw(p + 3, w);
        if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && w < 8) v = signExtend(v, w);
        regs[r] = v;
        NEXT(3 + w);
    }
    L_MOV: {
        regs[p[1] & 0x0F] = regs[p[2] & 0x0F];
        NEXT(3);
    }
    L_PUSH_REG: {
        const uint8_t td = p[1];
        if (!tdValid(td)) goto L_TRAP;
        pushRaw(t, td, regs[p[2] & 0x0F]);
        NEXT(3);
    }
    L_POP_REG: {
        const uint8_t td = p[1];
        if (!tdValid(td)) goto L_TRAP;
        regs[p[2] & 0x0F] = popRaw(t, td);
        NEXT(3);
    }
    L_PUSH_IMM: {
        const uint8_t td = p[1];
        if (!tdValid(td)) goto L_TRAP;
        const uint8_t w = tdBytes(td);
        uint64_t v = loadRaw(p + 2, w);
        if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && w < 8) v = signExtend(v, w);
        pushRaw(t, td, v);
        NEXT(2 + w);
    }

    /* ---------------- 算术（td 决定宽度/符号/浮点） ---------------- */
    L_ADD: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            pushRaw(t, td, a + b);
        } else if (tdIsFp(td)) {
            if (td == TD_F32) {
                const float b = popF32(t), a = popF32(t);
                pushF32(t, a + b);
            } else {
                const double b = popF64(t), a = popF64(t);
                pushF64(t, a + b);
            }
        } else goto L_TRAP;
        DISPATCH;
    }
    L_SUB: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            pushRaw(t, td, a - b);
        } else if (tdIsFp(td)) {
            if (td == TD_F32) {
                const float b = popF32(t), a = popF32(t);
                pushF32(t, a - b);
            } else {
                const double b = popF64(t), a = popF64(t);
                pushF64(t, a - b);
            }
        } else goto L_TRAP;
        DISPATCH;
    }
    L_MUL: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            pushRaw(t, td, a * b);
        } else if (tdIsFp(td)) {
            if (td == TD_F32) {
                const float b = popF32(t), a = popF32(t);
                pushF32(t, a * b);
            } else {
                const double b = popF64(t), a = popF64(t);
                pushF64(t, a * b);
            }
        } else goto L_TRAP;
        DISPATCH;
    }
    L_DIV: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint8_t w = tdBytes(td);
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            if (b == 0) RAISE("integer division by zero"); /* 整数除零抛异常 */
            uint64_t r = 0;
            if (tdSigned(td)) {
                const int64_t sa = (int64_t)a, sb = (int64_t)b;
                if (w < 8) {
                    const int64_t mn = -((int64_t)1 << (w * 8 - 1));
                    r = (sa == mn && sb == -1) ? a : (uint64_t)(sa / sb);
                } else {
                    r = (sa == INT64_MIN && sb == -1) ? a : (uint64_t)(sa / sb);
                }
            } else {
                r = a / b;
            }
            pushRaw(t, td, r);
        } else if (tdIsFp(td)) {
            /* 浮点除零保持 IEEE */
            if (td == TD_F32) {
                const float b = popF32(t), a = popF32(t);
                pushF32(t, a / b);
            } else {
                const double b = popF64(t), a = popF64(t);
                pushF64(t, a / b);
            }
        } else goto L_TRAP;
        DISPATCH;
    }
    L_REM: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint8_t w = tdBytes(td);
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            if (b == 0) RAISE("integer remainder by zero");
            uint64_t r = 0;
            if (tdSigned(td)) {
                const int64_t sa = (int64_t)a, sb = (int64_t)b;
                if (w < 8) {
                    const int64_t mn = -((int64_t)1 << (w * 8 - 1));
                    r = (sa == mn && sb == -1) ? 0 : (uint64_t)(sa % sb);
                } else {
                    r = (sa == INT64_MIN && sb == -1) ? 0 : (uint64_t)(sa % sb);
                }
            } else {
                r = a % b;
            }
            pushRaw(t, td, r);
        } else goto L_TRAP;
        DISPATCH;
    }
    L_NEG: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint64_t a = popRaw(t, td);
            pushRaw(t, td, (uint64_t)0 - a);
        } else if (tdIsFp(td)) {
            if (td == TD_F32) pushF32(t, -popF32(t));
            else pushF64(t, -popF64(t));
        } else goto L_TRAP;
        DISPATCH;
    }

    /* ---------------- 位运算 ---------------- */
    L_SHL: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t b = popRaw(t, td), a = popRaw(t, td);
        const unsigned sh = (unsigned)(b & (uint64_t)(8 * tdBytes(td) - 1));
        pushRaw(t, td, a << sh);
        DISPATCH;
    }
    L_SHR: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t b = popRaw(t, td), a = popRaw(t, td);
        const unsigned sh = (unsigned)(b & (uint64_t)(8 * tdBytes(td) - 1));
        if (tdSigned(td)) pushRaw(t, td, (uint64_t)((int64_t)a >> sh));
        else pushRaw(t, td, a >> sh);
        DISPATCH;
    }
    L_AND: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t b = popRaw(t, td), a = popRaw(t, td);
        pushRaw(t, td, a & b);
        DISPATCH;
    }
    L_OR: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t b = popRaw(t, td), a = popRaw(t, td);
        pushRaw(t, td, a | b);
        DISPATCH;
    }
    L_XOR: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t b = popRaw(t, td), a = popRaw(t, td);
        pushRaw(t, td, a ^ b);
        DISPATCH;
    }
    L_NOT: {
        const uint8_t td = p[1];
        p += 2;
        if (!tdIsInt(td)) goto L_TRAP;
        const uint64_t a = popRaw(t, td);
        pushRaw(t, td, ~a);
        DISPATCH;
    }

    /* ---------------- 比较 / 数学 ---------------- */
    L_CMP: {
        const uint8_t sub = p[1];
        const uint8_t td = p[2];
        p += 3;
        bool res = false;
        if (tdIsInt(td)) {
            const uint64_t b = popRaw(t, td), a = popRaw(t, td);
            if (tdSigned(td)) {
                const int64_t sa = (int64_t)a, sb = (int64_t)b;
                switch (sub) {
                    case CMP_LT: res = sa < sb; break;
                    case CMP_LE: res = sa <= sb; break;
                    case CMP_EQ: res = sa == sb; break;
                    case CMP_NE: res = sa != sb; break;
                    case CMP_GT: res = sa > sb; break;
                    case CMP_GE: res = sa >= sb; break;
                    default: res = false; break;
                }
            } else {
                switch (sub) {
                    case CMP_LT: res = a < b; break;
                    case CMP_LE: res = a <= b; break;
                    case CMP_EQ: res = a == b; break;
                    case CMP_NE: res = a != b; break;
                    case CMP_GT: res = a > b; break;
                    case CMP_GE: res = a >= b; break;
                    default: res = false; break;
                }
            }
        } else if (tdIsFp(td)) {
            const double b = (td == TD_F32) ? (double)popF32(t) : popF64(t);
            const double a = (td == TD_F32) ? (double)popF32(t) : popF64(t);
            switch (sub) {
                case CMP_LT: res = a < b; break;
                case CMP_LE: res = a <= b; break;
                case CMP_EQ: res = a == b; break;
                case CMP_NE: res = a != b; break;
                case CMP_GT: res = a > b; break;
                case CMP_GE: res = a >= b; break;
                default: res = false; break;
            }
        } else goto L_TRAP;
        pushU8(t, res ? (uint8_t)1 : (uint8_t)0);
        DISPATCH;
    }
    L_SQRT: {
        const uint8_t td = p[1];
        p += 2;
        double v;
        if (td == TD_F32) v = (double)popF32(t);
        else if (td == TD_F64) v = popF64(t);
        else if (tdIsInt(td)) v = (tdSigned(td) ? (double)(int64_t)popRaw(t, td) : (double)popRaw(t, td));
        else goto L_TRAP;
        pushF64(t, sqrt(v));
        DISPATCH;
    }
    L_LOG: {
        const uint8_t td = p[1];
        p += 2;
        double v;
        if (td == TD_F32) v = (double)popF32(t);
        else if (td == TD_F64) v = popF64(t);
        else if (tdIsInt(td)) v = (tdSigned(td) ? (double)(int64_t)popRaw(t, td) : (double)popRaw(t, td));
        else goto L_TRAP;
        pushF64(t, log(v));
        DISPATCH;
    }

    /* ---------------- 转换（src/dst 两个 td） ---------------- */
    L_CVT: {
        const uint8_t src = p[1], dst = p[2];
        p += 3;
        long double v = 0;
        if (tdFloat(src)) {
            v = (src == TD_F32) ? (long double)popF32(t) : (long double)popF64(t);
        } else {
            const uint8_t w = tdBytes(src);
            t->stackPtr -= w;
            uint64_t raw = loadRaw(t->stack + t->stackPtr, w);
            if (tdSigned(src) && w < 8) raw = signExtend(raw, w);
            v = tdSigned(src) ? (long double)(int64_t)raw : (long double)raw;
        }
        if (tdFloat(dst)) {
            if (dst == TD_F32) pushF32(t, (float)v);
            else pushF64(t, (double)v);
        } else {
            const uint8_t w = tdBytes(dst);
            ensureStack(t, t->stackPtr + w);
            storeRaw(t->stack + t->stackPtr, (uint64_t)((int64_t)v), w);
            t->stackPtr += w;
        }
        DISPATCH;
    }

    /* ---------------- IO / 系统 / FFI ---------------- */
    L_COUT: {
        const uint8_t td = p[1];
        p += 2;
        if (tdIsInt(td)) {
            const uint64_t v = popRaw(t, td);
            if (tdBytes(td) == 1) {
                putchar((int)(unsigned char)v);
            } else if (tdSigned(td)) {
                printf("%lld", (long long)(int64_t)v);
            } else {
                printf("%llu", (unsigned long long)v);
            }
        } else if (tdIsFp(td)) {
            const double v = (td == TD_F32) ? (double)popF32(t) : popF64(t);
            printf("%g", v);
        } else goto L_TRAP;
        DISPATCH;
    }
    L_GET_SYSTEM: {
        uint64_t info = 0;
#if defined(_WIN32)
        info = 2;
#elif defined(__APPLE__)
        info = 3;
#elif defined(__linux__)
        info = 1;
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
        info = 4;
#else
        info = 5;
#endif
#if defined(__x86_64__) || defined(_M_X64)
        info |= (1ULL << 16);
#elif defined(__aarch64__) || defined(_M_ARM64)
        info |= (2ULL << 16);
#elif defined(__riscv)
        info |= (3ULL << 16);
#else
        info |= (4ULL << 16);
#endif
        pushU64(t, info);
        NEXT(1);
    }
    L_EXTERN_CALL: {
        const uint8_t idx = p[1];
        const uint32_t argOff = (uint32_t)loadRaw(p + 2, 4);
        const uint32_t retOff = (uint32_t)loadRaw(p + 6, 4);
        /* 库没解析出来时**抛异常**（可被 try/catch 捕获），而不是直接 trap */
        if (externFn[idx].cif == NULL || externFn[idx].fn == NULL) {
            char mbuf[192];
            snprintf(mbuf, sizeof(mbuf), "外部函数 #%u 不可用：%s", (unsigned)idx,
                     externFn[idx].cif ? "所需库未能解析（本平台无匹配构建，下载也失败）"
                                       : "宿主没有注册它的签名");
            RAISE(mbuf);
        }
        const ffi_cif* cif = externFn[idx].cif;
        void* avalue[64];
        uint8_t* ap = SLOT(argOff);
        for (unsigned i = 0; i < cif->nargs && i < 64; ++i) {
            avalue[i] = ap;
            ap += cif->arg_types[i]->size;
        }
        ffi_call((ffi_cif*)cif, FFI_FN(externFn[idx].fn), SLOT(retOff), avalue);
        NEXT(10);
    }
    L_DL_REG: {
        const uint32_t fnOff = (uint32_t)loadRaw(p + 1, 4);
        const uint32_t sigOff = (uint32_t)loadRaw(p + 5, 4);
        const uint32_t outOff = (uint32_t)loadRaw(p + 9, 4);
        void* fn = (void*)(uintptr_t)loadRaw(SLOT(fnOff), 8);
        const char* sig = (const char*)(uintptr_t)loadRaw(SLOT(sigOff), 8);
        const int32_t idx = dlRegister(fn, sig);
        storeRaw(SLOT(outOff), (uint64_t)(int64_t)idx, 8);
        NEXT(13);
    }
    L_DL_CALL: {
        const uint32_t idxOff = (uint32_t)loadRaw(p + 1, 4);
        const uint32_t argOff = (uint32_t)loadRaw(p + 5, 4);
        const uint32_t retOff = (uint32_t)loadRaw(p + 9, 4);
        const uint8_t idx = (uint8_t)(loadRaw(SLOT(idxOff), 8) & 0xFF);
        if (externFn[idx].cif == NULL || externFn[idx].fn == NULL) {
            char mbuf[192];
            snprintf(mbuf, sizeof(mbuf), "动态注册函数 #%u 不可用（未注册或库未解析）", (unsigned)idx);
            RAISE(mbuf);
        }
        const ffi_cif* cif = externFn[idx].cif;
        void* avalue[64];
        uint8_t* ap = SLOT(argOff);
        for (unsigned i = 0; i < cif->nargs && i < 64; ++i) {
            avalue[i] = ap;
            ap += cif->arg_types[i]->size;
        }
        ffi_call((ffi_cif*)cif, FFI_FN(externFn[idx].fn), SLOT(retOff), avalue);
        NEXT(13);
    }
    /* JIT 相关：C 版不移植 */
    L_JIT_SUBMIT:
        unsupportedInstr(t, "JIT_SUBMIT");
        goto L_END;
    L_JIT_COMPILE:
        unsupportedInstr(t, "JIT_COMPILE");
        goto L_END;
    L_CALL_NATIVE:
        unsupportedInstr(t, "CALL_NATIVE");
        goto L_END;

    /* ---------------- 原子（td 必须是 4/8 字节） ---------------- */
    L_ATOMIC_LOAD: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        if (tdBytes(td) == 4) regs[r] = __atomic_load_n((uint32_t*)addr, __ATOMIC_SEQ_CST);
        else if (tdBytes(td) == 8) regs[r] = __atomic_load_n((uint64_t*)addr, __ATOMIC_SEQ_CST);
        else goto L_TRAP;
        NEXT(8);
    }
    L_ATOMIC_STORE: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        if (tdBytes(td) == 4) __atomic_store_n((uint32_t*)addr, (uint32_t)regs[r], __ATOMIC_SEQ_CST);
        else if (tdBytes(td) == 8) __atomic_store_n((uint64_t*)addr, regs[r], __ATOMIC_SEQ_CST);
        else goto L_TRAP;
        NEXT(8);
    }
    L_ATOMIC_XCHG: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        if (tdBytes(td) == 4)
            regs[r] = __atomic_exchange_n((uint32_t*)addr, (uint32_t)regs[r], __ATOMIC_SEQ_CST);
        else if (tdBytes(td) == 8)
            regs[r] = __atomic_exchange_n((uint64_t*)addr, regs[r], __ATOMIC_SEQ_CST);
        else goto L_TRAP;
        NEXT(8);
    }
    L_ATOMIC_CAS: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        const uint64_t expected = popU64(t);
        bool okFlag = false;
        if (tdBytes(td) == 4) {
            uint32_t exp32 = (uint32_t)expected;
            okFlag = __atomic_compare_exchange_n((uint32_t*)addr, &exp32, (uint32_t)regs[r], 0,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            regs[r] = exp32;
        } else if (tdBytes(td) == 8) {
            uint64_t exp64 = expected;
            okFlag = __atomic_compare_exchange_n((uint64_t*)addr, &exp64, regs[r], 0,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            regs[r] = exp64;
        } else goto L_TRAP;
        pushU8(t, okFlag ? (uint8_t)1 : (uint8_t)0);
        NEXT(8);
    }
    L_ATOMIC_ADD: {
        const uint8_t td = p[1];
        const uint8_t r = (uint8_t)(p[2] & 0x0F);
        const uint8_t mode = p[3];
        const uint32_t off = (uint32_t)loadRaw(p + 4, 4);
        uint8_t* addr = (mode == 0) ? SLOT(off) : (uint8_t*)(uintptr_t)loadRaw(SLOT(off), 8);
        if (tdBytes(td) == 4)
            regs[r] = __atomic_fetch_add((uint32_t*)addr, (uint32_t)regs[r], __ATOMIC_SEQ_CST);
        else if (tdBytes(td) == 8)
            regs[r] = __atomic_fetch_add((uint64_t*)addr, regs[r], __ATOMIC_SEQ_CST);
        else goto L_TRAP;
        NEXT(8);
    }

    /* ---------------- 函数 ---------------- */
    L_FUNC_ADDR: {
        const uint16_t idx = (uint16_t)loadRaw(p + 1, 2);
        if (idx >= (uint16_t)mod->funcCount) goto L_TRAP;
        pushU64(t, (uint64_t)(uintptr_t)(base + mod->funcs[idx].entry));
        NEXT(3);
    }

    /* ---------------- 线程（进程内 pthread，共享进程内存） ---------------- */
    L_THREAD_SPAWN: {
        const uint16_t idx = (uint16_t)loadRaw(p + 1, 2);
        const uint32_t argOff = (uint32_t)loadRaw(p + 3, 4);
        const uint32_t tidOutOff = (uint32_t)loadRaw(p + 7, 4);
        if (idx >= (uint16_t)mod->funcCount) goto L_TRAP;
        const save_func* f = &mod->funcs[idx];
        const uint8_t* args = f->argSize ? SLOT(argOff) : NULL;
        Thread* nt = vmSpawnThread(vm, t->proc, idx, args, f->argSize, true);
        storeRaw(SLOT(tidOutOff), nt->tid, 8);
        NEXT(11);
    }
    L_THREAD_JOIN: {
        const uint32_t tidOff = (uint32_t)loadRaw(p + 1, 4);
        const uint64_t tid = loadRaw(SLOT(tidOff), 8);
        vmJoinThread(vm, t, tid);
        NEXT(5);
    }
    L_THREAD_EXIT:
        atomic_store(&t->state, 1);
        t->exitCode = 0;
        goto L_END;
    L_THREAD_SELF: {
        const uint32_t outOff = (uint32_t)loadRaw(p + 1, 4);
        storeRaw(SLOT(outOff), t->tid, 8);
        NEXT(5);
    }
    L_THREAD_YIELD:
        sched_yield();
        NEXT(1);

    /* ---------------- 进程（fork，真隔离） ---------------- */
    L_PROC_SPAWN: {
        const uint16_t idx = (uint16_t)loadRaw(p + 1, 2);
        const uint32_t argOff = (uint32_t)loadRaw(p + 3, 4);
        if (idx >= (uint16_t)mod->funcCount) goto L_TRAP;
        const save_func* f = &mod->funcs[idx];
        uint8_t* argCopy = NULL;
        if (f->argSize) {
            argCopy = (uint8_t*)malloc(f->argSize);
            memcpy(argCopy, SLOT(argOff), f->argSize);
        }
        const pid_t pid = fork();
        if (pid == 0) {
            Thread* ct = vmSpawnThread(vm, t->proc, idx, argCopy, f->argSize, false);
            _exit(ct->exitCode & 0xFF);
        }
        free(argCopy);
        pushU64(t, (uint64_t)(int64_t)pid);
        NEXT(7);
    }
    L_PROC_WAIT: {
        const uint32_t pidOff = (uint32_t)loadRaw(p + 1, 4);
        const uint32_t statusOff = (uint32_t)loadRaw(p + 5, 4);
        const pid_t pid = (pid_t)loadRaw(SLOT(pidOff), 8);
        int status = 0;
        waitpid(pid, &status, 0);
        const uint64_t code = WIFEXITED(status) ? (uint64_t)WEXITSTATUS(status) : 0xDEADu;
        storeRaw(SLOT(statusOff), code, 8);
        NEXT(9);
    }
    L_PROC_EXIT: {
        const uint64_t code = popU64(t);
        _exit((int)(code & 0xFF));
    }
    L_PROC_SELF: {
        const uint32_t outOff = (uint32_t)loadRaw(p + 1, 4);
        storeRaw(SLOT(outOff), (uint64_t)getpid(), 8);
        NEXT(5);
    }
    L_PROC_SHARE: {
        const uint64_t size = loadRaw(p + 1, 8);
        const uint32_t outOff = (uint32_t)loadRaw(p + 9, 4);
        void* m = mmap(NULL, (size_t)(size ? size : 4096), PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) goto L_TRAP;
        if (vm->sharedCount == vm->sharedCap) {
            vm->sharedCap = vm->sharedCap ? vm->sharedCap * 2 : 8;
            vm->sharedRegions = (void**)xrealloc(vm->sharedRegions, vm->sharedCap * sizeof(void*));
        }
        vm->sharedRegions[vm->sharedCount++] = m;
        storeRaw(SLOT(outOff), (uint64_t)(uintptr_t)m, 8);
        NEXT(13);
    }

L_END:
    t->p = p;
#undef DISPATCH
#undef NEXT
#undef SCOPE_BASE
#undef SLOT
}

/* ============================================================================
 * VM 线程/进程管理
 * ========================================================================== */
void vmInit(VM* vm) {
    memset(vm, 0, sizeof(*vm));
    pthread_mutex_init(&vm->mu, NULL);
    vm->mgr = (Manager*)calloc(1, sizeof(Manager));
    if (!vm->mgr) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    vm->mgr->magic = 0x4D414E47;
    vm->nextTid = 1;
    vm->nextPid = 1;
    saveInit(&vm->module);
}

void vmFree(VM* vm) {
    for (size_t i = 0; i < vm->threadCount; ++i) {
        Thread* t = vm->threads[i];
        if (t->joinable) {
            pthread_join(t->osThread, NULL);
            t->joinable = 0;
        }
        threadRelease(t);
        free(t);
    }
    free(vm->threads);
    vm->threads = NULL;
    vm->threadCount = vm->threadCap = 0;
    for (size_t i = 0; i < vm->procCount; ++i) {
        Process* pr = vm->procs[i];
        free(pr->threadList);
        pthread_mutex_destroy(&pr->mu);
        free(pr);
    }
    free(vm->procs);
    for (size_t i = 0; i < vm->sharedCount; ++i) munmap(vm->sharedRegions[i], 4096);
    free(vm->sharedRegions);
    saveFree(&vm->module);
    free(vm->mgr);
    vm->mgr = NULL;
    pthread_mutex_destroy(&vm->mu);
}

Process* vmNewProcess(VM* vm) {
    Process* p = (Process*)calloc(1, sizeof(Process));
    if (!p) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    p->pid = vm->nextPid++;
    p->mgr = vm->mgr;
    pthread_mutex_init(&p->mu, NULL);
    pthread_mutex_lock(&vm->mu);
    if (vm->procCount == vm->procCap) {
        vm->procCap = vm->procCap ? vm->procCap * 2 : 8;
        vm->procs = (Process**)xrealloc(vm->procs, vm->procCap * sizeof(Process*));
    }
    vm->procs[vm->procCount++] = p;
    pthread_mutex_unlock(&vm->mu);
    return p;
}

static void procAddThread(Process* pr, Thread* t) {
    if (pr->threadCount == pr->threadCap) {
        pr->threadCap = pr->threadCap ? pr->threadCap * 2 : 8;
        pr->threadList = (Thread**)xrealloc(pr->threadList, pr->threadCap * sizeof(Thread*));
    }
    pr->threadList[pr->threadCount++] = t;
}

Thread* vmCreateThread(VM* vm, Process* pr, uint16_t funcIdx, const uint8_t* args,
                       uint32_t argSize) {
    const save_func* f = &vm->module.funcs[funcIdx];
    Thread* t = (Thread*)calloc(1, sizeof(Thread));
    if (!t) {
        fprintf(stderr, "jadeight: out of memory\n");
        abort();
    }
    t->vm = vm;
    t->proc = pr;
    t->tid = vm->nextTid++;
    t->base = vm->module.frozen;
    t->frameFloor = 1;
    const uint64_t reserve = (uint64_t)argSize + f->retSize + 1024;
    ensureStack(t, reserve);
    if (argSize && args) memcpy(t->stack, args, argSize);
    t->regs[15] = (uint64_t)(uintptr_t)t->stack;            /* 参数基址 */
    t->regs[14] = (uint64_t)(uintptr_t)(t->stack + argSize); /* 返回值地址 */
    t->stackPtr = argSize + f->retSize;
    t->scopeDepth = 0;
    pushFrame(t, NULL, t->stackPtr, 0, t->regs[14], t->regs[15], f->entry);
    t->fnBase = f->entry;
    t->p = t->base + f->entry;
    atomic_init(&t->state, 0);
    t->exitCode = 0;
    pthread_mutex_lock(&vm->mu);
    procAddThread(pr, t);
    if (vm->threadCount == vm->threadCap) {
        vm->threadCap = vm->threadCap ? vm->threadCap * 2 : 8;
        vm->threads = (Thread**)xrealloc(vm->threads, vm->threadCap * sizeof(Thread*));
    }
    vm->threads[vm->threadCount++] = t;
    pthread_mutex_unlock(&vm->mu);
    return t;
}

typedef struct SpawnArg {
    VM* vm;
    Thread* t;
    uint32_t funcIdx;
} SpawnArg;

static void* threadMain(void* arg) {
    SpawnArg* a = (SpawnArg*)arg;
    vmLaunch(a->vm, a->t, a->funcIdx);
    free(a);
    return NULL;
}

Thread* vmSpawnThread(VM* vm, Process* pr, uint16_t funcIdx, const uint8_t* args,
                      uint32_t argSize, bool async) {
    Thread* t = vmCreateThread(vm, pr, funcIdx, args, argSize);
    if (async) {
        SpawnArg* a = (SpawnArg*)malloc(sizeof(SpawnArg));
        a->vm = vm;
        a->t = t;
        a->funcIdx = funcIdx;
        t->joinable = 1;
        if (pthread_create(&t->osThread, NULL, threadMain, a) != 0) {
            t->joinable = 0;
            free(a);
            vmLaunch(vm, t, funcIdx); /* 建线程失败则同步跑（不会丢工作） */
        }
    } else {
        vmLaunch(vm, t, funcIdx);
    }
    return t;
}

void vmLaunch(VM* vm, Thread* t, uint32_t funcIdx) {
    (void)vm;
    (void)funcIdx;
    execute(t);
    if (atomic_load(&t->state) == 0) atomic_store(&t->state, 1);
}

void vmJoinThread(VM* vm, Thread* self, uint64_t tid) {
    Thread* target = NULL;
    pthread_mutex_lock(&vm->mu);
    for (size_t i = 0; i < vm->threadCount; ++i)
        if (vm->threads[i]->tid == tid) {
            target = vm->threads[i];
            break;
        }
    pthread_mutex_unlock(&vm->mu);
    if (!target || target == self) return; /* 自 join 直接返回，避免死锁 */
    if (target->joinable) {
        pthread_join(target->osThread, NULL);
        target->joinable = 0;
    }
}

void vmJoinAll(VM* vm, Thread* self) {
    pthread_mutex_lock(&vm->mu);
    const size_t n = vm->threadCount;
    Thread** all = (Thread**)malloc(n ? n * sizeof(Thread*) : 1);
    for (size_t i = 0; i < n; ++i) all[i] = vm->threads[i];
    pthread_mutex_unlock(&vm->mu);
    for (size_t i = 0; i < n; ++i) {
        Thread* t = all[i];
        if (t == self) continue;
        if (t->joinable) {
            pthread_join(t->osThread, NULL);
            t->joinable = 0;
        }
    }
    free(all);
}
