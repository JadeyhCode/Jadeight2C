/* ============================================================================
 * Jadeight2C / tools/difftest.c —— C 版 vs C++ 版差分测试（随机字节码对拍）
 * ============================================================================
 * 生成随机程序（算术/位运算/比较/CVT/COUT/SQRT/LOG/寄存器/随机 THROW），
 * 用 C 版 jadeightc 与 C++ 版 j8run 各跑一遍，逐字节比较：
 *   stdout、退出码、stderr 首行（uncaught error 文本）。
 *
 * 生成器自带栈深度模型，保证不会在空栈上弹出（否则读到栈外是 UB，对拍无意义）。
 * 只覆盖"类型分派"核心：整数全宽度/符号、浮点、转换、打印格式、除零异常。
 *
 * 用法: difftest <jadeightc> <j8run> [程序数=100] [起始种子=1]
 * ========================================================================== */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "isa_c.h"

/* ---------------- 迷你编码器 ---------------- */
typedef struct {
    uint8_t* b;
    size_t n, cap;
} Buf;

static void bufPush(Buf* a, const void* p, size_t n) {
    if (a->n + n > a->cap) {
        size_t c = a->cap ? a->cap : 256;
        while (c < a->n + n) c *= 2;
        a->b = (uint8_t*)realloc(a->b, c);
        if (!a->b) abort();
        a->cap = c;
    }
    memcpy(a->b + a->n, p, n);
    a->n += n;
}
static void u8(Buf* a, uint8_t v) { bufPush(a, &v, 1); }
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
    for (uint8_t i = 0; i < tdBytes(td); ++i) u8(a, (uint8_t)(v >> (8 * i)));
}
static void op(Buf* a, uint8_t o) { u8(a, o); }
static void typed(Buf* a, uint8_t o, uint8_t td) {
    op(a, o);
    u8(a, td);
}
static void pushImm(Buf* a, uint8_t td, uint64_t v) {
    op(a, OP_PUSH_IMM);
    u8(a, td);
    imm(a, td, v);
}
static void movi(Buf* a, uint8_t td, uint8_t r, uint64_t v) {
    op(a, OP_MOVI);
    u8(a, td);
    u8(a, r);
    imm(a, td, v);
}
static void pushReg(Buf* a, uint8_t td, uint8_t r) {
    op(a, OP_PUSH_REG);
    u8(a, td);
    u8(a, r);
}
static void popReg(Buf* a, uint8_t td, uint8_t r) {
    op(a, OP_POP_REG);
    u8(a, td);
    u8(a, r);
}
static void mov(Buf* a, uint8_t d, uint8_t s) {
    op(a, OP_MOV);
    u8(a, d);
    u8(a, s);
}
static void coutTd(Buf* a, uint8_t td) { typed(a, OP_COUT, td); }
static void cmp(Buf* a, uint8_t sub, uint8_t td) {
    op(a, OP_CMP);
    u8(a, sub);
    u8(a, td);
}
static void cvt(Buf* a, uint8_t s, uint8_t d) {
    op(a, OP_CVT);
    u8(a, s);
    u8(a, d);
}
static void stackInit(Buf* a, uint32_t size, uint32_t scopeSize) {
    op(a, OP_STACK_INIT);
    u32(a, size);
    u32(a, scopeSize);
}
static void stackAlloc(Buf* a, uint64_t n) {
    op(a, OP_STACK_ALLOC);
    u64(a, n);
}
static void opTryBegin(Buf* a, uint32_t l) {
    op(a, OP_TRY_BEGIN);
    u32(a, l);
}
static void opTryEnd(Buf* a) { op(a, OP_TRY_END); }
static void opThrow(Buf* a, uint32_t l) {
    op(a, OP_THROW);
    u32(a, l);
}
static void halt(Buf* a) { op(a, OP_HALT); }

/* ---------------- PRNG ---------------- */
static uint64_t g_rng;
static uint64_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
static uint32_t rndN(uint32_t n) { return (uint32_t)(rnd() % n); }

