// .eh_frame 回归：直接驱动 MCObjectBuilder，锁住 CIE/FDE 的架构规则。
//
// 这里不依赖外部工具，能在所有 CTest 平台运行。真正的链接/展开行为由
// test/eh_frame/run.py 用 _Unwind_Backtrace 与 lldb 验证。
#include "backend/MC/MCObject.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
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

using backend::MCArchitecture;
using backend::MCFunction;
using backend::MCObjectBuilder;
using backend::MCObjectFormat;
using backend::MCSection;

uint32_t readU32(const std::vector<uint8_t>& bytes, size_t at) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= uint32_t{bytes.at(at + i)} << (8 * i);
    return value;
}

uint64_t readUleb(const std::vector<uint8_t>& bytes, size_t& at) {
    uint64_t value = 0;
    unsigned shift = 0;
    while (at < bytes.size()) {
        const uint8_t byte = bytes[at++];
        value |= uint64_t{static_cast<uint64_t>(byte & 0x7f)} << shift;
        if (!(byte & 0x80)) break;
        shift += 7;
    }
    return value;
}

int64_t readSleb(const std::vector<uint8_t>& bytes, size_t& at) {
    int64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    do {
        byte = bytes.at(at++);
        value |= int64_t{byte & 0x7f} << shift;
        shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) value |= -(int64_t{1} << shift);
    return value;
}

struct Cie {
    uint8_t version = 0;
    std::string augmentation;
    uint64_t codeAlign = 0;
    int64_t dataAlign = 0;
    uint64_t returnReg = 0;
    uint8_t fdeEncoding = 0;
    std::vector<uint8_t> instructions;
};

struct Fde {
    uint64_t pcBeginRaw = 0;
    uint64_t pcRange = 0;
    uint32_t pcBeginField = 0;
    std::vector<uint8_t> instructions;
};

struct ParsedEh {
    Cie cie;
    std::vector<Fde> fdes;
    bool ok = true;
};

// 解析本仓库生成的扁平 .eh_frame（没有 terminator，CIE 在前）。
ParsedEh parseEhFrame(const std::vector<uint8_t>& bytes) {
    ParsedEh parsed;
    size_t at = 0;
    bool sawCie = false;
    while (at + 4 <= bytes.size()) {
        const size_t entryStart = at;
        const uint32_t length = readU32(bytes, at);
        at += 4;
        if (length == 0) break;
        const size_t entryEnd = at + length;
        if (entryEnd > bytes.size()) {
            parsed.ok = false;
            return parsed;
        }
        const uint32_t id = readU32(bytes, at);
        at += 4;
        if (id == 0) {
            if (sawCie) {
                parsed.ok = false;
                return parsed;
            }
            sawCie = true;
            parsed.cie.version = bytes.at(at++);
            std::string augmentation;
            while (at < entryEnd) {
                const char c = static_cast<char>(bytes[at++]);
                if (c == '\0') break;
                augmentation.push_back(c);
            }
            parsed.cie.augmentation = augmentation;
            parsed.cie.codeAlign = readUleb(bytes, at);
            parsed.cie.dataAlign = readSleb(bytes, at);
            parsed.cie.returnReg = readUleb(bytes, at);
            const uint64_t augLength = readUleb(bytes, at);
            if (augLength != 1) {
                parsed.ok = false;
                return parsed;
            }
            parsed.cie.fdeEncoding = bytes.at(at++);
            parsed.cie.instructions.assign(bytes.begin() + static_cast<long>(at),
                                           bytes.begin() + static_cast<long>(entryEnd));
        } else {
            const size_t cieStart = (entryStart + 4) - id;
            if (cieStart != 0 || !sawCie) {
                parsed.ok = false;
                return parsed;
            }
            Fde fde;
            fde.pcBeginField = static_cast<uint32_t>(at);
            fde.pcBeginRaw = readU32(bytes, at);
            at += 4;
            fde.pcRange = readU32(bytes, at);
            at += 4;
            const uint64_t augLength = readUleb(bytes, at);
            if (augLength != 0) {
                parsed.ok = false;
                return parsed;
            }
            fde.instructions.assign(bytes.begin() + static_cast<long>(at),
                                    bytes.begin() + static_cast<long>(entryEnd));
            parsed.fdes.push_back(std::move(fde));
        }
        at = entryEnd;
    }
    if (!sawCie || parsed.fdes.empty()) parsed.ok = false;
    return parsed;
}

