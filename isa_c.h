/* ============================================================================
 * Jadeight2C / isa_c.h —— ISA v3 的 C11 镜像（唯一事实源：Jadeight2ReWrite/isa.hpp）
 * ============================================================================
 * 本文件的每一个常量 / 长度 / 结构体布局都必须与 isa.hpp 完全一致。
 * 漂移由 tools/isa_dump.cpp 逐项对照（同时 include 两个头文件，当场比对），
 * 由 tools/check_isa.sh 构建并执行。
 *
 * 与原头的差异只在语言层面：
 *   - 命名空间 jadeight → 全局（C 没有命名空间）
 *   - constexpr → static inline 函数
 *   - std::string_view → const char*
 *   - std::vector → 裸指针 + 计数（ModuleImage 用 malloc，需 jdImageFree）
 * 数值、位域、长度表、模块布局一律逐字照抄。
 * ========================================================================== */
#ifndef JADEIGHT_ISA_C_H
#define JADEIGHT_ISA_C_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 类型描述符 TD
 * ============================================================================
 *   bit0-1  WIDTH : 0=1B 1=2B 2=4B 3=8B
 *   bit2    SIGN  : 0=无符号 1=有符号
 *   bit3    FP    : 0=整数 1=浮点       （WIDTH 2→f32 3→f64）
 *   bit4    PTR   : 1=指针（8 字节）
 *   bit5-7  EXT   : 预留
 */
enum TypeDesc {
    TD_U8  = 0,                     /* 0b00000 */
    TD_U16 = 1,                     /* 0b00001 */
    TD_U32 = 2,                     /* 0b00010 */
    TD_U64 = 3,                     /* 0b00011 */
    TD_I8  = 4,                     /* 0b00100 */
    TD_I16 = 5,                     /* 0b00101 */
    TD_I32 = 6,                     /* 0b00110 */
    TD_I64 = 7,                     /* 0b00111 */
    TD_F32 = 8 | 2,                 /* 0b01010 */
    TD_F64 = 8 | 3,                 /* 0b01011 */
    TD_PTR = 16 | 3,                /* 0b10011 */
};

static inline uint8_t tdWidth(uint8_t td) { return (uint8_t)(td & 0x03u); }
static inline bool    tdSigned(uint8_t td) { return (td & 0x04u) != 0; }
static inline bool    tdFloat(uint8_t td) { return (td & 0x08u) != 0; }
static inline bool    tdPtr(uint8_t td) { return (td & 0x10u) != 0; }
/* 字节数：整数按宽度，指针恒 8 */
static inline uint8_t tdBytes(uint8_t td) {
    return tdPtr(td) ? (uint8_t)8u : (uint8_t)(1u << tdWidth(td));
}
static inline bool tdValid(uint8_t td) {
    return (tdPtr(td) || tdFloat(td)) ? (tdWidth(td) >= 2 && tdWidth(td) <= 3)
                                      : (tdWidth(td) <= 3);
}

/* ============================================================================
 * opcode（71 条：合并式 68 条 + 异常三件套 TRY_BEGIN/THROW/TRY_END）
 * ========================================================================== */
enum Op {
    /* ---- 0x00 控制流 ---- */
    OP_TRAP        = 0x00,
    OP_NOP         = 0x01,
    OP_HALT        = 0x02,
    OP_JMP         = 0x03, /* u32 label（函数相对偏移） */
    OP_BRANCH      = 0x04, /* u32 label；弹 u8 条件 */
    OP_CALL        = 0x05, /* u16 funcIdx, u32 argBaseOff, u32 retOff */
    OP_CALL_IND    = 0x06, /* reg u8, u32 argBaseOff, u32 retOff */
    OP_RET         = 0x07,
    OP_JMP_IND     = 0x08, /* 弹 u64 绝对地址 */
    OP_TRY_BEGIN   = 0x09, /* u32 label（函数相对） */
    OP_THROW       = 0x0A, /* u32 msgOff（函数相对） */
    OP_TRY_END     = 0x0B, /* 无操作数 */

