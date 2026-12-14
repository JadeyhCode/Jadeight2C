/* ============================================================================
 * Jadeight2C / main.c —— jadeightc 命令行宿主（与 JadeightCompiler/runtime/j8run.cpp 对齐）
 * ============================================================================
 * 用法:
 *   jadeightc <file.bc> [--externs manifest] [--lib path] [--threads N]
 *   jadeightc --selftest
 *
 * 与 j8run 的差异只有一处：stdout 只输出程序本身的输出，不打印 banner，
 * 也不打印 "registered extern[i]"（那些走 stderr），因此可以直接与 .expected 比对。
 * ========================================================================== */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vm.h"

int runSelftest(void);

typedef struct SpmdArg {
    VM* vm;
    Thread* t;
    uint32_t entryFn;
    int id;
} SpmdArg;

static void* spmdMain(void* arg) {
    SpmdArg* a = (SpmdArg*)arg;
    jadeight_thread_id = a->id;
    vmLaunch(a->vm, a->t, a->entryFn);
    return NULL;
}

/* ---- 可移植产物 .j8x：只取其中的字节码模块 ----
 * 库解析（内嵌库/下载兜底）在 j8run 里做；这里若发现产物带有库，给一条提示，
 * 让用户知道该用 j8run，而不是悄悄按"缺符号"抛异常。 */
static uint8_t* readWholeFile(const char* path, size_t* outN) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    const long n = ftell(fp);
    if (n <= 0) { fclose(fp); return NULL; }
    fseek(fp, 0, SEEK_SET);
    uint8_t* buf = (uint8_t*)malloc((size_t)n);
    if (!buf) { fclose(fp); return NULL; }
    const size_t got = fread(buf, 1, (size_t)n, fp);
    fclose(fp);
    if (got != (size_t)n) { free(buf); return NULL; }
    *outN = (size_t)n;
    return buf;
}

static uint32_t rdU32LE(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 返回 0=不是 bundle，1=是（module/moduleLen 指向原缓冲） */
static int parseBundle(const uint8_t* p, size_t n, const uint8_t** module, uint32_t* moduleLen,
                       uint32_t* libCount, uint32_t* urlCount) {
    if (n < 12 || memcmp(p, "J8XB", 4) != 0) return 0;
    if (rdU32LE(p + 4) != 1) return 0;
    const uint32_t mlen = rdU32LE(p + 8);
    if (12 + (size_t)mlen > n) return 0;
    *module = p + 12;
    *moduleLen = mlen;
    /* 跳过模块，读 libCount / urlCount（只为提示用；越界就按 0 处理） */
    size_t at = 12 + (size_t)mlen;
    uint32_t lc = 0, uc = 0;
    if (at + 4 <= n) {
        lc = rdU32LE(p + at);
        at += 4;
        for (uint32_t i = 0; i < lc; ++i) {
            /* 三个字符串都是「u32 长度 + 字节」紧挨着，不是三个连续的长度字 */
            int bad = 0;
            for (int k = 0; k < 3; ++k) {
                if (at + 4 > n) { bad = 1; break; }
                const uint32_t len = rdU32LE(p + at);
                at += 4;
                if (at + len > n) { bad = 1; break; }
                at += len;
            }
            if (bad || at + 4 > n) { lc = 0; break; }
            const uint32_t dl = rdU32LE(p + at);
            at += 4;
            if (at + dl > n) { lc = 0; break; }
            at += dl;
        }
        if (at + 4 <= n) uc = rdU32LE(p + at);
    }
    *libCount = lc;
    *urlCount = uc;
    return 1;
}

static bool loadModulePath(save* dst, const char* path) {
    size_t n = 0;
    uint8_t* buf = readWholeFile(path, &n);
    if (!buf) return false;
    const uint8_t* mod = NULL;
    uint32_t modLen = 0, libs = 0, urls = 0;
    bool ok;
    if (parseBundle(buf, n, &mod, &modLen, &libs, &urls)) {
        if (libs || urls)
            fprintf(stderr,
                    "jadeightc: 提示：%s 是可移植产物（内嵌库 %u / 下载地址 %u）。"
                    "jadeightc 只取其中的字节码模块；需要库解析请用 j8run。\n",
                    path, libs, urls);
        ModuleImage img;
        jdImageInit(&img);
        ok = jdImageDeserialize(&img, mod, modLen) && saveLoadImage(dst, &img);
        jdImageFree(&img);
    } else {
        ModuleImage img;
        jdImageInit(&img);
        ok = jdImageDeserialize(&img, buf, n) && saveLoadImage(dst, &img);
        jdImageFree(&img);
    }
    free(buf);
    return ok;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: jadeightc <main.bc> [--externs manifest] [--lib lib.so] [--threads N]\n"
            "       jadeightc --selftest\n");
}

