// DebugInfo.cpp：调试元数据的编号分配与文本输出。
#include "DebugInfo.h"

#include "Module.h"
#include "Value.h"

#include <algorithm>

namespace cminus {
namespace ir {

namespace {

// 字面量按静态长度追加。元数据有上百万行，每行十几次追加，
// 用 std::string::operator+=(const char*) 每次都在调 strlen。
template <size_t N>
void putLit(std::string& out, const char (&v)[N]) { out.append(v, N - 1); }

// 输出到 Sink 的重载。元数据段在大模块上接近 1 GB，必须能边生成边落盘：
// 直接往打印器的 1 MB 缓冲里追加会让它一路涨到整份文本那么大。
template <size_t N>
void putLit(Sink& out, const char (&v)[N]) { out.put(v, N - 1); }

void putStr(Sink& out, const std::string& s) { out.put(s.data(), s.size()); }

void appendUIntTo(Sink& out, unsigned long long v) {
    char buf[24];
    const char* p = renderUInt(v, buf + sizeof(buf));
    out.put(p, static_cast<size_t>(buf + sizeof(buf) - p));
}

} // 结束匿名命名空间

void appendUInt(std::string& out, unsigned long long v) {
    char buf[24];
    const char* p = renderUInt(v, buf + sizeof(buf));
    out.append(p, static_cast<size_t>(buf + sizeof(buf) - p));
}

DebugInfo::DebugInfo(Module& m) {
    if (!m.debugEnabled() || m.debugFiles().empty()) return;

    enabled_ = true;
    fileCount_ = static_cast<unsigned>(m.debugFiles().size());
    // 编号必须是稠密的：LLVM 的文本解析器要求 !N 的定义连续出现。
    compileUnit_ = nextId_++;
    for (unsigned i = 0; i < fileCount_; ++i) ++nextId_;   // DIFile
    subroutineType_ = nextId_++;
    typeArray_ = nextId_++;
    dwarfVersion_ = nextId_++;
    debugVersion_ = nextId_++;
    firstSubprogram_ = nextId_;
    for (const auto& f : m.functions()) {
        if (!f->isDeclaration()) ++nextId_;
    }
    firstLocation_ = nextId_;

    // 位置表按 scope 分组建，见头文件；这里只预留 byId_（全模块共用）。
    size_t instCount = 0;
    for (const auto& f : m.functions())
        for (BasicBlock* bb : f->blocks()) instCount += bb->instructions().size();
    byId_.reserve(instCount / 4 + 16);
}

void DebugInfo::resetSlotsFor(unsigned scope) {
    curScope_ = scope;
    hasScope_ = true;
    usedInScope_ = 0;
    // 复用已有容量：同一模块里各函数的位置数通常同量级，
    // 清空比重新分配便宜（assign 还要把 20 B/slot 全写一遍）。
    if (slots_.empty()) slots_.resize(16);
    else std::fill(slots_.begin(), slots_.end(), Slot{});
}

void DebugInfo::growSlots() {
    std::vector<Slot> old;
    old.swap(slots_);
    slots_.assign(old.empty() ? 32 : old.size() * 2, Slot{});
    // 只重建当前 scope 的表；扩容次数是 O(log 该函数的位置数)。
    // 重哈希必须与查询用完全相同的键：表里所有槽都属于 curScope_，
    // 所以这里传 curScope_ 而不是 0。
    for (const Slot& s : old) {
        if (!s.id) continue;
        const size_t mask = slots_.size() - 1;
        size_t i = locHash(s.line, s.col, curScope_) & mask;
        while (slots_[i].id) i = (i + 1) & mask;
        slots_[i] = s;
    }
}

unsigned DebugInfo::locationSlow(unsigned line, unsigned col, unsigned scope) {
    if (!hasScope_ || scope != curScope_) resetSlotsFor(scope);
    const LocKey key{line, col, scope};
    const size_t mask = slots_.size() - 1;
    size_t i = locHash(line, col, scope) & mask;
    while (slots_[i].id) {
        if (slots_[i].line == line && slots_[i].col == col) return slots_[i].id;
        i = (i + 1) & mask;
    }
    // 是否扩容看「本 scope 已用槽数」，不是全局 byId_ 大小。
    // 装载上限放到 0.8：容量只能是 2 的幂，0.5 会让一张 1300 万条的表
    // 多占一倍（33M 槽 vs 16M 槽），而线性探测在 0.8 下平均只多探几步。
    if (++usedInScope_ * 10 > slots_.size() * 8) {
        growSlots();
        --usedInScope_;
        return locationSlow(line, col, scope);
    }
    const unsigned id = nextId_++;
    slots_[i].line = line;
    slots_[i].col = col;
    slots_[i].id = id;
    byId_.push_back(key);
    return id;
}

void DebugInfo::appendTo(Module& m, Sink& meta) const {
    const unsigned compileUnit = compileUnit_;
    const unsigned firstFile = firstFile_;
    const unsigned fileCount = fileCount_;
    const unsigned subroutineType = subroutineType_;
    const unsigned typeArray = typeArray_;
    const unsigned dwarfVersion = dwarfVersion_;
    const unsigned debugVersion = debugVersion_;
    const unsigned firstSubprogram = firstSubprogram_;
    const unsigned firstLocation = firstLocation_;
    const auto& files = m.debugFiles();

    putLit(meta, "!llvm.dbg.cu = !{!");
    appendUIntTo(meta, compileUnit);
    putLit(meta, "}\n");
    putLit(meta, "!llvm.module.flags = !{!");
    appendUIntTo(meta, dwarfVersion);
    putLit(meta, ", !");
    appendUIntTo(meta, debugVersion);
    putLit(meta, "}\n\n");

    // DICompileUnit：DW_LANG_C99 = 0x000c。
    putLit(meta, "!");
    appendUIntTo(meta, compileUnit);
    putLit(meta, " = distinct !DICompileUnit(language: DW_LANG_C99, file: !");
    appendUIntTo(meta, firstFile);
    putLit(meta, ", producer: \"");
    putStr(meta, escapeString(m.debugProducer()));
    putLit(meta, "\", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)\n");

    // DIFile：把路径拆成目录与文件名，与 clang -g 的形状一致。
    for (unsigned i = 0; i < fileCount; ++i) {
        const std::string& path = files[i];
        size_t slash = path.find_last_of("/\\");
        const std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        putLit(meta, "!");
        appendUIntTo(meta, firstFile + i);
        putLit(meta, " = !DIFile(filename: \"");
        putStr(meta, escapeString(name));
        putLit(meta, "\", directory: \"");
        putStr(meta, escapeString(dir));
        putLit(meta, "\")\n");
    }

    putLit(meta, "!");
    appendUIntTo(meta, subroutineType);
    putLit(meta, " = !DISubroutineType(types: !");
    appendUIntTo(meta, typeArray);
    putLit(meta, ")\n");
    putLit(meta, "!");
    appendUIntTo(meta, typeArray);
    putLit(meta, " = !{null}\n");

    putLit(meta, "!");
    appendUIntTo(meta, dwarfVersion);
    putLit(meta, " = !{i32 7, !\"Dwarf Version\", i32 4}\n");
    putLit(meta, "!");
    appendUIntTo(meta, debugVersion);
    putLit(meta, " = !{i32 2, !\"Debug Info Version\", i32 3}\n");

    // 每个定义一个 DISubprogram，按函数顺序编号（与打印时保持一致）。
    unsigned sp = firstSubprogram;
    for (const auto& f : m.functions()) {
        if (f->isDeclaration()) continue;
        const unsigned fileId = f->debugFile() ? f->debugFile() : 1;
        const unsigned line = f->debugLine() ? f->debugLine() : 1;
        putLit(meta, "!");
        appendUIntTo(meta, sp);
        putLit(meta, " = distinct !DISubprogram(name: \"");
        putStr(meta, escapeString(f->name()));
        putLit(meta, "\", scope: !");
        appendUIntTo(meta, firstFile + (fileId - 1));
        putLit(meta, ", file: !");
        appendUIntTo(meta, firstFile + (fileId - 1));
        putLit(meta, ", line: ");
        appendUIntTo(meta, line);
        // type 必须给：LLVM 生成 DWARF 时假定 DISubprogram 有子程序类型，
        // 缺了 `clang -g` 会段错误（不是 verifier 能查出来的问题）。
        putLit(meta, ", type: !");
        appendUIntTo(meta, subroutineType);
        // 不输出 scopeLine：省略等价于 0，DWARF 仍能生成。
        putLit(meta, ", unit: !");
        appendUIntTo(meta, compileUnit);
        putLit(meta, ", spFlags: DISPFlagDefinition)\n");
        ++sp;
    }

    // byId 就是编号顺序，直接遍历：产物稳定，且不需要排序。
    unsigned locId = firstLocation;
    for (const LocKey& key : byId_) {
        putLit(meta, "!");
        appendUIntTo(meta, locId++);
        putLit(meta, " = !DILocation(line: ");
        appendUIntTo(meta, key.line);
        putLit(meta, ", column: ");
        appendUIntTo(meta, key.col);
        putLit(meta, ", scope: !");
        appendUIntTo(meta, key.scope);
        putLit(meta, ")\n");
    }
}


} // 结束命名空间 ir
} // 结束命名空间 cminus