    /* ---- 0x10 栈 / 作用域 ---- */
    OP_STACK_INIT  = 0x10, /* u32 size, u32 scopeSize */
    OP_SCOPE_PUSH  = 0x11,
    OP_SCOPE_POP   = 0x12,
    OP_STACK_MOVE  = 0x13, /* u32 */
    OP_STACK_ALLOC = 0x14, /* u64 */

    /* ---- 0x20 内存 ---- */
    OP_LOAD        = 0x20, /* td, reg, mode, off u32 */
    OP_STORE       = 0x21, /* td, reg, mode, off u32 */
    OP_LEA         = 0x22, /* mode, off u32 */
    OP_NEW_HEAP    = 0x23, /* off u32, size u64 */
    OP_DEL_HEAP    = 0x24, /* off u32 */
    OP_NEW_ARRAY   = 0x25, /* size u64, off u32 */
    OP_FREE_ARRAY  = 0x26, /* off u32 */
    OP_MEMCPY      = 0x27, /* dstMode u8, dstOff u64, srcMode u8, srcOff u64, size u64 */
    OP_GET_ADDRS   = 0x28,

    /* ---- 0x30 移动 / 立即数 ---- */
    OP_MOVI        = 0x30, /* td, reg, imm(width) */
    OP_MOV         = 0x31, /* dst, src */
    OP_PUSH_REG    = 0x32, /* td, reg */
    OP_POP_REG     = 0x33, /* td, reg */
    OP_PUSH_IMM    = 0x34, /* td, imm(width) */

    /* ---- 0x40 算术 ---- */
    OP_ADD         = 0x40,
    OP_SUB         = 0x41,
    OP_MUL         = 0x42,
    OP_DIV         = 0x43,
    OP_REM         = 0x44,
    OP_NEG         = 0x45,

    /* ---- 0x50 位运算 ---- */
    OP_SHL         = 0x50,
    OP_SHR         = 0x51,
    OP_AND         = 0x52,
    OP_OR          = 0x53,
    OP_XOR         = 0x54,
    OP_NOT         = 0x55,

    /* ---- 0x60 比较 / 数学 ---- */
    OP_CMP         = 0x60, /* sub u8, td；压 u8 */
    OP_SQRT        = 0x61,
    OP_LOG         = 0x62,

    /* ---- 0x70 转换 ---- */
    OP_CVT         = 0x70, /* srcTd, dstTd */

    /* ---- 0x80 系统 / IO / FFI ---- */
    OP_COUT        = 0x80,
    OP_GET_SYSTEM  = 0x81,
    OP_EXTERN_CALL = 0x82, /* idx u8, argBase u32, retOff u32 */
    OP_DL_REG      = 0x83, /* fnOff u32, sigOff u32, outOff u32 */
    OP_DL_CALL     = 0x84, /* idxOff u32, argBase u32, retOff u32 */
    OP_JIT_SUBMIT  = 0x85, /* u16 funcIdx, u32 outOff —— C 版不支持 */
    OP_JIT_COMPILE = 0x86, /* u32 ptrOff, u32 lenOff, u32 outOff —— C 版不支持 */
    OP_CALL_NATIVE = 0x87, /* reg u8, u32 argBaseOff, u32 retOff —— C 版不支持 */

    /* ---- 0x90 原子（td 只允许 4/8 字节整数） ---- */
    OP_ATOMIC_LOAD  = 0x90,
    OP_ATOMIC_STORE = 0x91,
    OP_ATOMIC_XCHG  = 0x92,
    OP_ATOMIC_CAS   = 0x93,
    OP_ATOMIC_ADD   = 0x94,

    /* ---- 0xA0 函数 ---- */
    OP_FUNC_ADDR    = 0xA0, /* u16 funcIdx */

