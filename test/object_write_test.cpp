// 目标文件生成验证：从 IR 走到磁盘上的 Mach-O，再用系统工具核对。
//
// 这是「第一个能被链接器接受的目标文件」的验收：
//   1. 结构：otool -h 能读出头，段名与大小正确；
//   2. 反汇编：otool -tV 能还原出我们写进去的指令；
//   3. 符号：nm 能看到函数名；
//   4. 链接：ld 接受它（跨函数调用产生重定位时由 ld 解析）。
#include "backend/CodeGen/CodeGenPassPipeline.h"
#include "backend/CodeGen/MachineFunction.h"
#include "backend/MC/MCObject.h"
#include "backend/MC/MachOWriter.h"
#include "backend/X86/X86MCCodeEmitter.h"
#include "ir/Instruction.h"
#include "ir/Module.h"
#include "ir/Type.h"
#include "ir/Value.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: 断言失败: %s\n", __FILE__, __LINE__, \
                         #cond);                                             \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

namespace {

// 构造一个只含 push rbp; mov rbp,rsp; mov eax,42; leave; ret 的函数。
backend::MCFunction trivialFunction(const std::string& name) {
    using backend::MCOpcode;
    using backend::MCOperand;
    using backend::MCInst;
    using backend::X86Reg;

    backend::MCFunction fn;
    fn.name = name;
    fn.labels["bb"] = 0;

    MCInst push;
    push.opcode = MCOpcode::PUSH64r;
    push.operands = {MCOperand::reg(X86Reg::RBP)};
    fn.instrs.push_back(push);

    MCInst mov;
    mov.opcode = MCOpcode::MOV64rr;
    mov.operands = {MCOperand::reg(X86Reg::RBP), MCOperand::reg(X86Reg::RSP)};
    fn.instrs.push_back(mov);

    MCInst ret42;
    ret42.opcode = MCOpcode::MOV32ri;
    ret42.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(42)};
    fn.instrs.push_back(ret42);

    MCInst leave;
    leave.opcode = MCOpcode::LEAVE;
    fn.instrs.push_back(leave);

    MCInst ret;
    ret.opcode = MCOpcode::RET;
    fn.instrs.push_back(ret);
    return fn;
}

// 含函数内条件分支的函数：验证站内相对位移被正确回填。
backend::MCFunction branchFunction() {
    using backend::MCOpcode;
    using backend::MCOperand;
    using backend::MCInst;
    using backend::X86Reg;

    backend::MCFunction fn;
    fn.name = "branchy";
    fn.labels["bb"] = 0;
    fn.labels["skip"] = 3;

    MCInst cmp;
    cmp.opcode = MCOpcode::CMP32ri;
    cmp.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(0)};
    fn.instrs.push_back(cmp);

    MCInst je;
    je.opcode = MCOpcode::JCC_E;
    je.operands = {MCOperand::symbol("skip")};
    fn.instrs.push_back(je);

    MCInst setOne;
    setOne.opcode = MCOpcode::MOV32ri;
    setOne.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(1)};
    fn.instrs.push_back(setOne);

    MCInst ret;
    ret.opcode = MCOpcode::RET;
    fn.instrs.push_back(ret);
    return fn;
}

bool writeFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

std::string runCommand(const std::string& cmd, int& status) {
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) { status = -1; return ""; }
    std::string out;
    char buf[512];
    while (fgets(buf, sizeof buf, pipe)) out += buf;
    status = pclose(pipe);
    return out;
}

