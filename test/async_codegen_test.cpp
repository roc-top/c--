#include "../src/backend/x64/CodeGen.h"
#include "../src/backend/arm64/CodeGen.h"
#include <cassert>

int main() {
    using namespace backend;
    ir::Module module;
    module.asyncRequired = true;
    ir::Function fn;
    fn.name = "straight";
    fn.paramCount = 1;
    fn.newReg(ir::VT::Int);
    fn.newBlock(); fn.newBlock();
    // Long straight-line code: no source loops, calls, or polling instructions.
    for (int n = 0; n < 20000; ++n) {
        ir::Inst add;
        add.op = ir::Op::Add;
        add.a = add.b = add.dst = 0;
        add.asyncUnwind = 1;
        fn.blocks[0].insts.push_back(add);
    }
    ir::Inst ret; ret.op = ir::Op::Ret;
    fn.blocks[0].insts.push_back(ret);
    fn.blocks[1].insts.push_back(ret);
    module.functions.push_back(fn);
    assert(ir::verify(module).empty());
    for (auto arch : {obj::Arch::X64, obj::Arch::Arm64}) {
        obj::Target target;
        target.arch = arch;
        target.os = obj::Os::Windows;
        auto object = arch == obj::Arch::X64 ? x64::generate(module, target) : arm64::generate(module, target);
        size_t landings = 0, polls = 0, table = 0;
        for (auto& relocation : object.relocs) {
            if (relocation.symbol == "cm_async_preempt") ++landings;
            if (relocation.symbol == "cm_poll_address" || relocation.symbol == "cm_safepoint") ++polls;
        }
        for (auto& symbol : object.symbols) if (symbol.name == "cm_async_sites") table = symbol.value;
        assert(landings == 20000 && polls == 0);
        // Three relocated pointers per interval, followed by one zero sentinel.
        assert(object.data.bytes.size() - table == 20001 * 24);
    }
}