    /* ---- 0xB0 线程 ---- */
    OP_THREAD_SPAWN = 0xB0, /* u16 funcIdx, u32 argOff, u32 tidOutOff */
    OP_THREAD_JOIN  = 0xB1, /* u32 tidOff */
    OP_THREAD_EXIT  = 0xB2,
    OP_THREAD_SELF  = 0xB3, /* u32 outOff */
    OP_THREAD_YIELD = 0xB4,

    /* ---- 0xC0 进程 ---- */
    OP_PROC_SPAWN   = 0xC0, /* u16 funcIdx, u32 argOff */
    OP_PROC_WAIT    = 0xC1, /* u32 pidOff, u32 statusOff */
    OP_PROC_EXIT    = 0xC2, /* 弹 u64 code */
    OP_PROC_SELF    = 0xC3, /* u32 outOff */
    OP_PROC_SHARE   = 0xC4, /* u64 size, u32 outOff */
};

/* 比较子操作（OP_CMP 的 sub 操作数） */
enum CmpSub { CMP_LT = 0, CMP_LE = 1, CMP_EQ = 2, CMP_NE = 3, CMP_GT = 4, CMP_GE = 5 };

/* ============================================================================
 * 名称表（反汇编 / 报错用）
 * ========================================================================== */
static inline const char* opName(uint8_t op) {
    switch (op) {
        case OP_TRAP: return "TRAP";           case OP_NOP: return "NOP";
        case OP_HALT: return "HALT";           case OP_JMP: return "JMP";
        case OP_BRANCH: return "BRANCH";
        case OP_TRY_BEGIN: return "TRY_BEGIN"; case OP_THROW: return "THROW";
        case OP_TRY_END: return "TRY_END";
        case OP_CALL: return "CALL";           case OP_CALL_IND: return "CALL_IND";
        case OP_RET: return "RET";             case OP_JMP_IND: return "JMP_IND";
        case OP_STACK_INIT: return "STACK_INIT"; case OP_SCOPE_PUSH: return "SCOPE_PUSH";
        case OP_SCOPE_POP: return "SCOPE_POP"; case OP_STACK_MOVE: return "STACK_MOVE";
        case OP_STACK_ALLOC: return "STACK_ALLOC";
        case OP_LOAD: return "LOAD";           case OP_STORE: return "STORE";
        case OP_LEA: return "LEA";             case OP_NEW_HEAP: return "NEW_HEAP";
        case OP_DEL_HEAP: return "DEL_HEAP";   case OP_NEW_ARRAY: return "NEW_ARRAY";
        case OP_FREE_ARRAY: return "FREE_ARRAY"; case OP_MEMCPY: return "MEMCPY";
        case OP_GET_ADDRS: return "GET_ADDRS";
        case OP_MOVI: return "MOVI";           case OP_MOV: return "MOV";
        case OP_PUSH_REG: return "PUSH_REG";   case OP_POP_REG: return "POP_REG";
        case OP_PUSH_IMM: return "PUSH_IMM";
        case OP_ADD: return "ADD";             case OP_SUB: return "SUB";
        case OP_MUL: return "MUL";             case OP_DIV: return "DIV";
        case OP_REM: return "REM";             case OP_NEG: return "NEG";
        case OP_SHL: return "SHL";             case OP_SHR: return "SHR";
        case OP_AND: return "AND";             case OP_OR: return "OR";
        case OP_XOR: return "XOR";             case OP_NOT: return "NOT";
        case OP_CMP: return "CMP";             case OP_SQRT: return "SQRT";
        case OP_LOG: return "LOG";             case OP_CVT: return "CVT";
        case OP_COUT: return "COUT";           case OP_GET_SYSTEM: return "GET_SYSTEM";
        case OP_EXTERN_CALL: return "EXTERN_CALL"; case OP_DL_REG: return "DL_REG";
        case OP_DL_CALL: return "DL_CALL";     case OP_JIT_SUBMIT: return "JIT_SUBMIT";
        case OP_JIT_COMPILE: return "JIT_COMPILE"; case OP_CALL_NATIVE: return "CALL_NATIVE";
        case OP_ATOMIC_LOAD: return "ATOMIC_LOAD"; case OP_ATOMIC_STORE: return "ATOMIC_STORE";
        case OP_ATOMIC_XCHG: return "ATOMIC_XCHG"; case OP_ATOMIC_CAS: return "ATOMIC_CAS";
        case OP_ATOMIC_ADD: return "ATOMIC_ADD";
        case OP_FUNC_ADDR: return "FUNC_ADDR";
        case OP_THREAD_SPAWN: return "THREAD_SPAWN"; case OP_THREAD_JOIN: return "THREAD_JOIN";
        case OP_THREAD_EXIT: return "THREAD_EXIT"; case OP_THREAD_SELF: return "THREAD_SELF";
        case OP_THREAD_YIELD: return "THREAD_YIELD";
        case OP_PROC_SPAWN: return "PROC_SPAWN"; case OP_PROC_WAIT: return "PROC_WAIT";
        case OP_PROC_EXIT: return "PROC_EXIT"; case OP_PROC_SELF: return "PROC_SELF";
        case OP_PROC_SHARE: return "PROC_SHARE";
        default: return "???";
    }
}