int main(int argc, char* argv[]) {
    const char* bcPath = NULL;
    const char* manifestPath = NULL;
    int threads = 0;
    int selftest = 0;
    const char* libs[64];
    int libCount = 0;
    libs[libCount++] = "";
    libs[libCount++] = "libc.so.6";

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!strcmp(a, "--externs") && i + 1 < argc) manifestPath = argv[++i];
        else if (!strcmp(a, "--lib") && i + 1 < argc) {
            if (libCount < 64) libs[libCount++] = argv[++i];
            else ++i;
        } else if (!strcmp(a, "--threads") && i + 1 < argc) {
            threads = atoi(argv[++i]);
            if (threads < 1) threads = 1;
        } else if (!strcmp(a, "--selftest")) selftest = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage();
            return 0;
        } else bcPath = a;
    }

    if (selftest) return runSelftest();

    if (!bcPath) {
        usage();
        return 2;
    }

    /* 未显式给 --externs 时自动读取编译器侧车清单（<bc>.externs），与 j8run 行为一致 */
    static char autoManifest[4096];
    if (!manifestPath) {
        snprintf(autoManifest, sizeof(autoManifest), "%s.externs", bcPath);
        if (access(autoManifest, R_OK) == 0) manifestPath = autoManifest;
    }
    /* 标准库原生库（Jadure/TinyVG）：环境变量或构建期默认路径 */
    {
        const char* env = getenv("J8_STDLIB_LIB");
        if (env && *env) {
            if (access(env, R_OK) == 0 && libCount < 64) libs[libCount++] = env;
        }
#ifdef J8_STDLIB_LIB
        if (access(J8_STDLIB_LIB, R_OK) == 0 && libCount < 64) libs[libCount++] = J8_STDLIB_LIB;
#endif
    }

    vmRegisterHostExterns();
    if (manifestPath) vmRegisterExterns(manifestPath, libs, libCount);

    VM vm;
    vmInit(&vm);
    if (!loadModulePath(&vm.module, bcPath)) {
        fprintf(stderr, "jadeightc: cannot load v3 module: %s\n", bcPath);
        vmFree(&vm);
        return 1;
    }

    /* 入口函数下标来自模块头（j8c 的 main 不一定是 0 号函数） */
    const uint16_t entryFn = (uint16_t)vm.module.entryFunc;
    const int N = (threads > 1) ? threads : 1;
    Process* pr = vmNewProcess(&vm);
    Thread** ts = (Thread**)calloc((size_t)N, sizeof(Thread*));
    SpmdArg* args = (SpmdArg*)calloc((size_t)N, sizeof(SpmdArg));
    pthread_t* os = (pthread_t*)calloc((size_t)N, sizeof(pthread_t));
    for (int i = 0; i < N; ++i) ts[i] = vmCreateThread(&vm, pr, entryFn, NULL, 0);

    if (N == 1) {
        jadeight_thread_id = 0;
        vmLaunch(&vm, ts[0], entryFn);
    } else {
        for (int i = 0; i < N; ++i) {
            args[i].vm = &vm;
            args[i].t = ts[i];
            args[i].entryFn = entryFn;
            args[i].id = i;
            if (pthread_create(&os[i], NULL, spmdMain, &args[i]) != 0)
                spmdMain(&args[i]); /* 建线程失败则同步跑 */
        }
        for (int i = 0; i < N; ++i) pthread_join(os[i], NULL);
    }

    int rc = 0;
    for (int i = 0; i < N; ++i) {
        if (atomic_load(&ts[i]->state) == 2) {
            fprintf(stderr, "jadeightc: program exited abnormally (trap)\n");
            rc = 1;
            break;
        }
    }
    free(ts);
    free(args);
    free(os);
    vmFree(&vm);
    return rc;
}