static const uint8_t kIntTds[] = {TD_U8, TD_U16, TD_U32, TD_U64,
                                  TD_I8, TD_I16, TD_I32, TD_I64};
#define NINT (sizeof(kIntTds) / sizeof(kIntTds[0]))

/* 安全的"小数值"浮点位模式（f64/f32），供 float→int 转换使用 */
static uint64_t safeF64Bits(int64_t v4) { /* v4 = 实际值 × 4 */
    double d = (double)v4 / 4.0;
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}
static uint32_t safeF32Bits(int64_t v4) {
    float f = (float)((double)v4 / 4.0);
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

typedef struct {
    Buf code;
    uint64_t depth; /* 相对 scope base 的字节深度 */
    uint64_t maxDepth;
} Gen;

static void genPush(Gen* g) {
    const uint8_t td = kIntTds[rndN(NINT)];
    pushImm(&g->code, td, rnd());
    g->depth += tdBytes(td);
}
static void genPushFp(Gen* g) {
    if (rndN(2) == 0) {
        pushImm(&g->code, TD_F32, rnd() & 0xFFFFFFFFu);
        g->depth += 4;
    } else {
        pushImm(&g->code, TD_F64, rnd());
        g->depth += 8;
    }
}

static void genProgram(Gen* g, uint64_t nInstr) {
    memset(g, 0, sizeof(*g));
    stackInit(&g->code, 1u << 18, 64);
    stackAlloc(&g->code, 4096);
    g->depth = 0; /* 深度从 0 起算：所有弹出都来自本程序压入的确定字节 */
    g->maxDepth = 0;

    for (uint64_t i = 0; i < nInstr; ++i) {
        if (g->depth > 120000) { /* 收一收 */
            coutTd(&g->code, TD_U64);
            g->depth -= 8;
            continue;
        }
        if (g->depth < 64) { /* 垫栈 */
            for (int k = 0; k < 3; ++k) genPush(g);
            continue;
        }
        const uint32_t pick = rndN(100);
        if (pick < 22) {
            genPush(g);
        } else if (pick < 30) {
            genPushFp(g);
        } else if (pick < 34) {
            movi(&g->code, TD_U64, (uint8_t)rndN(14), rnd());
        } else if (pick < 36) {
            /* 只碰 R0..R13（R14/R15 是宿主预置的地址，跨进程不确定） */
            mov(&g->code, (uint8_t)rndN(14), (uint8_t)rndN(14));
        } else if (pick < 40) {
            /* 先写成常量再压，保证跨进程确定 */
            const uint8_t r = (uint8_t)rndN(14);
            const uint8_t td = kIntTds[rndN(NINT)];
            movi(&g->code, TD_U64, r, rnd());
            pushReg(&g->code, td, r);
            g->depth += tdBytes(td);
        } else if (pick < 44) {
            const uint8_t td = kIntTds[rndN(NINT)];
            if (g->depth >= tdBytes(td)) {
                popReg(&g->code, td, (uint8_t)rndN(14));
                g->depth -= tdBytes(td);
            }
        } else if (pick < 56) {
            /* 整数二元运算（除数为 0 时走异常展开） */
            static const uint8_t binOps[] = {OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_REM,
                                             OP_AND, OP_OR,  OP_XOR, OP_SHL, OP_SHR};
            const uint8_t td = kIntTds[rndN(NINT)];
            const uint8_t o = binOps[rndN(sizeof(binOps))];
            if (g->depth >= 2u * tdBytes(td)) {
                typed(&g->code, o, td);
                g->depth -= tdBytes(td);
            }
        } else if (pick < 62) {
            static const uint8_t binOps[] = {OP_ADD, OP_SUB, OP_MUL, OP_DIV};
            const uint8_t td = rndN(2) ? TD_F32 : TD_F64;
            const uint8_t o = binOps[rndN(sizeof(binOps))];
            if (g->depth >= 2u * tdBytes(td)) {
                typed(&g->code, o, td);
                g->depth -= tdBytes(td);
            }
        } else if (pick < 64) {
            const uint8_t td = kIntTds[rndN(NINT)];
            if (g->depth >= tdBytes(td)) typed(&g->code, OP_NEG, td);
        } else if (pick < 65) {
            /* 类型不符 → 两条 VM 都必须 TRAP 退出 */
            const uint8_t td = rndN(2) ? TD_F32 : TD_F64;
            if (g->depth >= tdBytes(td)) typed(&g->code, OP_NOT, td);
        } else if (pick < 75) {
            const uint8_t sub = (uint8_t)rndN(6);
            if (rndN(2)) {
                const uint8_t td = kIntTds[rndN(NINT)];
                if (g->depth >= 2u * tdBytes(td)) {
                    cmp(&g->code, sub, td);
                    g->depth -= 2u * tdBytes(td) - 1;
                }
            } else {
                const uint8_t td = rndN(2) ? TD_F32 : TD_F64;
                if (g->depth >= 2u * tdBytes(td)) {
                    cmp(&g->code, sub, td);
                    g->depth -= 2u * tdBytes(td) - 1;
                }
            }
        } else if (pick < 82) {
            const uint8_t which = (uint8_t)rndN(3);
            if (which == 0) {
                const uint8_t td = kIntTds[rndN(NINT)];
                if (g->depth >= tdBytes(td)) {
                    coutTd(&g->code, td);
                    g->depth -= tdBytes(td);
                }
            } else if (which == 1) {
                const uint8_t td = rndN(2) ? TD_F32 : TD_F64;
                if (g->depth >= tdBytes(td)) {
                    coutTd(&g->code, td);
                    g->depth -= tdBytes(td);
                }
            } else {
                if (g->depth >= 1) {
                    coutTd(&g->code, TD_U8);
                    g->depth -= 1;
                }
            }
        } else if (pick < 88) {
            /* 整数 → 整数/浮点：定义良好 */
            const uint8_t src = kIntTds[rndN(NINT)];
            if (g->depth >= tdBytes(src)) {
                const uint32_t dstPick = rndN(10);
                uint8_t dst;
                if (dstPick < 8) dst = kIntTds[rndN(NINT)];
                else if (dstPick < 9) dst = TD_F32;
                else dst = TD_F64;
                cvt(&g->code, src, dst);
                g->depth -= tdBytes(src);
                g->depth += tdBytes(dst);
            }
        } else if (pick < 93) {
            /* 浮点 → 整数：先压一个小数值，避免越界 UB */
            const uint8_t dst = kIntTds[rndN(NINT)];
            if (rndN(2)) {
                pushImm(&g->code, TD_F64, safeF64Bits((int64_t)(rndN(2000000)) - 1000000));
                cvt(&g->code, TD_F64, dst);
            } else {
                pushImm(&g->code, TD_F32, safeF32Bits((int64_t)(rndN(2000000)) - 1000000));
                cvt(&g->code, TD_F32, dst);
            }
            g->depth += tdBytes(dst);
        } else if (pick < 95) {
            /* 浮点 → 浮点 */
            const uint8_t src = rndN(2) ? TD_F32 : TD_F64;
            if (g->depth >= tdBytes(src)) {
                if (src == TD_F32) {
                    cvt(&g->code, TD_F32, TD_F64);
                    g->depth += 4;
                } else {
                    cvt(&g->code, TD_F64, TD_F32);
                    g->depth -= 4;
                }
            }
        } else if (pick < 98) {
            /* SQRT / LOG：整数或浮点输入，压 f64 并打印 */
            const uint8_t which = rndN(2) ? OP_SQRT : OP_LOG;
            const uint8_t td = rndN(2) ? kIntTds[rndN(NINT)] : (rndN(2) ? TD_F32 : TD_F64);
            if (g->depth >= tdBytes(td)) {
                typed(&g->code, which, td);
                coutTd(&g->code, TD_F64);
                g->depth -= tdBytes(td);
            }
        } else if (pick < 99) {
            /* 未捕获 THROW：程序提前结束，之前输出必须逐字节一致 */
            pushImm(&g->code, TD_U8, '!');
            coutTd(&g->code, TD_U8);
            opThrow(&g->code, 0);
            break;
        } else {
            /* TRY_BEGIN ... TRY_END 包一段无风险算术（正常路径 + 捕获路径都给） */
            const uint32_t begin = (uint32_t)g->code.n;
            opTryBegin(&g->code, 0);
            pushImm(&g->code, TD_I8, (uint64_t)(int64_t)-7);
            pushImm(&g->code, TD_I8, 2);
            typed(&g->code, OP_DIV, TD_I8);
            coutTd(&g->code, TD_I8);
            opTryEnd(&g->code);
            const uint32_t target = (uint32_t)g->code.n;
            g->code.b[begin + 1] = (uint8_t)target;
            g->code.b[begin + 2] = (uint8_t)(target >> 8);
            g->code.b[begin + 3] = (uint8_t)(target >> 16);
            g->code.b[begin + 4] = (uint8_t)(target >> 24);
        }
        if (g->depth > g->maxDepth) g->maxDepth = g->depth;
    }
    halt(&g->code);
}

/* ---------------- 主流程 ---------------- */
static int writeModule(const char* path, const Buf* code) {
    ModuleImage img;
    jdImageInit(&img);
    img.entryFunc = 0;
    img.funcCount = 1;
    img.codeSize = (uint32_t)code->n;
    img.code = (uint8_t*)code->b;
    ModuleFunc f;
    f.offset = 0;
    f.size = (uint32_t)code->n;
    f.argSize = 0;
    f.retSize = 0;
    f.entry = 0;
    img.funcs = &f;
    size_t n = 0;
    uint8_t* bytes = jdImageSerialize(&img, &n);
    if (!bytes) return 0;
    FILE* fp = fopen(path, "wb");
    if (!fp) {
        free(bytes);
        return 0;
    }
    const int ok = fwrite(bytes, 1, n, fp) == n;
    fclose(fp);
    free(bytes);
    return ok;
}

static int readFile(const char* path, uint8_t** out, size_t* n) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return 0;
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len < 0) {
        fclose(fp);
        return 0;
    }
    uint8_t* b = (uint8_t*)malloc((size_t)len + 1);
    if (!b) {
        fclose(fp);
        return 0;
    }
    const size_t got = fread(b, 1, (size_t)len, fp);
    fclose(fp);
    b[got] = 0;
    *out = b;
    *n = got;
    return 1;
}