static inline const char* tdName(uint8_t td) {
    switch (td) {
        case TD_U8: return "u8";   case TD_U16: return "u16";
        case TD_U32: return "u32"; case TD_U64: return "u64";
        case TD_I8: return "i8";   case TD_I16: return "i16";
        case TD_I32: return "i32"; case TD_I64: return "i64";
        case TD_F32: return "f32"; case TD_F64: return "f64";
        case TD_PTR: return "ptr";
        default: return "?";
    }
}

/* ============================================================================
 * 指令长度（JIT / 反汇编线性扫描用）
 * ========================================================================== */
static inline uint32_t instrLen(const uint8_t* p) {
    const uint8_t op = p[0];
    switch (op) {
        case OP_TRAP: case OP_NOP: case OP_HALT: case OP_RET: case OP_JMP_IND:
        case OP_SCOPE_PUSH: case OP_SCOPE_POP: case OP_GET_ADDRS: case OP_GET_SYSTEM:
        case OP_THREAD_EXIT: case OP_THREAD_YIELD: case OP_PROC_EXIT: case OP_TRY_END:
            return 1;
        case OP_JMP: case OP_BRANCH: case OP_STACK_MOVE: case OP_DEL_HEAP:
        case OP_FREE_ARRAY: case OP_THREAD_JOIN: case OP_THREAD_SELF: case OP_PROC_SELF:
        case OP_TRY_BEGIN: case OP_THROW:
            return 5;
        case OP_LEA:
            return 6;   /* u8 mode + u32 off */
        case OP_PROC_SPAWN:
            return 7;   /* u16 funcIdx + u32 argOff */
        case OP_JIT_SUBMIT:
            return 7;
        case OP_JIT_COMPILE:
            return 13;
        case OP_CALL_NATIVE:
            return 10;
        case OP_LOAD: case OP_STORE: case OP_ATOMIC_LOAD: case OP_ATOMIC_STORE:
        case OP_ATOMIC_XCHG: case OP_ATOMIC_CAS: case OP_ATOMIC_ADD:
            return 8;
        case OP_STACK_INIT: case OP_STACK_ALLOC: case OP_CALL_IND:
        case OP_PROC_WAIT:
            return op == OP_CALL_IND ? 10u : 9u;
        case OP_EXTERN_CALL:
            return 10;
        case OP_CALL: case OP_THREAD_SPAWN:
            return 11;
        case OP_NEW_HEAP: case OP_NEW_ARRAY: case OP_DL_REG: case OP_DL_CALL:
        case OP_PROC_SHARE:
            return 13;
        case OP_MEMCPY:
            return 27;
        case OP_MOV: case OP_PUSH_REG: case OP_POP_REG: case OP_CMP: case OP_CVT:
        case OP_FUNC_ADDR:
            return 3;
        case OP_MOVI:
            return 3 + tdBytes(p[1]);
        case OP_PUSH_IMM:
            return 2 + tdBytes(p[1]);
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM: case OP_NEG:
        case OP_SHL: case OP_SHR: case OP_AND: case OP_OR: case OP_XOR: case OP_NOT:
        case OP_SQRT: case OP_LOG: case OP_COUT:
            return 2;
        default:
            return 0;
    }
}