bool startsWith(const std::vector<uint8_t>& bytes,
                const std::vector<uint8_t>& prefix) {
    return bytes.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), bytes.begin());
}

bool hasOnlyNopsAfter(const std::vector<uint8_t>& bytes, size_t used) {
    for (size_t i = used; i < bytes.size(); ++i)
        if (bytes[i] != 0) return false;
    return true;
}

MCFunction makeFunction(const std::string& name, uint32_t wordCount,
                        std::vector<uint8_t> saved) {
    MCFunction fn;
    fn.name = name;
    fn.words.assign(wordCount, 0xD503201Fu); // 只用于长度；不要求可执行语义。
    fn.ehFrameSavedRegs = std::move(saved);
    return fn;
}

const MCSection* findSection(const MCObjectBuilder& builder, const std::string& name) {
    for (const MCSection& section : builder.sections())
        if (section.name == name) return &section;
    return nullptr;
}

void checkCieCommon(const ParsedEh& eh, uint64_t codeAlign, uint64_t returnReg,
                    const std::vector<uint8_t>& initialRules) {
    CHECK(eh.ok);
    CHECK(eh.cie.version == 1);
    CHECK(eh.cie.augmentation == "zR");
    CHECK(eh.cie.codeAlign == codeAlign);
    CHECK(eh.cie.dataAlign == -8);
    CHECK(eh.cie.returnReg == returnReg);
    CHECK(eh.cie.fdeEncoding == 0x1B);
    CHECK(startsWith(eh.cie.instructions, initialRules));
    CHECK(hasOnlyNopsAfter(eh.cie.instructions, initialRules.size()));
}

void testX86MachO() {
    std::vector<MCFunction> functions{
        makeFunction("cm$f", 2, {3, 12, 13}),
        makeFunction("cm$g", 1, {}),
    };
    MCObjectBuilder builder(MCObjectFormat::MachO, MCArchitecture::X86_64);
    std::string error;
    CHECK(builder.build(functions, {}, error));
    if (!error.empty()) std::fprintf(stderr, "x86 Mach-O build 失败: %s\n", error.c_str());

    const MCSection* eh = findSection(builder, "__eh_frame");
    CHECK(eh != nullptr);
    if (!eh) return;
    CHECK(eh->segname == "__TEXT");
    CHECK(eh->relocations.empty()); // Darwin ld 路径必须是 nreloc=0 的直接 pcrel。

    const auto parsed = parseEhFrame(eh->bytes);
    checkCieCommon(parsed, 1, 16, {0x90, 0x01}); // DW_CFA_offset RIP, 1
    CHECK(parsed.fdes.size() == 2);
    if (parsed.fdes.size() == 2) {
        // f: def_cfa rbp,16; offset rbp,2; rbx,3; r12,4; r13,5。
        const std::vector<uint8_t> expected{
            0x0c, 0x06, 0x10, 0x86, 0x02, 0x83, 0x03, 0x8c, 0x04, 0x8d, 0x05};
        CHECK(parsed.fdes[0].pcRange == 8);
        CHECK(startsWith(parsed.fdes[0].instructions, expected));
        CHECK(hasOnlyNopsAfter(parsed.fdes[0].instructions, expected.size()));
        // g: 只有帧指针。
        const std::vector<uint8_t> expectedG{0x0c, 0x06, 0x10, 0x86, 0x02};
        CHECK(parsed.fdes[1].pcRange == 4);
        CHECK(startsWith(parsed.fdes[1].instructions, expectedG));
        CHECK(hasOnlyNopsAfter(parsed.fdes[1].instructions, expectedG.size()));

        // 直接写出的 pcrel 值必须指到 __text 里的函数起点。
        const uint32_t textSize = static_cast<uint32_t>(builder.sections()[0].bytes.size());
        const uint32_t ehAddr = (textSize + 7u) & ~7u;
        CHECK(static_cast<int64_t>(ehAddr + parsed.fdes[0].pcBeginField) +
                  static_cast<int64_t>(static_cast<int32_t>(parsed.fdes[0].pcBeginRaw)) == 0);
        CHECK(static_cast<int64_t>(ehAddr + parsed.fdes[1].pcBeginField) +
                  static_cast<int64_t>(static_cast<int32_t>(parsed.fdes[1].pcBeginRaw)) == 16);
    }
}