static int readFile(const char* path, uint8_t** out, size_t* n);

/* 把两个宿主程序的名字归一化掉：stderr 的 "jadeightc: ..." / "j8run: ..." 只差名字 */
static void normalizeProgName(uint8_t* b, size_t* n) {
    size_t r = 0, w = 0;
    while (r < *n) {
        if (*n - r >= 9 && !memcmp(b + r, "jadeightc", 9)) {
            r += 9;
            continue;
        }
        if (*n - r >= 5 && !memcmp(b + r, "j8run", 5)) {
            r += 5;
            continue;
        }
        b[w++] = b[r++];
    }
    *n = w;
}

/* 去掉 j8run 的 banner 行（二进制安全：只丢掉第一个 '\n' 及其之前的内容） */
static void filterCppStdout(const char* in, const char* out) {
    uint8_t* buf = NULL;
    size_t n = 0;
    if (!readFile(in, &buf, &n)) return;
    size_t skip = 0;
    while (skip < n && buf[skip] != '\n') ++skip;
    if (skip < n) ++skip;
    FILE* o = fopen(out, "wb");
    if (o) {
        if (n > skip) fwrite(buf + skip, 1, n - skip, o);
        fclose(o);
    }
    free(buf);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: difftest <jadeightc> <j8run> [count=100] [seed=1]\n");
        return 2;
    }
    const char* cvm = argv[1];
    const char* cppvm = argv[2];
    const int count = (argc > 3) ? atoi(argv[3]) : 100;
    const uint64_t seed = (argc > 4) ? strtoull(argv[4], NULL, 0) : 1;

    char tmpdir[] = "/tmp/jd_diff_XXXXXX";
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 2;
    }

    int fail = 0;
    for (int i = 0; i < count; ++i) {
        g_rng = seed + (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        Gen g;
        genProgram(&g, 300 + (uint64_t)rndN(400));
        char bcPath[512], cmd[2048];
        char cOut[512], cErr[512], jOut[512], jErr[512], jFil[512];
        snprintf(bcPath, sizeof(bcPath), "%s/p%d.bc", tmpdir, i);
        snprintf(cOut, sizeof(cOut), "%s/p%d.c.out", tmpdir, i);
        snprintf(cErr, sizeof(cErr), "%s/p%d.c.err", tmpdir, i);
        snprintf(jOut, sizeof(jOut), "%s/p%d.j.full", tmpdir, i);
        snprintf(jErr, sizeof(jErr), "%s/p%d.j.err", tmpdir, i);
        snprintf(jFil, sizeof(jFil), "%s/p%d.j.out", tmpdir, i);
        if (!writeModule(bcPath, &g.code)) {
            fprintf(stderr, "difftest: 写模块失败\n");
            free(g.code.b);
            return 2;
        }
        snprintf(cmd, sizeof(cmd), "%s %s > %s 2> %s", cvm, bcPath, cOut, cErr);
        const int rcC = system(cmd);
        snprintf(cmd, sizeof(cmd), "%s %s > %s 2> %s", cppvm, bcPath, jOut, jErr);
        const int rcJ = system(cmd);
        filterCppStdout(jOut, jFil);

        /* 退出码：system() 返回 wait 状态 */
        const int codeC = WIFEXITED(rcC) ? WEXITSTATUS(rcC) : -1;
        const int codeJ = WIFEXITED(rcJ) ? WEXITSTATUS(rcJ) : -1;

        uint8_t *oc = NULL, *oj = NULL, *ec = NULL, *ej = NULL;
        size_t nc = 0, nj = 0, nec = 0, nej = 0;
        readFile(cOut, &oc, &nc);
        readFile(jFil, &oj, &nj);
        readFile(cErr, &ec, &nec);
        readFile(jErr, &ej, &nej);
        int bad = 0;
        const char* why = "";
        if (codeC != codeJ) {
            bad = 1;
            why = "退出码";
        } else if (nc != nj || memcmp(oc ? (char*)oc : "", oj ? (char*)oj : "", nc)) {
            bad = 1;
            why = "stdout";
        } else {
            /* stderr：把宿主程序名前缀归一化后整体比较 */
            if (ec) normalizeProgName(ec, &nec);
            if (ej) normalizeProgName(ej, &nej);
            if (nec != nej || memcmp(ec ? (char*)ec : "", ej ? (char*)ej : "", nec)) {
                bad = 1;
                why = "stderr";
            }
        }
        if (bad) {
            ++fail;
            printf("FAIL #%d（%s）模块 %s\n", i, why, bcPath);
            if (!strcmp(why, "stdout")) {
                printf("  C stdout (%zu 字节) vs C++ stdout (%zu 字节)\n", nc, nj);
                size_t k = 0;
                while (k < nc && k < nj && oc[k] == oj[k]) ++k;
                printf("  首个差异在偏移 %zu： C=0x%02X C++=0x%02X\n", k, k < nc ? oc[k] : 0,
                       k < nj ? oj[k] : 0);
            } else if (!strcmp(why, "stderr")) {
                printf("  C stderr: %s\n  C++ stderr: %s\n", ec ? (char*)ec : "",
                       ej ? (char*)ej : "");
            } else {
                printf("  C rc=%d C++ rc=%d\n", codeC, codeJ);
            }
            free(g.code.b);
            free(oc); free(oj); free(ec); free(ej);
            break; /* 保留失败样本现场，便于诊断 */
        }
        free(g.code.b);
        free(oc); free(oj); free(ec); free(ej);
    }
    printf("差分测试：%d 个随机程序，%d 个不一致（种子 %llu）\n", count, fail,
           (unsigned long long)seed);
    return fail == 0 ? 0 : 1;
}