/* ============================================================================
 * 固定指令长度（码流里的"骨架"字节，不含 MOVI/PUSH_IMM 的立即数本身）
 * ========================================================================== */
static inline uint32_t opLenFixed(uint8_t op) {
    switch (op) {
        case OP_MOVI: return 3;      /* + tdBytes(立即数宽度) */
        case OP_PUSH_IMM: return 2;  /* + tdBytes */
        case OP_JMP: case OP_BRANCH: case OP_STACK_MOVE: case OP_DEL_HEAP:
        case OP_FREE_ARRAY: case OP_THREAD_JOIN: case OP_THREAD_SELF: case OP_PROC_SELF:
        case OP_TRY_BEGIN: case OP_THROW:
            return 5;
        case OP_LEA: return 6;
        case OP_PROC_SPAWN: return 7;
        case OP_JIT_SUBMIT: return 7;
        case OP_JIT_COMPILE: return 13;
        case OP_CALL_NATIVE: return 10;
        case OP_LOAD: case OP_STORE: case OP_ATOMIC_LOAD: case OP_ATOMIC_STORE:
        case OP_ATOMIC_XCHG: case OP_ATOMIC_CAS: case OP_ATOMIC_ADD:
            return 8;
        case OP_STACK_INIT: case OP_STACK_ALLOC: case OP_PROC_WAIT:
            return 9;
        case OP_CALL_IND:
            return 10;
        case OP_EXTERN_CALL: return 10;
        case OP_CALL: case OP_THREAD_SPAWN: return 11;
        case OP_NEW_HEAP: case OP_NEW_ARRAY: case OP_DL_REG: case OP_DL_CALL:
        case OP_PROC_SHARE:
            return 13;
        case OP_MEMCPY: return 27;
        case OP_MOV: case OP_PUSH_REG: case OP_POP_REG: case OP_CMP: case OP_CVT:
        case OP_FUNC_ADDR:
            return 3;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM: case OP_NEG:
        case OP_SHL: case OP_SHR: case OP_AND: case OP_OR: case OP_XOR: case OP_NOT:
        case OP_SQRT: case OP_LOG: case OP_COUT:
            return 2;
        default:
            return 1;
    }
}

/* ============================================================================
 * 模块文件格式 v3（.bc）—— 全小端
 * ============================================================================
 *   [0..4)   magic "J3BC"
 *   [4..8)   u32 version = 4
 *   [8..12)  u32 funcCount
 *   [12..16) u32 codeSize
 *   [16..20) u32 entryFunc
 *   [20..)   funcCount × 12B：{ offset:u32, size:u32, argSize:u16, retSize:u16 }
 *   ...      codeSize 字节码
 */
#define JD_MODULE_MAGIC0 'J'
#define JD_MODULE_MAGIC1 '3'
#define JD_MODULE_MAGIC2 'B'
#define JD_MODULE_MAGIC3 'C'
#define JD_MODULE_VERSION 4u
#define JD_MODULE_HEADER_SIZE 20u
#define JD_MODULE_FUNC_SIZE 12u

typedef struct ModuleFunc {
    uint32_t offset, size, argSize, retSize, entry;
} ModuleFunc;

typedef struct ModuleImage {
    uint32_t entryFunc;
    uint32_t funcCount;
    uint32_t codeSize;
    ModuleFunc* funcs;
    uint8_t* code;
} ModuleImage;

static inline uint32_t moduleGetU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void modulePutU32(uint8_t** pp, uint32_t x) {
    uint8_t* p = *pp;
    p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8);
    p[2] = (uint8_t)(x >> 16); p[3] = (uint8_t)(x >> 24);
    *pp = p + 4;
}