void testX86Elf() {
    std::vector<MCFunction> functions{
        makeFunction("cm$f", 2, {3, 12}),
    };
    MCObjectBuilder builder(MCObjectFormat::ELF, MCArchitecture::X86_64);
    std::string error;
    CHECK(builder.build(functions, {}, error));
    if (!error.empty()) std::fprintf(stderr, "x86 ELF build 失败: %s\n", error.c_str());

    const MCSection* eh = findSection(builder, "__eh_frame");
    CHECK(eh != nullptr);
    if (!eh) return;
    CHECK(eh->relocations.size() == 1);
    CHECK(parseEhFrame(eh->bytes).ok);
    if (eh->relocations.size() == 1) {
        const auto& reloc = eh->relocations[0];
        CHECK(reloc.symbol == "cm$f");
        CHECK(reloc.pcRelative);
        CHECK(reloc.type == 1); // SIGNED pcrel sdata4 -> ELF PC32/PREL32
        CHECK(reloc.length == 2);
        CHECK(reloc.addend == 0);
        CHECK(reloc.section == 2); // __text=1, __eh_frame=2
        const auto parsed = parseEhFrame(eh->bytes);
        CHECK(parsed.fdes.size() == 1);
        if (parsed.fdes.size() == 1) {
            CHECK(reloc.offset == parsed.fdes[0].pcBeginField);
            CHECK(parsed.fdes[0].pcBeginRaw == 0); // 留给 .rela.eh_frame 填。
        }
    }
}

void testArmMachO() {
    // 寄存器 19/20 为 GPR，40 编码 vector v8（DWARF 72）。向量槽占 16 字节。
    std::vector<MCFunction> functions{
        makeFunction("cm$arm", 2, {19, 20, 40, 21}),
        makeFunction("cm$empty", 1, {}),
    };
    MCObjectBuilder builder(MCObjectFormat::MachO, MCArchitecture::AArch64);
    std::string error;
    CHECK(builder.build(functions, {}, error));
    if (!error.empty()) std::fprintf(stderr, "arm Mach-O build 失败: %s\n", error.c_str());

    const MCSection* eh = findSection(builder, "__eh_frame");
    CHECK(eh != nullptr);
    if (!eh) return;
    CHECK(eh->relocations.empty());
    const auto parsed = parseEhFrame(eh->bytes);
    checkCieCommon(parsed, 4, 30, {0x9e, 0x01}); // DW_CFA_offset x30, 1
    CHECK(parsed.fdes.size() == 2);
    if (parsed.fdes.size() == 2) {
        // def_cfa x29,16; x29 -16; x19 -24; x20 -32;
        // v8(DWARF 72) -48（offset_extended，因为 72>63）；x21 -56。
        const std::vector<uint8_t> expected{
            0x0c, 0x1d, 0x10, 0x9d, 0x02, 0x93, 0x03, 0x94, 0x04,
            0x05, 0x48, 0x06, 0x95, 0x07};
        CHECK(parsed.fdes[0].pcRange == 8);
        CHECK(startsWith(parsed.fdes[0].instructions, expected));
        CHECK(hasOnlyNopsAfter(parsed.fdes[0].instructions, expected.size()));
        const std::vector<uint8_t> expectedEmpty{0x0c, 0x1d, 0x10, 0x9d, 0x02};
        CHECK(parsed.fdes[1].pcRange == 4);
        CHECK(startsWith(parsed.fdes[1].instructions, expectedEmpty));
        CHECK(hasOnlyNopsAfter(parsed.fdes[1].instructions, expectedEmpty.size()));
    }
}

void testArmElf() {
    std::vector<MCFunction> functions{
        makeFunction("cm$arm", 1, {19, 40}),
    };
    MCObjectBuilder builder(MCObjectFormat::ELF, MCArchitecture::AArch64);
    std::string error;
    CHECK(builder.build(functions, {}, error));
    if (!error.empty()) std::fprintf(stderr, "arm ELF build 失败: %s\n", error.c_str());

    const MCSection* eh = findSection(builder, "__eh_frame");
    CHECK(eh != nullptr);
    if (!eh) return;
    const auto parsed = parseEhFrame(eh->bytes);
    CHECK(parsed.ok);
    CHECK(eh->relocations.size() == 1);
    if (eh->relocations.size() == 1) {
        CHECK(eh->relocations[0].symbol == "cm$arm");
        CHECK(eh->relocations[0].type == 1);
        CHECK(eh->relocations[0].pcRelative);
        CHECK(parsed.fdes.size() == 1);
        if (parsed.fdes.size() == 1) {
            const std::vector<uint8_t> expected{
                0x0c, 0x1d, 0x10, 0x9d, 0x02, 0x93, 0x03,
                0x05, 0x48, 0x05}; // x19 -24, v8 -40
            CHECK(startsWith(parsed.fdes[0].instructions, expected));
            CHECK(hasOnlyNopsAfter(parsed.fdes[0].instructions, expected.size()));
        }
    }
}

