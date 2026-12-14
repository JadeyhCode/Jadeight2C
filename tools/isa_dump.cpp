// ============================================================================
// Jadeight2C / tools/isa_dump.cpp —— ISA 零漂移检查器
// ============================================================================
// 同时 include 两侧头文件：
//   Jadeight2ReWrite/isa.hpp   （唯一事实源，namespace jadeight）
//   Jadeight2C/isa_c.h         （C11 镜像，全局作用域）
// 逐项对比：opcode 数值 / TypeDesc 数值 / td* 辅助函数 / opName / tdName /
//           opLenFixed（全部 256 个首字节）/ instrLen（对编码器真实写出的字节）/
//           模块格式（序列化↔反序列化交叉验证 + 结构体布局）。
//
// 用法:
//   isa_dump           逐项对比，打印不一致项，退出码 0/1
//   isa_dump --dump    打印真值表（opcode / td / 长度），便于人工核对
//
// 注意：本工具只读 isa.hpp，不修改任何其它目录。
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "../../Jadeight2ReWrite/isa.hpp"   // 真值源：ISA 唯一事实源
#include "isa_c.h"   // C11 镜像（-I 指向 Jadeight2C）

namespace {

int g_checks = 0;
int g_fail = 0;

void check(const std::string& what, bool ok, const std::string& detail = "") {
    ++g_checks;
    if (ok) return;
    ++g_fail;
    std::printf("MISMATCH %s%s%s\n", what.c_str(), detail.empty() ? "" : " — ", detail.c_str());
}

template <class A, class B>
void checkEq(const std::string& what, A a, B b) {
    ++g_checks;
    if (a == b) return;
    ++g_fail;
    if constexpr (std::is_convertible_v<A, long long> && std::is_convertible_v<B, long long>) {
        std::printf("MISMATCH %s — C++ %lld vs C %lld\n", what.c_str(), (long long)a,
                    (long long)b);
    } else {
        std::printf("MISMATCH %s — C++ \"%s\" vs C \"%s\"\n", what.c_str(),
                    std::string(std::string_view(a)).c_str(),
                    std::string(std::string_view(b)).c_str());
    }
}

void dumpTruth() {
    std::printf("=== isa.hpp 真值 dump ===\n");
    std::printf("-- opcode（非 ??? 项）--\n");
    for (unsigned i = 0; i < 256; ++i) {
        const std::string_view n = jadeight::opName((uint8_t)i);
        if (n == "???") continue;
        uint8_t buf[8] = {(uint8_t)i, 3, 0, 0, 0, 0, 0, 0};
        std::printf("  0x%02X %-14s instrLen=%2u fixed=%2u\n", i, std::string(n).c_str(),
                    jadeight::instrLen(buf), jadeight::opLenFixed((uint8_t)i));
    }
    std::printf("-- TypeDesc --\n");
    for (unsigned td = 0; td < 32; ++td) {
        const std::string_view n = jadeight::tdName((uint8_t)td);
        if (n == "?") continue;
        std::printf("  0x%02X %-4s width=%u sign=%d fp=%d ptr=%d bytes=%u valid=%d\n", td,
                    std::string(n).c_str(), jadeight::tdWidth((uint8_t)td),
                    (int)jadeight::tdSigned((uint8_t)td), (int)jadeight::tdFloat((uint8_t)td),
                    (int)jadeight::tdPtr((uint8_t)td), jadeight::tdBytes((uint8_t)td),
                    (int)jadeight::tdValid((uint8_t)td));
    }
    std::printf("-- 模块格式 --\n");
    // 序列化后的函数目录项大小（v4：offset+size+u16 argSize+u16 retSize = 12B）
    std::printf("  magic=\"J3BC\" version=4 header=20 funcEntry=12\n");
}

// 每个 opcode 用 C++ 编码器写出真实字节，再让两张长度表（C++/C）和编码器长度三者对齐
void checkEncodings() {
    struct Enc {
        std::string name;
        std::vector<uint8_t> bytes;
    };
    std::vector<Enc> encs;

    auto add = [&](const std::string& name, jadeight::Asm a) { encs.push_back({name, a.b}); };

    add("TRAP", jadeight::Asm().trap());
    add("NOP", jadeight::Asm().nop());
    add("HALT", jadeight::Asm().halt());
    add("JMP", jadeight::Asm().jmpLabel(8));
    add("BRANCH", jadeight::Asm().branchLabel(8));
    add("TRY_BEGIN", jadeight::Asm().tryBegin(8));
    add("THROW", jadeight::Asm().throwOp(8));
    add("TRY_END", jadeight::Asm().tryEnd());
    add("CALL", jadeight::Asm().call(1, 2, 3));
    add("CALL_IND", jadeight::Asm().callInd(1, 2, 3));
    add("RET", jadeight::Asm().ret());
    add("JMP_IND", jadeight::Asm().op(jadeight::OP_JMP_IND));
    add("STACK_INIT", jadeight::Asm().stackInit(1, 2));
    add("SCOPE_PUSH", jadeight::Asm().scopePush());
    add("SCOPE_POP", jadeight::Asm().scopePop());
    add("STACK_MOVE", jadeight::Asm().stackMove(8));
    add("STACK_ALLOC", jadeight::Asm().stackAlloc(8));
    add("LOAD", jadeight::Asm().load(jadeight::TD_U64, 1, 2, 3));
    add("STORE", jadeight::Asm().store(jadeight::TD_U64, 1, 2, 3));
    add("LEA", jadeight::Asm().lea(1, 2));
    add("NEW_HEAP", jadeight::Asm().newHeap(1, 2));
    add("DEL_HEAP", jadeight::Asm().delHeap(1));
    add("NEW_ARRAY", jadeight::Asm().newArray(1, 2));
    add("FREE_ARRAY", jadeight::Asm().freeArray(1));
    add("MEMCPY", jadeight::Asm().memcpyOp(1, 2, 3, 4, 5));
    add("GET_ADDRS", jadeight::Asm().getAddrs());
    const uint8_t allTds[] = {jadeight::TD_U8,  jadeight::TD_U16, jadeight::TD_U32,
                              jadeight::TD_U64, jadeight::TD_I8,  jadeight::TD_I16,
                              jadeight::TD_I32, jadeight::TD_I64, jadeight::TD_F32,
                              jadeight::TD_F64, jadeight::TD_PTR};
    for (uint8_t td : allTds) {
        const std::string tdn(jadeight::tdName(td));
        add("MOVI " + tdn, jadeight::Asm().movi(td, 1, 2));
        add("PUSH_IMM " + tdn, jadeight::Asm().pushImm(td, 2));
        add("LOAD " + tdn, jadeight::Asm().load(td, 1, 0, 8));
        add("STORE " + tdn, jadeight::Asm().store(td, 1, 1, 8));
        add("PUSH_REG " + tdn, jadeight::Asm().pushReg(td, 1));
        add("POP_REG " + tdn, jadeight::Asm().popReg(td, 1));
        add("ATOMIC_ADD " + tdn, jadeight::Asm().atomic(jadeight::OP_ATOMIC_ADD, td, 1, 2, 3));
        add("COUT " + tdn, jadeight::Asm().cout(td));
    }
    add("MOV", jadeight::Asm().mov(1, 2));
    add("CMP LT", jadeight::Asm().cmp(jadeight::CMP_LT, jadeight::TD_U64));
    add("CVT", jadeight::Asm().cvt(jadeight::TD_U64, jadeight::TD_I64));
    add("GET_SYSTEM", jadeight::Asm().getSystem());
    add("EXTERN_CALL", jadeight::Asm().op(jadeight::OP_EXTERN_CALL).u8(1).u32(2).u32(3));
    add("DL_REG", jadeight::Asm().op(jadeight::OP_DL_REG).u32(1).u32(2).u32(3));
    add("DL_CALL", jadeight::Asm().op(jadeight::OP_DL_CALL).u32(1).u32(2).u32(3));
    add("JIT_SUBMIT", jadeight::Asm().jitSubmit(1, 2));
    add("JIT_COMPILE", jadeight::Asm().jitCompileBlob(1, 2, 3));
    add("CALL_NATIVE", jadeight::Asm().callNative(1, 2, 3));
    add("ATOMIC_LOAD", jadeight::Asm().atomic(jadeight::OP_ATOMIC_LOAD, jadeight::TD_U64, 1, 2, 3));
    add("ATOMIC_STORE",
        jadeight::Asm().atomic(jadeight::OP_ATOMIC_STORE, jadeight::TD_U64, 1, 2, 3));
    add("ATOMIC_XCHG", jadeight::Asm().atomic(jadeight::OP_ATOMIC_XCHG, jadeight::TD_U64, 1, 2, 3));
    add("ATOMIC_CAS", jadeight::Asm().atomic(jadeight::OP_ATOMIC_CAS, jadeight::TD_U64, 1, 2, 3));
    add("FUNC_ADDR", jadeight::Asm().funcAddr(1));
    add("THREAD_SPAWN", jadeight::Asm().threadSpawn(1, 2, 3));
    add("THREAD_JOIN", jadeight::Asm().threadJoin(1));
    add("THREAD_EXIT", jadeight::Asm().threadExit());
    add("THREAD_SELF", jadeight::Asm().threadSelf(1));
    add("THREAD_YIELD", jadeight::Asm().threadYield());
    add("PROC_SPAWN", jadeight::Asm().procSpawn(1, 2));
    add("PROC_WAIT", jadeight::Asm().procWait(1, 2));
    add("PROC_EXIT", jadeight::Asm().procExit());
    add("PROC_SELF", jadeight::Asm().procSelf(1));
    add("PROC_SHARE", jadeight::Asm().procShare(1, 2));
    {
        const jadeight::Op typedOps[] = {
            jadeight::OP_ADD,  jadeight::OP_SUB, jadeight::OP_MUL,  jadeight::OP_DIV,
            jadeight::OP_REM,  jadeight::OP_NEG, jadeight::OP_SHL,  jadeight::OP_SHR,
            jadeight::OP_AND,  jadeight::OP_OR,  jadeight::OP_XOR,  jadeight::OP_NOT,
            jadeight::OP_SQRT, jadeight::OP_LOG};
        for (jadeight::Op o : typedOps) {
            jadeight::Asm a;
            a.typed(o, jadeight::TD_U64);
            add(std::string(jadeight::opName((uint8_t)o)), a);
        }
    }

    for (const Enc& e : encs) {
        const uint8_t op = e.bytes[0];
        const uint32_t enc = (uint32_t)e.bytes.size();
        const uint32_t ilCpp = jadeight::instrLen(e.bytes.data());
        const uint32_t ilC = ::instrLen(e.bytes.data());
        const uint32_t fixedCpp = jadeight::opLenFixed(op);
        const uint32_t fixedC = ::opLenFixed(op);
        char what[160];
        std::snprintf(what, sizeof(what), "%s：编码器=%u", e.name.c_str(), enc);
        const std::string w(what);
        checkEq(w + " / instrLen(C++)", enc, ilCpp);
        checkEq(w + " / instrLen(C)", enc, ilC);
        checkEq(w + " / instrLen 两侧一致", ilCpp, ilC);
        const bool immOp = (op == jadeight::OP_MOVI || op == jadeight::OP_PUSH_IMM);
        const uint32_t fixedAdjCpp =
            immOp ? fixedCpp + jadeight::tdBytes(e.bytes[1]) : fixedCpp;
        const uint32_t fixedAdjC = immOp ? fixedC + ::tdBytes(e.bytes[1]) : fixedC;
        checkEq(w + " / opLenFixed(+imm)(C++)", enc, fixedAdjCpp);
        checkEq(w + " / opLenFixed(+imm)(C)", enc, fixedAdjC);
    }
}

// 任意首字节（含非法 opcode）的两侧 instrLen 必须一致
void checkInstrLenAllBytes() {
    const uint8_t tds[] = {0, 1, 3, 8, 10, 11, 19, 0x1F};
    for (unsigned op = 0; op < 256; ++op) {
        for (uint8_t td : tds) {
            uint8_t buf[64];
            std::memset(buf, 0, sizeof(buf));
            buf[0] = (uint8_t)op;
            buf[1] = td;
            checkEq("instrLen(0x" + std::to_string(op) + ", td=" + std::to_string(td) + ")",
                    jadeight::instrLen(buf), ::instrLen(buf));
        }
    }
}

void checkModuleFormat() {
    jadeight::ModuleImage img;
    img.entryFunc = 1;
    img.code = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    jadeight::ModuleFunc f0;
    f0.offset = 0; f0.size = 3; f0.argSize = 8; f0.retSize = 16; f0.entry = 0;
    jadeight::ModuleFunc f1;
    f1.offset = 3; f1.size = 4; f1.argSize = 0; f1.retSize = 0; f1.entry = 3;
    img.funcs = {f0, f1};

    checkEq("magic 'J'", 'J', JD_MODULE_MAGIC0);
    checkEq("magic '3'", '3', JD_MODULE_MAGIC1);
    checkEq("magic 'B'", 'B', JD_MODULE_MAGIC2);
    checkEq("magic 'C'", 'C', JD_MODULE_MAGIC3);
    checkEq("version", 4u, JD_MODULE_VERSION);
    checkEq("header size", (size_t)20, (size_t)JD_MODULE_HEADER_SIZE);
    // v4：序列化目录项 12B（C++ 的 ModuleFunc 结构体保留 entry 字段，sizeof 不再等于线格式）
    checkEq("func entry size == 12", 12u, (size_t)JD_MODULE_FUNC_SIZE);
    checkEq("ModuleFunc.offset", offsetof(jadeight::ModuleFunc, offset), offsetof(ModuleFunc, offset));
    checkEq("ModuleFunc.size", offsetof(jadeight::ModuleFunc, size), offsetof(ModuleFunc, size));
    checkEq("ModuleFunc.argSize", offsetof(jadeight::ModuleFunc, argSize),
            offsetof(ModuleFunc, argSize));
    checkEq("ModuleFunc.retSize", offsetof(jadeight::ModuleFunc, retSize),
            offsetof(ModuleFunc, retSize));
    checkEq("ModuleFunc.entry", offsetof(jadeight::ModuleFunc, entry), offsetof(ModuleFunc, entry));

    const std::vector<uint8_t> bytes = img.serialize();
    ModuleImage cimg;
    jdImageInit(&cimg);
    const bool ok = jdImageDeserialize(&cimg, bytes.data(), bytes.size());
    check("C 侧反序列化 C++ 序列化产物", ok);
    if (ok) {
        checkEq("entryFunc", img.entryFunc, cimg.entryFunc);
        checkEq("funcCount", (uint32_t)img.funcs.size(), cimg.funcCount);
        checkEq("codeSize", (uint32_t)img.code.size(), cimg.codeSize);
        for (uint32_t i = 0; i < cimg.funcCount && i < img.funcs.size(); ++i) {
            checkEq("funcs[i].offset", img.funcs[i].offset, cimg.funcs[i].offset);
            checkEq("funcs[i].size", img.funcs[i].size, cimg.funcs[i].size);
            checkEq("funcs[i].argSize", img.funcs[i].argSize, cimg.funcs[i].argSize);
            checkEq("funcs[i].retSize", img.funcs[i].retSize, cimg.funcs[i].retSize);
            checkEq("funcs[i].entry", img.funcs[i].entry, cimg.funcs[i].entry);
        }
        check("code content",
              cimg.codeSize == 0 || !std::memcmp(img.code.data(), cimg.code, cimg.codeSize));
    }
    size_t n = 0;
    uint8_t* back = jdImageSerialize(&cimg, &n);
    check("C 侧序列化成功", back != nullptr);
    if (back) {
        checkEq("C 序列化字节数", bytes.size(), n);
        check("C 序列化逐字节相同", n == bytes.size() && !std::memcmp(bytes.data(), back, n));
        jadeight::ModuleImage re;
        check("C++ 侧反序列化 C 序列化产物", re.deserialize(back, n));
        checkEq("回环 entryFunc", img.entryFunc, re.entryFunc);
        checkEq("回环 codeSize", (uint32_t)img.code.size(), (uint32_t)re.code.size());
        free(back);
    }
    jdImageFree(&cimg);
}

// TD / opcode / 名称表 / 辅助函数全量对比
void checkTables() {
    struct OpPair {
        const char* name;
        jadeight::Op cpp;
        Op c;
    };
    const OpPair ops[] = {
        {"TRAP", jadeight::OP_TRAP, OP_TRAP},
        {"NOP", jadeight::OP_NOP, OP_NOP},
        {"HALT", jadeight::OP_HALT, OP_HALT},
        {"JMP", jadeight::OP_JMP, OP_JMP},
        {"BRANCH", jadeight::OP_BRANCH, OP_BRANCH},
        {"CALL", jadeight::OP_CALL, OP_CALL},
        {"CALL_IND", jadeight::OP_CALL_IND, OP_CALL_IND},
        {"RET", jadeight::OP_RET, OP_RET},
        {"JMP_IND", jadeight::OP_JMP_IND, OP_JMP_IND},
        {"TRY_BEGIN", jadeight::OP_TRY_BEGIN, OP_TRY_BEGIN},
        {"THROW", jadeight::OP_THROW, OP_THROW},
        {"TRY_END", jadeight::OP_TRY_END, OP_TRY_END},
        {"STACK_INIT", jadeight::OP_STACK_INIT, OP_STACK_INIT},
        {"SCOPE_PUSH", jadeight::OP_SCOPE_PUSH, OP_SCOPE_PUSH},
        {"SCOPE_POP", jadeight::OP_SCOPE_POP, OP_SCOPE_POP},
        {"STACK_MOVE", jadeight::OP_STACK_MOVE, OP_STACK_MOVE},
        {"STACK_ALLOC", jadeight::OP_STACK_ALLOC, OP_STACK_ALLOC},
        {"LOAD", jadeight::OP_LOAD, OP_LOAD},
        {"STORE", jadeight::OP_STORE, OP_STORE},
        {"LEA", jadeight::OP_LEA, OP_LEA},
        {"NEW_HEAP", jadeight::OP_NEW_HEAP, OP_NEW_HEAP},
        {"DEL_HEAP", jadeight::OP_DEL_HEAP, OP_DEL_HEAP},
        {"NEW_ARRAY", jadeight::OP_NEW_ARRAY, OP_NEW_ARRAY},
        {"FREE_ARRAY", jadeight::OP_FREE_ARRAY, OP_FREE_ARRAY},
        {"MEMCPY", jadeight::OP_MEMCPY, OP_MEMCPY},
        {"GET_ADDRS", jadeight::OP_GET_ADDRS, OP_GET_ADDRS},
        {"MOVI", jadeight::OP_MOVI, OP_MOVI},
        {"MOV", jadeight::OP_MOV, OP_MOV},
        {"PUSH_REG", jadeight::OP_PUSH_REG, OP_PUSH_REG},
        {"POP_REG", jadeight::OP_POP_REG, OP_POP_REG},
        {"PUSH_IMM", jadeight::OP_PUSH_IMM, OP_PUSH_IMM},
        {"ADD", jadeight::OP_ADD, OP_ADD},
        {"SUB", jadeight::OP_SUB, OP_SUB},
        {"MUL", jadeight::OP_MUL, OP_MUL},
        {"DIV", jadeight::OP_DIV, OP_DIV},
        {"REM", jadeight::OP_REM, OP_REM},
        {"NEG", jadeight::OP_NEG, OP_NEG},
        {"SHL", jadeight::OP_SHL, OP_SHL},
        {"SHR", jadeight::OP_SHR, OP_SHR},
        {"AND", jadeight::OP_AND, OP_AND},
        {"OR", jadeight::OP_OR, OP_OR},
        {"XOR", jadeight::OP_XOR, OP_XOR},
        {"NOT", jadeight::OP_NOT, OP_NOT},
        {"CMP", jadeight::OP_CMP, OP_CMP},
        {"SQRT", jadeight::OP_SQRT, OP_SQRT},
        {"LOG", jadeight::OP_LOG, OP_LOG},
        {"CVT", jadeight::OP_CVT, OP_CVT},
        {"COUT", jadeight::OP_COUT, OP_COUT},
        {"GET_SYSTEM", jadeight::OP_GET_SYSTEM, OP_GET_SYSTEM},
        {"EXTERN_CALL", jadeight::OP_EXTERN_CALL, OP_EXTERN_CALL},
        {"DL_REG", jadeight::OP_DL_REG, OP_DL_REG},
        {"DL_CALL", jadeight::OP_DL_CALL, OP_DL_CALL},
        {"JIT_SUBMIT", jadeight::OP_JIT_SUBMIT, OP_JIT_SUBMIT},
        {"JIT_COMPILE", jadeight::OP_JIT_COMPILE, OP_JIT_COMPILE},
        {"CALL_NATIVE", jadeight::OP_CALL_NATIVE, OP_CALL_NATIVE},
        {"ATOMIC_LOAD", jadeight::OP_ATOMIC_LOAD, OP_ATOMIC_LOAD},
        {"ATOMIC_STORE", jadeight::OP_ATOMIC_STORE, OP_ATOMIC_STORE},
        {"ATOMIC_XCHG", jadeight::OP_ATOMIC_XCHG, OP_ATOMIC_XCHG},
        {"ATOMIC_CAS", jadeight::OP_ATOMIC_CAS, OP_ATOMIC_CAS},
        {"ATOMIC_ADD", jadeight::OP_ATOMIC_ADD, OP_ATOMIC_ADD},
        {"FUNC_ADDR", jadeight::OP_FUNC_ADDR, OP_FUNC_ADDR},
        {"THREAD_SPAWN", jadeight::OP_THREAD_SPAWN, OP_THREAD_SPAWN},
        {"THREAD_JOIN", jadeight::OP_THREAD_JOIN, OP_THREAD_JOIN},
        {"THREAD_EXIT", jadeight::OP_THREAD_EXIT, OP_THREAD_EXIT},
        {"THREAD_SELF", jadeight::OP_THREAD_SELF, OP_THREAD_SELF},
        {"THREAD_YIELD", jadeight::OP_THREAD_YIELD, OP_THREAD_YIELD},
        {"PROC_SPAWN", jadeight::OP_PROC_SPAWN, OP_PROC_SPAWN},
        {"PROC_WAIT", jadeight::OP_PROC_WAIT, OP_PROC_WAIT},
        {"PROC_EXIT", jadeight::OP_PROC_EXIT, OP_PROC_EXIT},
        {"PROC_SELF", jadeight::OP_PROC_SELF, OP_PROC_SELF},
        {"PROC_SHARE", jadeight::OP_PROC_SHARE, OP_PROC_SHARE},
    };
    /* isa.hpp 注释里的 “68 条” 是异常指令加入前的数字：实际枚举 71 条 */
    checkEq("opcode 数量", sizeof(ops) / sizeof(ops[0]), (size_t)71);
    for (const OpPair& o : ops)
        checkEq(std::string("opcode ") + o.name, (unsigned)o.cpp, (unsigned)o.c);

    struct TdPair {
        const char* name;
        jadeight::TypeDesc cpp;
        TypeDesc c;
    };
    const TdPair tds[] = {
        {"TD_U8", jadeight::TD_U8, TD_U8},   {"TD_U16", jadeight::TD_U16, TD_U16},
        {"TD_U32", jadeight::TD_U32, TD_U32}, {"TD_U64", jadeight::TD_U64, TD_U64},
        {"TD_I8", jadeight::TD_I8, TD_I8},   {"TD_I16", jadeight::TD_I16, TD_I16},
        {"TD_I32", jadeight::TD_I32, TD_I32}, {"TD_I64", jadeight::TD_I64, TD_I64},
        {"TD_F32", jadeight::TD_F32, TD_F32}, {"TD_F64", jadeight::TD_F64, TD_F64},
        {"TD_PTR", jadeight::TD_PTR, TD_PTR},
    };
    for (const TdPair& t : tds)
        checkEq(std::string("td ") + t.name, (unsigned)t.cpp, (unsigned)t.c);

    for (unsigned i = 0; i < 256; ++i) {
        char pre[48];
        std::snprintf(pre, sizeof(pre), "opcode[0x%02X] ", i);
        const std::string p(pre);
        checkEq(p + "opName", jadeight::opName((uint8_t)i), ::opName((uint8_t)i));
        checkEq(p + "opLenFixed", jadeight::opLenFixed((uint8_t)i), ::opLenFixed((uint8_t)i));
    }
    for (unsigned i = 0; i < 256; ++i) {
        char pre[48];
        std::snprintf(pre, sizeof(pre), "td[0x%02X] ", i);
        const std::string p(pre);
        checkEq(p + "tdName", jadeight::tdName((uint8_t)i), ::tdName((uint8_t)i));
        checkEq(p + "tdWidth", jadeight::tdWidth((uint8_t)i), ::tdWidth((uint8_t)i));
        checkEq(p + "tdSigned", (int)jadeight::tdSigned((uint8_t)i), (int)::tdSigned((uint8_t)i));
        checkEq(p + "tdFloat", (int)jadeight::tdFloat((uint8_t)i), (int)::tdFloat((uint8_t)i));
        checkEq(p + "tdPtr", (int)jadeight::tdPtr((uint8_t)i), (int)::tdPtr((uint8_t)i));
        checkEq(p + "tdBytes", jadeight::tdBytes((uint8_t)i), ::tdBytes((uint8_t)i));
        checkEq(p + "tdValid", (int)jadeight::tdValid((uint8_t)i), (int)::tdValid((uint8_t)i));
    }
    checkEq("CMP_LT", (unsigned)jadeight::CMP_LT, (unsigned)CMP_LT);
    checkEq("CMP_LE", (unsigned)jadeight::CMP_LE, (unsigned)CMP_LE);
    checkEq("CMP_EQ", (unsigned)jadeight::CMP_EQ, (unsigned)CMP_EQ);
    checkEq("CMP_NE", (unsigned)jadeight::CMP_NE, (unsigned)CMP_NE);
    checkEq("CMP_GT", (unsigned)jadeight::CMP_GT, (unsigned)CMP_GT);
    checkEq("CMP_GE", (unsigned)jadeight::CMP_GE, (unsigned)CMP_GE);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--dump") == 0) {
        dumpTruth();
        return 0;
    }
    checkTables();
    checkEncodings();
    checkInstrLenAllBytes();
    checkModuleFormat();
    std::printf("ISA 对照：%d 项检查，%d 项不一致\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