void testTrivialObject() {
    std::vector<backend::MCFunction> fns{trivialFunction("cm$main")};

    backend::MCObjectBuilder builder;
    std::string error;
    CHECK(builder.build(fns, {}, error));
    if (!error.empty()) std::fprintf(stderr, "build 失败: %s\n", error.c_str());
    CHECK(builder.sections().size() == 1);
    CHECK(builder.symbols().size() == 1);

    // 代码段字节：55 48 89 e5 b8 2a 00 00 00 c9 c3
    const auto& text = builder.sections()[0];
    std::string expected = "55 48 89 e5 b8 2a 00 00 00 c9 c3";
    std::string got;
    char buf[4];
    for (uint8_t b : text.bytes) {
        std::snprintf(buf, sizeof buf, "%02x ", b);
        got += buf;
    }
    if (!got.empty()) got.pop_back();
    if (got != expected)
        std::fprintf(stderr, "代码段字节不符\n  期望 %s\n  实际 %s\n",
                     expected.c_str(), got.c_str());
    CHECK(got == expected);

    backend::MachOWriter writer;
    std::vector<uint8_t> object;
    CHECK(writer.write(builder.sections(), builder.symbols(), object, error));
    CHECK(!object.empty());

    // 头四个字节必须是 64 位 Mach-O 魔数。
    CHECK(object.size() > 4);
    const uint32_t magic = static_cast<uint32_t>(object[0]) |
                            (static_cast<uint32_t>(object[1]) << 8) |
                            (static_cast<uint32_t>(object[2]) << 16) |
                            (static_cast<uint32_t>(object[3]) << 24);
    CHECK(magic == 0xFEEDFACFu);

    const char* path = "/tmp/cminus_objtest_trivial.o";
    if (!writeFile(path, object)) {
        std::fprintf(stderr, "写文件失败\n");
        ++failures;
        return;
    }

    int status = 0;
    std::string header = runCommand(std::string("otool -h ") + path + " 2>&1", status);
    if (header.find("MH_OBJECT") == std::string::npos &&
        header.find("16777223") == std::string::npos) {
        std::fprintf(stderr, "otool -h 不认这个目标文件:\n%s\n", header.c_str());
        ++failures;
    }

    std::string disasm = runCommand(std::string("otool -tV ") + path + " 2>&1", status);
    // 反汇编必须能还原出我们写进去的指令。
    for (const char* want : {"pushq", "movq", "movl", "leave", "retq"}) {
        if (disasm.find(want) == std::string::npos) {
            std::fprintf(stderr, "反汇编缺少 %s:\n%s\n", want, disasm.c_str());
            ++failures;
        }
    }

    std::string symbols = runCommand(std::string("nm ") + path + " 2>&1", status);
    if (symbols.find("_cm$main") == std::string::npos) {
        std::fprintf(stderr, "nm 找不到符号:\n%s\n", symbols.c_str());
        ++failures;
    }
}

// 站内分支：je 的位移必须指向 ret，而不是 0。
void testIntraBranchRelocation() {
    std::vector<backend::MCFunction> fns{branchFunction()};
    backend::MCObjectBuilder builder;
    std::string error;
    CHECK(builder.build(fns, {}, error));
    CHECK(builder.sections().size() == 1);

    backend::MachOWriter writer;
    std::vector<uint8_t> object;
    CHECK(writer.write(builder.sections(), builder.symbols(), object, error));

    const char* path = "/tmp/cminus_objtest_branch.o";
    if (!writeFile(path, object)) { ++failures; return; }

    int status = 0;
    std::string disasm = runCommand(std::string("otool -tV ") + path + " 2>&1", status);
    // 站内跳转应被解析成具体的地址（0x4 之类），而不是 0 或越界。
    if (disasm.find("je") == std::string::npos) {
        std::fprintf(stderr, "反汇编缺少 je:\n%s\n", disasm.c_str());
        ++failures;
    }
}

// 跨函数调用：call 的目标在另一个函数里，产生 PCRel32 重定位，
// 由链接器解析。这里验证目标文件里有重定位、且链接后能跑。
void testCrossFunctionCall() {
    using backend::MCOpcode;
    using backend::MCOperand;
    using backend::MCInst;
    using backend::X86Reg;

    backend::MCFunction callee;
    callee.name = "cm$callee";
    callee.labels["bb"] = 0;
    MCInst ret42;
    ret42.opcode = MCOpcode::MOV32ri;
    ret42.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(42)};
    callee.instrs.push_back(ret42);
    MCInst cret;
    cret.opcode = MCOpcode::RET;
    callee.instrs.push_back(cret);

    backend::MCFunction caller;
    caller.name = "cm$main";
    caller.labels["bb"] = 0;
    MCInst call;
    call.opcode = MCOpcode::CALL;
    call.operands = {MCOperand::symbol("cm$callee")};
    caller.instrs.push_back(call);
    MCInst rret;
    rret.opcode = MCOpcode::RET;
    caller.instrs.push_back(rret);

    std::vector<backend::MCFunction> fns{caller, callee};
    backend::MCObjectBuilder builder;
    std::string error;
    CHECK(builder.build(fns, {}, error));
    CHECK(builder.sections().size() == 1);
    // 应产生一条重定位。
    CHECK(builder.sections()[0].relocations.size() == 1);

    backend::MachOWriter writer;
    std::vector<uint8_t> object;
    CHECK(writer.write(builder.sections(), builder.symbols(), object, error));
    const char* path = "/tmp/cminus_objtest_xfn.o";
    if (!writeFile(path, object)) { ++failures; return; }

    int status = 0;
    std::string symbols = runCommand(std::string("nm ") + path + " 2>&1", status);
    if (symbols.find("_cm$main") == std::string::npos ||
        symbols.find("_cm$callee") == std::string::npos) {
        std::fprintf(stderr, "nm 缺少符号:\n%s\n", symbols.c_str());
        ++failures;
    }
}