void testCoffSkipsEhFrame() {
    std::vector<MCFunction> functions{makeFunction("cm$f", 2, {3})};
    MCObjectBuilder builder(MCObjectFormat::COFF, MCArchitecture::X86_64);
    std::string error;
    CHECK(builder.build(functions, {}, error));
    CHECK(findSection(builder, "__eh_frame") == nullptr);
}

void testCoffUnwind() {
    MCFunction fn;
    fn.name = "cm$coff";
    fn.frameSize = 32;
    fn.ehFrameSavedRegs = {3}; // RBX
    fn.prologueInstructions = 4;
    auto push = [](backend::MCOpcode op, std::vector<backend::MCOperand> operands) {
        backend::MCInst inst;
        inst.opcode = op;
        inst.operands = std::move(operands);
        return inst;
    };
    fn.instrs.push_back(push(backend::MCOpcode::PUSH64r,
                             {backend::MCOperand::reg(backend::X86Reg::RBP)}));
    fn.instrs.push_back(push(backend::MCOpcode::MOV64rr,
                             {backend::MCOperand::reg(backend::X86Reg::RBP),
                              backend::MCOperand::reg(backend::X86Reg::RSP)}));
    fn.instrs.push_back(push(backend::MCOpcode::SUB64ri,
                             {backend::MCOperand::reg(backend::X86Reg::RSP),
                              backend::MCOperand::imm(32)}));
    fn.instrs.push_back(push(backend::MCOpcode::MOV64mr,
                             {backend::MCOperand::memory(backend::X86Reg::RBP, -8),
                              backend::MCOperand::reg(backend::X86Reg::RBX)}));
    fn.instrs.push_back(push(backend::MCOpcode::RET, {}));

    MCObjectBuilder builder(MCObjectFormat::COFF, MCArchitecture::X86_64);
    std::string error;
    CHECK(builder.build({fn}, {}, error));
    const MCSection* xdata = findSection(builder, ".xdata");
    const MCSection* pdata = findSection(builder, ".pdata");
    CHECK(xdata != nullptr);
    CHECK(pdata != nullptr);
    if (!xdata || !pdata) return;

    // push rbp; mov rbp,rsp; sub rsp,32; mov [rbp-8],rbx; ret
    // prolog end 12, alloc at 8, RBX save offset 0x18 (RSP-relative).
    const std::vector<uint8_t> expectedXdata{
        0x01, 0x0c, 0x04, 0x00,
        0x0c, 0x34, 0x03, 0x00,
        0x08, 0x32,
        0x01, 0x50,
    };
    CHECK(xdata->bytes == expectedXdata);
    CHECK(pdata->bytes.size() == 12);
    CHECK(pdata->relocations.size() == 3);
    if (pdata->relocations.size() == 3) {
        CHECK(pdata->relocations[0].symbol == "cm$coff");
        CHECK(pdata->relocations[0].type == 3);
        CHECK(pdata->relocations[1].symbol == "cm$coff");
        CHECK(pdata->relocations[1].type == 3);
        CHECK(pdata->relocations[2].symbol == ".xdata");
        CHECK(pdata->relocations[2].type == 3);
    }
    bool foundXdataSymbol = false;
    for (const backend::MCSymbol& symbol : builder.symbols())
        if (symbol.name == ".xdata" && symbol.defined && !symbol.global)
            foundXdataSymbol = true;
    CHECK(foundXdataSymbol);
}