static inline void jdImageInit(ModuleImage* img) {
    img->entryFunc = 0;
    img->funcCount = 0;
    img->codeSize = 0;
    img->funcs = NULL;
    img->code = NULL;
}

static inline void jdImageFree(ModuleImage* img) {
    free(img->funcs);
    free(img->code);
    jdImageInit(img);
}

/* 等价于 ModuleImage::deserialize */
static inline bool jdImageDeserialize(ModuleImage* img, const uint8_t* p, size_t n) {
    if (n < JD_MODULE_HEADER_SIZE) return false;
    if (p[0] != 'J' || p[1] != '3' || p[2] != 'B' || p[3] != 'C') return false;
    if (moduleGetU32(p + 4) != JD_MODULE_VERSION) return false;
    const uint32_t fc = moduleGetU32(p + 8), cs = moduleGetU32(p + 12);
    if (n < (size_t)JD_MODULE_HEADER_SIZE + (size_t)fc * JD_MODULE_FUNC_SIZE + (size_t)cs) return false;
    ModuleFunc* funcs = NULL;
    uint8_t* code = NULL;
    if (fc) {
        funcs = (ModuleFunc*)malloc((size_t)fc * sizeof(ModuleFunc));
        if (!funcs) return false;
    }
    if (cs) {
        code = (uint8_t*)malloc((size_t)cs);
        if (!code) { free(funcs); return false; }
    }
    for (uint32_t i = 0; i < fc; ++i) {
        const uint8_t* q = p + JD_MODULE_HEADER_SIZE + (size_t)i * JD_MODULE_FUNC_SIZE;
        funcs[i].offset = moduleGetU32(q);
        funcs[i].size = moduleGetU32(q + 4);
        funcs[i].argSize = (uint32_t)q[8] | ((uint32_t)q[9] << 8);
        funcs[i].retSize = (uint32_t)q[10] | ((uint32_t)q[11] << 8);
        funcs[i].entry = funcs[i].offset;   /* v4：entry 恒等于 offset */
    }
    if (cs) memcpy(code, p + JD_MODULE_HEADER_SIZE + (size_t)fc * JD_MODULE_FUNC_SIZE, cs);
    jdImageFree(img); /* 幂等：允许在已装载的镜像上重载 */
    img->entryFunc = moduleGetU32(p + 16);
    img->funcCount = fc;
    img->codeSize = cs;
    img->funcs = funcs;
    img->code = code;
    return true;
}

/* 等价于 ModuleImage::serialize；成功返回 malloc 的缓冲（调用方 free），长度写入 *outN */
static inline uint8_t* jdImageSerialize(const ModuleImage* img, size_t* outN) {
    const size_t total = JD_MODULE_HEADER_SIZE + (size_t)img->funcCount * JD_MODULE_FUNC_SIZE +
                         (size_t)img->codeSize;
    uint8_t* out = (uint8_t*)malloc(total ? total : 1);
    if (!out) return NULL;
    uint8_t* p = out;
    p[0] = 'J'; p[1] = '3'; p[2] = 'B'; p[3] = 'C';
    p += 4;
    modulePutU32(&p, JD_MODULE_VERSION);
    modulePutU32(&p, img->funcCount);
    modulePutU32(&p, img->codeSize);
    modulePutU32(&p, img->entryFunc);
    for (uint32_t i = 0; i < img->funcCount; ++i) {
        const ModuleFunc* f = &img->funcs[i];
        modulePutU32(&p, f->offset);
        modulePutU32(&p, f->size);
        p[0] = (uint8_t)f->argSize; p[1] = (uint8_t)(f->argSize >> 8);
        p[2] = (uint8_t)f->retSize; p[3] = (uint8_t)(f->retSize >> 8);
        p += 4;
    }
    if (img->codeSize) memcpy(p, img->code, img->codeSize);
    p += img->codeSize;
    if (outN) *outN = (size_t)(p - out);
    return out;
}

#endif /* JADEIGHT_ISA_C_H */