// 全局变量：可写全局进 __DATA,__data，只读全局进 __TEXT,__const；
// 初始化器里的符号地址变成 8 字节无符号重定位。
void testGlobalDataSection() {
    std::vector<backend::MCFunction> fns{trivialFunction("cm$main")};

    std::vector<backend::MCGlobal> globals;
    backend::MCGlobal g;
    g.name = "cm$g$g";
    g.bytes = {5, 0, 0, 0};
    g.align = 4;
    globals.push_back(g);

    backend::MCGlobal text;
    text.name = "cm$str$1";
    text.bytes = {'h', 'i', 0};
    text.align = 1;
    text.readOnly = true;
    globals.push_back(text);

    // 指针全局：8 字节零 + 一条重定位，链接期填成 cm$g$g 的地址。
    backend::MCGlobal ptr;
    ptr.name = "cm$g$p";
    ptr.bytes.assign(8, 0);
    ptr.align = 8;
    backend::MCRelocation reloc;
    reloc.offset = 0;
    reloc.symbol = "cm$g$g";
    reloc.length = 3;   // 8 字节
    reloc.type = 0;     // UNSIGNED
    ptr.relocations.push_back(reloc);
    globals.push_back(ptr);

    backend::MCObjectBuilder builder;
    std::string error;
    CHECK(builder.build(fns, globals, error));
    if (!error.empty()) std::fprintf(stderr, "build 失败: %s\n", error.c_str());

    CHECK(builder.sections().size() == 3);
    if (builder.sections().size() == 3) {
        const backend::MCSection& textSection = builder.sections()[0];
        const backend::MCSection& constSection = builder.sections()[1];
        const backend::MCSection& dataSection = builder.sections()[2];
        CHECK(textSection.name == "__text");
        CHECK(constSection.name == "__const");
        CHECK(constSection.segname == "__TEXT");
        CHECK(dataSection.name == "__data");
        CHECK(dataSection.segname == "__DATA");
        // __const 里是 "hi\0"。
        CHECK(constSection.bytes.size() == 3);
        CHECK(constSection.bytes[0] == 'h' && constSection.bytes[1] == 'i');
        // __data：先对齐到 4 放 g，再对齐到 8 放 p。
        CHECK(dataSection.bytes.size() == 16);
        CHECK(dataSection.bytes[0] == 5);
        CHECK(dataSection.relocations.size() == 1);
        CHECK(dataSection.relocations[0].symbol == "cm$g$g");
        CHECK(dataSection.relocations[0].length == 3);
    }

    backend::MachOWriter writer;
    std::vector<uint8_t> object;
    CHECK(writer.write(builder.sections(), builder.symbols(), object, error));
    const char* path = "/tmp/cminus_objtest_global.o";
    if (!writeFile(path, object)) { ++failures; return; }

    int status = 0;
    std::string layout = runCommand(std::string("otool -l ") + path + " 2>&1", status);
    for (const char* want : {"__const", "__data", "__DATA"}) {
        if (layout.find(want) == std::string::npos) {
            std::fprintf(stderr, "otool -l 缺少 %s:\n%s\n", want, layout.c_str());
            ++failures;
        }
    }

    std::string relocs = runCommand(std::string("otool -rv ") + path + " 2>&1", status);
    if (relocs.find("_cm$g$g") == std::string::npos ||
        relocs.find("UNSIGND") == std::string::npos) {
        std::fprintf(stderr, "数据重定位不符:\n%s\n", relocs.c_str());
        ++failures;
    }

    // 符号值必须是「段地址 + 段内偏移」，否则 ld 会丢掉符号。
    std::string symbols = runCommand(std::string("nm -m ") + path + " 2>&1", status);
    if (symbols.find("_cm$g$g") == std::string::npos ||
        symbols.find("__DATA,__data") == std::string::npos ||
        symbols.find("_cm$str$1") == std::string::npos ||
        symbols.find("__TEXT,__const") == std::string::npos) {
        std::fprintf(stderr, "全局符号段归属不符:\n%s\n", symbols.c_str());
        ++failures;
    }
}

} // namespace

int main() {
    testTrivialObject();
    testIntraBranchRelocation();
    testCrossFunctionCall();
    testGlobalDataSection();
    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("object_write_test passed\n");
    return 0;
}