void testCoffArm64Unwind() {
    auto append32 = [](std::vector<uint8_t>& out, uint32_t value) {
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
    };
    auto makeArm64Function = [](const std::string& name, uint32_t words) {
        MCFunction fn;
        fn.name = name;
        fn.words.assign(words, 0xD503201Fu);
        fn.winArm64Prologue = {0x02, 0xE1, 0x81, 0xE4};
        fn.winArm64Epilogue = {0x02, 0x81, 0xE4};
        return fn;
    };

    {
        MCFunction fn = makeArm64Function("cm$armcoff", 12);
        fn.winArm64EpilogueOffsets = {16, 32};
        MCObjectBuilder builder(MCObjectFormat::COFF, MCArchitecture::AArch64);
        std::string error;
        CHECK(builder.build({fn}, {}, error));
        const MCSection* xdata = findSection(builder, ".xdata");
        const MCSection* pdata = findSection(builder, ".pdata");
        CHECK(xdata != nullptr);
        CHECK(pdata != nullptr);
        if (!xdata || !pdata) return;
        std::vector<uint8_t> expected;
        append32(expected, 0x1080000Cu); // length 48/4, 2 scopes, 2 code words
        append32(expected, 0x01000004u); // offset 16/4, code index 4
        append32(expected, 0x01000008u); // offset 32/4, code index 4
        const std::vector<uint8_t> codes{
            0x02, 0xE1, 0x81, 0xE4, 0x02, 0x81, 0xE4, 0xE3};
        expected.insert(expected.end(), codes.begin(), codes.end());
        CHECK(xdata->bytes == expected);
        CHECK(pdata->bytes.size() == 8);
        CHECK(pdata->relocations.size() == 2);
        if (pdata->relocations.size() == 2) {
            CHECK(pdata->relocations[0].symbol == "cm$armcoff");
            CHECK(pdata->relocations[0].offset == 0);
            CHECK(pdata->relocations[0].type == 1);
            CHECK(pdata->relocations[1].symbol == ".xdata");
            CHECK(pdata->relocations[1].offset == 4);
            CHECK(pdata->relocations[1].type == 1);
        }
    }

    {
        MCFunction fn = makeArm64Function("cm$armcoffext", 256);
        for (uint32_t i = 0; i < 32; ++i)
            fn.winArm64EpilogueOffsets.push_back(32u + i * 16u);
        MCObjectBuilder builder(MCObjectFormat::COFF, MCArchitecture::AArch64);
        std::string error;
        CHECK(builder.build({fn}, {}, error));
        const MCSection* xdata = findSection(builder, ".xdata");
        CHECK(xdata != nullptr);
        if (!xdata) return;
        std::vector<uint8_t> expected;
        append32(expected, 256u);      // FunctionLength 1024/4
        append32(expected, 0x00020020u); // extended code words 2, epilog count 32
        for (uint32_t i = 0; i < 32; ++i)
            append32(expected, (8u + i * 4u) | (4u << 22));
        const std::vector<uint8_t> codes{
            0x02, 0xE1, 0x81, 0xE4, 0x02, 0x81, 0xE4, 0xE3};
        expected.insert(expected.end(), codes.begin(), codes.end());
        CHECK(xdata->bytes == expected);
    }

    {
        MCFunction fn = makeArm64Function("cm$armcoffcodewords", 128);
        fn.winArm64Prologue.assign(124, 0xE3);
        fn.winArm64Prologue.push_back(0xE4);
        fn.winArm64Epilogue = {0x02, 0x81, 0xE4};
        fn.winArm64EpilogueOffsets = {16};
        MCObjectBuilder builder(MCObjectFormat::COFF, MCArchitecture::AArch64);
        std::string error;
        CHECK(builder.build({fn}, {}, error));
        const MCSection* xdata = findSection(builder, ".xdata");
        CHECK(xdata != nullptr);
        if (!xdata) return;
        std::vector<uint8_t> expected;
        append32(expected, 128u);       // FunctionLength 512/4
        append32(expected, 0x00200001u); // extended code words 32, epilog count 1
        append32(expected, 125u << 22 | 4u);
        expected.insert(expected.end(), fn.winArm64Prologue.begin(),
                        fn.winArm64Prologue.end());
        expected.insert(expected.end(), fn.winArm64Epilogue.begin(),
                        fn.winArm64Epilogue.end());
        CHECK(xdata->bytes == expected);
    }
}

} // namespace

int main() {
    testX86MachO();
    testX86Elf();
    testArmMachO();
    testArmElf();
    testCoffSkipsEhFrame();
    testCoffUnwind();
    testCoffArm64Unwind();
    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("eh_frame_test passed\n");
    return 0;
}
