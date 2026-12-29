// Lexer.cpp：词法分析器实现
#include "Lexer.h"
#include "Token.h"
#include "Unicode.h"
#include "../exception/LexerException.h"
#include <fstream>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <sys/stat.h>

#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

// 源文件的硬上限。词法器用 int 记字节偏移与列号，超过 2 GiB 会溢出。
constexpr std::size_t kMaxSourceBytes = 1u << 30;   // 1 GiB

// 全部源文件登记在这里。节点只留一个文件编号和字节偏移，不再各存一枚文本指针。
// 编号 0 留给不在源码里的拼写（转义后的字符串、编译器造出来的名字）。
namespace {
struct FileSlot {
    const char* data = nullptr;
    uint32_t size = 0;
    Lexer* lexer = nullptr;
};
std::vector<FileSlot> files(1);

struct ExtSpell {
    const char* p = "";
    uint32_t n = 0;
    uint16_t kind = 0;
};
std::vector<ExtSpell> exts;

// 正在解析的词法器栈。定位记号时先用栈顶命中，避免扫描全部源文件。
std::vector<Lexer*> boundLexers;

// 指针关系比较走无符号整数，跨分配块的 < 比较是未定义行为。
inline bool within(const char* p, const char* begin, const char* end) {
    const auto v = reinterpret_cast<std::uintptr_t>(p);
    return v >= reinterpret_cast<std::uintptr_t>(begin) && v <= reinterpret_cast<std::uintptr_t>(end);
}

// text 落在当前词法器的源码里时直接返回它。
Lexer* fastOwner(const char* text) {
    if (!text || boundLexers.empty()) return nullptr;
    Lexer* lx = boundLexers.back();
    if (!lx || lx->source.empty()) return nullptr;
    const char* begin = lx->source.data();
    return within(text, begin, begin + lx->source.size()) ? lx : nullptr;
}

uint8_t packMap[512];
TokEnum unpackMap[256];
uint8_t lenMap[256];
uint8_t nextPack = 1;
bool packReady = false;

void addTok(TokEnum kind, uint8_t len) {
    unsigned v = static_cast<unsigned>(kind);
    if (v >= 512 || nextPack >= 255) return;
    packMap[v] = nextPack;
    unpackMap[nextPack] = kind;
    lenMap[nextPack] = len;
    ++nextPack;
}

void initPack() {
    if (packReady) return;
    packReady = true;
    for (unsigned i = 0; i < 512; ++i) packMap[i] = 0;
    for (unsigned i = 0; i < 256; ++i) {
        unpackMap[i] = TokEnum::RESERVED;
        lenMap[i] = 0;
    }
    addTok(TokEnum::RESERVED, 0);
    addTok(TokEnum::L_PAREN, 1); addTok(TokEnum::R_PAREN, 1);
    addTok(TokEnum::L_BRACKET, 1); addTok(TokEnum::R_BRACKET, 1);
    addTok(TokEnum::L_CURLY, 1); addTok(TokEnum::R_CURLY, 1);
    addTok(TokEnum::LT, 1); addTok(TokEnum::SH_L, 2); addTok(TokEnum::LE, 2); addTok(TokEnum::SHL_ASS, 3);
    addTok(TokEnum::GT, 1); addTok(TokEnum::SH_R, 2); addTok(TokEnum::GE, 2); addTok(TokEnum::SHR_ASS, 3);
    addTok(TokEnum::ASSIGN, 1); addTok(TokEnum::EQ, 2); addTok(TokEnum::GOSE_TO, 2);
    addTok(TokEnum::ADD, 1); addTok(TokEnum::ADD_ADD, 2); addTok(TokEnum::ADD_ASS, 2);
    addTok(TokEnum::MIN, 1); addTok(TokEnum::MIN_MIN, 2); addTok(TokEnum::MIN_ASS, 2); addTok(TokEnum::FIND, 2);
    addTok(TokEnum::MUL, 1); addTok(TokEnum::DIV, 1); addTok(TokEnum::MOD, 1);
    addTok(TokEnum::MUL_ASS, 2); addTok(TokEnum::DIV_ASS, 2); addTok(TokEnum::MOD_ASS, 2);
    addTok(TokEnum::AND, 1); addTok(TokEnum::OR, 1); addTok(TokEnum::XOR, 1);
    addTok(TokEnum::AND_ASS, 2); addTok(TokEnum::OR_ASS, 2); addTok(TokEnum::XOR_ASS, 2);
    addTok(TokEnum::NOT, 1); addTok(TokEnum::NOT_EQ, 2);
    addTok(TokEnum::TILDE, 1); addTok(TokEnum::TILDE_ASS, 2);
    addTok(TokEnum::AT, 1);
    addTok(TokEnum::DOT_DOT, 2); addTok(TokEnum::DOT, 1); addTok(TokEnum::DOT_DOT_DOT, 3);
    addTok(TokEnum::COLON, 1); addTok(TokEnum::FIND_STATIC, 2);
    addTok(TokEnum::COMMA, 1); addTok(TokEnum::SEMICOLON, 1); addTok(TokEnum::QUESTION, 1);
    addTok(TokEnum::AND_AND, 2); addTok(TokEnum::OR_OR, 2); addTok(TokEnum::BACK_SLASH, 1);
    addTok(TokEnum::IS, 2); addTok(TokEnum::NULL_VALUE, 4); addTok(TokEnum::IDENTIFIER, 0);
    addTok(TokEnum::type_char, 4); addTok(TokEnum::type_var, 3); addTok(TokEnum::type_wchar, 5);
    addTok(TokEnum::type_bool, 4); addTok(TokEnum::type_void, 4);
    addTok(TokEnum::type_int8, 4); addTok(TokEnum::type_uint8, 5);
    addTok(TokEnum::type_int16, 5); addTok(TokEnum::type_uint16, 6);
    addTok(TokEnum::type_int, 3); addTok(TokEnum::type_uint, 4);
    addTok(TokEnum::type_int64, 5); addTok(TokEnum::type_uint64, 6);
    addTok(TokEnum::type_float, 5); addTok(TokEnum::type_double, 6);
    addTok(TokEnum::type_cptr, 4); addTok(TokEnum::type_string, 6); addTok(TokEnum::type_end, 0);
    addTok(TokEnum::type_fn, 0);
    addTok(TokEnum::KEYWORDS_START, 0);
    addTok(TokEnum::MODULE, 6); addTok(TokEnum::IMPORT, 6); addTok(TokEnum::FROM, 4); addTok(TokEnum::AS, 2);
    addTok(TokEnum::ENUM, 4); addTok(TokEnum::NEW, 3); addTok(TokEnum::CLASS, 5);
    addTok(TokEnum::PUBLIC, 6); addTok(TokEnum::PRIVATE, 7); addTok(TokEnum::PROTECTED, 9);
    addTok(TokEnum::STATIC, 6); addTok(TokEnum::CONST, 5); addTok(TokEnum::THIS, 4); addTok(TokEnum::EXTERN, 6);
    addTok(TokEnum::RETURN, 6); addTok(TokEnum::IF, 2); addTok(TokEnum::ELSE, 4);
    addTok(TokEnum::FOR, 3); addTok(TokEnum::DO, 2); addTok(TokEnum::WHILE, 5);
    addTok(TokEnum::SWITCH, 6); addTok(TokEnum::CASE, 4); addTok(TokEnum::DEFAULT, 7);
    addTok(TokEnum::CONTINUE, 8); addTok(TokEnum::BREAK, 5);
    addTok(TokEnum::TRY, 3); addTok(TokEnum::CATCH, 5); addTok(TokEnum::THROW, 5); addTok(TokEnum::DEFER, 5);
    addTok(TokEnum::GO, 2); addTok(TokEnum::AWAIT, 5); addTok(TokEnum::ATOMIC, 6);
    addTok(TokEnum::WHEN, 4);
    addTok(TokEnum::KEYWORDS_END, 0); addTok(TokEnum::NOTES, 0);
    addTok(TokEnum::CHAR, 0); addTok(TokEnum::WCHAR, 0);
    addTok(TokEnum::NUM_DECIMAL, 0); addTok(TokEnum::NUM_BINARY, 0);
    addTok(TokEnum::NUM_OCTAL, 0); addTok(TokEnum::NUM_HEX, 0); addTok(TokEnum::NUM_DOUBLE, 0);
    addTok(TokEnum::STR_STRING, 0);
    addTok(TokEnum::STR_INTERP_PART, 0); addTok(TokEnum::INTERP_OPEN, 2); addTok(TokEnum::INTERP_CLOSE, 1);
    addTok(TokEnum::ARRAY, 0); addTok(TokEnum::NUM_END, 0);
    // unpackMap/lenMap 只有 256 格；超出时 addTok 会静默丢弃种类，这里直接失败。
    if (nextPack >= 255) throw std::runtime_error("记号种类超过打包表容量 255");
}

uint8_t registerFile(Lexer* lx) {
    for (size_t i = 1; i < files.size(); ++i) {
        if (!files[i].lexer) {
            files[i].data = lx->source.data();
            files[i].size = static_cast<uint32_t>(lx->source.size());
            files[i].lexer = lx;
            return static_cast<uint8_t>(i);
        }
    }
    if (files.size() >= 256) {
        // fileId 是 uint8_t（At/Loc 里每个语法节点都要存它，加宽会让所有节点变大），
        // 所以整个编译单元最多容纳 255 个源文件。槽位虽然会在 Lexer 析构时回收，
        // 但 Parser 与 Lexer 都归 Helper::pkg 持有到编译结束，实际约束就是「总文件数」。
        throw std::runtime_error(
            "一个编译单元最多包含 255 个源文件（当前已超出）。\n"
            "  原因: 源文件编号用 1 字节保存，这是语法节点体积与内存占用的取舍。\n"
            "  处理: 用 c-- build 按目标拆分，或把强内聚的模块合并成一个文件。");
    }
    FileSlot slot;
    slot.data = lx->source.data();
    slot.size = static_cast<uint32_t>(lx->source.size());
    slot.lexer = lx;
    files.push_back(slot);
    return static_cast<uint8_t>(files.size() - 1);
}

void unregisterFile(Lexer* lx) {
    if (!lx || !lx->fileId || lx->fileId >= files.size()) return;
    if (files[lx->fileId].lexer == lx) {
        files[lx->fileId].data = nullptr;
        files[lx->fileId].size = 0;
        files[lx->fileId].lexer = nullptr;
    }
}
}

uint8_t packTok(TokEnum kind) {
    initPack();
    unsigned v = static_cast<unsigned>(kind);
    return v < 512 ? packMap[v] : 0;
}
TokEnum unpackTok(uint8_t packed) {
    initPack();
    return unpackMap[packed];
}
uint8_t fixedLen(uint8_t packed) {
    initPack();
    return lenMap[packed];
}

At locateToken(const Token* t) {
    At a;
    if (!t) return a;
    a.tok = packTok(t->tokenType);
    a.len = t->length;
    if (t->text) {
        if (Lexer* lx = fastOwner(t->text)) {
            a.file = lx->fileId;
            a.off = static_cast<uint32_t>(t->text - lx->source.data());
            return a;
        }
        for (size_t i = 1; i < files.size(); ++i) {
            const char* b = files[i].data;
            if (!b || !files[i].lexer) continue;
            const char* e = b + files[i].size;
            if (within(t->text, b, e)) {
                a.file = static_cast<uint8_t>(i);
                a.off = static_cast<uint32_t>(t->text - b);
                return a;
            }
        }
    }
    ExtSpell ext;
    ext.p = t->text ? t->text : "";
    ext.n = t->length;
    ext.kind = static_cast<uint16_t>(t->tokenType);
    a.file = 0;
    a.off = static_cast<uint32_t>(exts.size());
    exts.push_back(ext);
    return a;
}

Loc locFrom(uint8_t file, uint8_t packed, uint32_t off, uint32_t len) {
    if (!packed && !file) return {};
    if (!file) {
        if (off >= exts.size()) return {};
        const ExtSpell& e = exts[off];
        return Loc{e.p, e.n, e.kind};
    }
    if (file >= files.size() || !files[file].data) return {};
    return Loc{files[file].data + off, len, static_cast<uint16_t>(unpackTok(packed))};
}

Lexer* lexerOwning(const char* text) {
    if (!text) return nullptr;
    if (Lexer* lx = fastOwner(text)) return lx;
    for (size_t i = 1; i < files.size(); ++i) {
        const char* b = files[i].data;
        if (!b || !files[i].lexer) continue;
        const char* e = b + files[i].size;
        if (within(text, b, e)) return files[i].lexer;
    }
    return nullptr;
}

namespace {

// 所有源文件路径在这里统一成绝对规范路径。入口来自命令行（可能是相对路径），
// 导入模块来自项目解析（通常已是绝对路径）；不统一会让调试信息里的 DIFile
// 一半相对一半绝对，换工作目录后定位工具就找不到文件。
std::string canonicalPath(std::string path) {
#ifndef _WIN32
    char* resolved = ::realpath(path.c_str(), nullptr);
    if (resolved) {
        std::string result(resolved);
        std::free(resolved);
        return result;
    }
#endif
    return path;
}

} // 结束匿名命名空间

Lexer::Lexer(std::string path) {
    // 目录能被 ifstream 打开，读取却直接失败，结果是「空源码」静默通过检查。
    // 在入口处明确拒绝，而不是让它在后面变成「缺少 main」或一条空诊断。
    struct stat info;
    if (stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
        throw std::runtime_error("源文件是目录而不是文件: " + path);
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("无法打开源文件: " + path);
    }
    ifs.seekg(0, std::ios::end);
    const auto size = ifs.tellg();
    if (size > 0) {
        ifs.seekg(0, std::ios::beg);
        source.resize(static_cast<size_t>(size));
        ifs.read(&source[0], size);
        source.resize(static_cast<size_t>(ifs.gcount()));
    } else if (size < 0) {
        // 管道、/dev/stdin 等不可 seek 的输入：tellg 返回 -1。
        // 顺序读到结尾，否则会得到一个空源码并「成功」通过检查。
        source.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    ifs.close();
    if (source.size() > kMaxSourceBytes) {
        throw std::runtime_error("源文件超过 " + std::to_string(kMaxSourceBytes) + " 字节: " + path);
    }
    filePath = canonicalPath(std::move(path));
    registerFileAndInit();
}

Lexer::Lexer(std::string src, std::string path) {
    source = std::move(src);
    if (source.size() > kMaxSourceBytes) {
        throw std::runtime_error("源文件超过 " + std::to_string(kMaxSourceBytes) + " 字节: " + path);
    }
    filePath = canonicalPath(std::move(path));
    registerFileAndInit();
}

// 登记源文件并取第一个记号。构造期间抛异常时析构函数不会运行，
// 所以必须就地注销：否则文件表里留着指向已释放对象的槽位，之后做记号定位
// 会把它当成有效源文件（use-after-free），槽位本身也永久泄漏。
void Lexer::registerFileAndInit() {
    fileId = registerFile(this);
    try {
        init();
    } catch (...) {
        unregisterFile(this);
        fileId = 0;
        throw;
    }
}

const char* Lexer::keep(const char* s, size_t n) {
    if (chunks.empty() || chunks.back().used + n + 1 > chunks.back().cap) {
        Chunk chunk;
        chunk.cap = std::max(n + 1, size_t(1 << 16));
        chunk.data.reset(new char[chunk.cap]);
        chunks.push_back(std::move(chunk));
    }
    char* p = chunks.back().data.get() + chunks.back().used;
    if (n && s) std::memcpy(p, s, n);
    p[n] = 0;
    chunks.back().used += n + 1;
    return p;
}

const char* Lexer::keep(const std::string& text) {
    return keep(text.data(), text.size());
}

Token* Lexer::addRaw(uint32_t begin, uint32_t len, TokEnum kind) {
    slot = Token();
    slot.text = source.data() + begin;
    slot.length = len;
    slot.tokenType = kind;
    return &slot;
}

Token* Lexer::add(int begin, int row, int col, TokEnum type, std::string text) {
    (void)row;
    (void)col;
    const auto start = static_cast<uint32_t>(begin < 0 ? 0 : begin);
    if (start <= source.size() && start + text.size() <= source.size() &&
        (text.empty() || std::memcmp(source.data() + start, text.data(), text.size()) == 0)) {
        return addRaw(start, static_cast<uint32_t>(text.size()), type);
    }
    const char* p = keep(text);
    slot = Token(p, static_cast<uint32_t>(text.size()), type);
    return &slot;
}

bool Lexer::owns(const Token* t) const {
    if (!t || !t->text || source.empty()) return false;
    const char* begin = source.data();
    const char* end = begin + source.size();
    return within(t->text, begin, end);
}

uint32_t Lexer::offsetOf(const Token* t) const {
    return owns(t) ? static_cast<uint32_t>(t->text - source.data()) : 0;
}

void Lexer::positionOf(const char* text, int& line, int& column) const {
    if (!text || source.empty()) {
        line = column = 0;
        return;
    }
    const char* begin = source.data();
    const char* end = begin + source.size();
    if (!within(text, begin, end)) {
        line = column = 0;
        return;
    }
    positionByOffset(static_cast<uint32_t>(text - begin), line, column);
}

void Lexer::position(const Token* t, int& line, int& column) const {
    if (!owns(t)) {
        line = 0;
        column = 0;
        return;
    }
    positionByOffset(offsetOf(t), line, column);
}

// 从行首到 off 之间的显示列数（1 起）。
// 不能直接用字节差：中文一个字符占 3 字节，`int 变量` 这种行上插入符
// 会偏出去两三倍，报错位置看起来是错的。这里按 UTF-8 码点数：
// 一个多字节字符算一列（不做东亚宽字符的「双宽」换算，那需要在终端里
// 逐一测量，代价与收益不成比例）。
int Lexer::displayColumn(uint32_t lineStart, uint32_t off) const {
    if (off <= lineStart) return 1;
    const uint32_t end = std::min<uint32_t>(off, static_cast<uint32_t>(source.size()));
    if (end <= lineStart) return 1;

    // 增量扫描：把「扫到哪儿了、已数了几列」记下来，下次从上次的位置继续数。
    //
    // 两个方向都要增量。生成调试信息时位置**并不**严格单调 —— 赋值表达式
    // 先降级右操作数再降级左操作数，位置会来回跳几十字节。若只在前进时
    // 增量、回退时重置到行首重扫，压缩成一行的大文件就会退化成
    // O(行长的平方)：3 万条语句的单行文件实测 8.4 s。
    // 现在前进按字节加、回退按字节减，两个方向都是 O(移动距离)。
    if (colScanLine_ != lineStart) {
        // 只有换行才需要回到行首重新数。
        colScanLine_ = lineStart;
        colScanOff_ = lineStart;
        colScanCount_ = 1;
    }
    uint32_t i = colScanOff_;
    int col = colScanCount_;
    if (i < end) {
        for (; i < end; ++i) {
            // UTF-8 续字节（10xxxxxx）不算新的一列。
            if ((static_cast<unsigned char>(source[i]) & 0xC0) != 0x80) ++col;
        }
    } else {
        while (i > end) {
            --i;
            // 撤销某个字符的首字节，列数减一（续字节不占列）。
            if ((static_cast<unsigned char>(source[i]) & 0xC0) != 0x80) --col;
        }
    }
    colScanOff_ = i;
    colScanCount_ = col;
    return col;
}

void Lexer::positionByOffset(uint32_t off, int& line, int& column) const {
    if (!lined) {
        lined = true;
        lines.clear();
        lines.push_back(0);
        const uint32_t n = static_cast<uint32_t>(source.size());
        for (uint32_t i = 0; i < n; ++i) {
            if (source[i] == '\n') lines.push_back(i + 1);
            else if (source[i] == '\r') {
                if (i + 1 < n && source[i + 1] == '\n') ++i;
                lines.push_back(i + 1);
            }
        }
        if (lines.empty()) lines.push_back(0);
    }
    // 行定位。两条路径：
    //   前进（最常见）：从上次的行号向后线性扫最多 64 行。生成调试信息时
    //     绝大多数查询落在同一行或紧接着几行，这一步几乎总是一次比较；
    //   回退或跨度超过 64 行：二分查找并更新缓存。
    // 行内列号由 displayColumn 负责，它与这里是两个独立的增量：
    // 行没变时 displayColumn 双向增量，行变了才从行首重新数。
    const size_t total = lines.size();
    size_t idx = lastLine_ < total ? lastLine_ : 0;
    if (lines[idx] <= off) {
        // 向前找，命中就把位置记下来。
        size_t i = idx;
        const size_t limit = std::min(total - 1, i + 64);
        while (i < limit && lines[i + 1] <= off) ++i;
        if (i < limit || i + 1 >= total || lines[i + 1] > off) {
            lastLine_ = i;
            line = static_cast<int>(i) + 1;
            column = displayColumn(lines[i], off);
            return;
        }
    }
    // 回退或跨度太大：二分查找，并更新缓存。
    auto it = std::upper_bound(lines.begin(), lines.end(), off);
    const size_t lineIndex = it == lines.begin() ? 0 : static_cast<size_t>((it - lines.begin()) - 1);
    lastLine_ = lineIndex;
    line = static_cast<int>(lineIndex) + 1;
    column = displayColumn(lines[lineIndex], off);
}

void Lexer::init() {
    try {
        skipBom();
        pos = 0;
        marks = 0;
        buf.clear();
        templates_.clear();
        exprs_.clear();
        resumeInterpText_ = false;
        pendingInterpOpen_ = false;
        next();
        slot.skip = 1;
        buf.push_back(slot);
        pos = 0;
        token = &buf[0];
    } catch (...) {
        freeTokens();
        throw;
    }
}

Token* Lexer::pull() {
    if (pos + 1 < buf.size()) {
        ++pos;
        token = &buf[pos];
        return token;
    }
    if (!buf.empty() && buf[pos].tokenType == TokEnum::RESERVED) {
        token = &buf[pos];
        return token;
    }
    next();
    slot.skip = 1;
    buf.push_back(slot);
    pos = buf.size() - 1;
    token = &buf[pos];
    return token;
}

Token* Lexer::look(int n) {
    if (n <= 0) return at();
    while (static_cast<int>(buf.size()) <= static_cast<int>(pos) + n) {
        if (!buf.empty() && buf.back().tokenType == TokEnum::RESERVED) break;
        next();
        slot.skip = 1;
        buf.push_back(slot);
    }
    const size_t i = pos + static_cast<size_t>(n);
    if (i >= buf.size()) return &buf.back();
    return &buf[i];
}

Token* Lexer::at() {
    token = buf.empty() ? nullptr : &buf[pos];
    return token;
}

Token* Lexer::pin(const Token& t) {
    if (t.skip == 0) return const_cast<Token*>(&t);
    pinned.push_back(t);
    pinned.back().skip = 0;
    return &pinned.back();
}

void Lexer::release() {
    // 提交后只把 token 指回当前位置，**不做擦除**。
    //
    // 以前这里直接 erase 掉已提交的前缀，于是任何在嵌套解析之前拿到的
    // Token*（`Token* kw = consume(IF)` 这类写法）都会在嵌套语句提交后悬垂，
    // 随后的 Node::take(kw) 读到已释放的 deque 槽位（ASan container-overflow）。
    // 语法节点本身只存 At，不需要这些指针长期有效，但它们必须在**一个顶层声明
    // 之内**始终有效。真正回收改由 compact() 在顶层声明结束时执行。
    token = buf.empty() ? nullptr : &buf[pos];
}

void Lexer::compact() {
    // 只在没有任何外部 Token* 可能存活时调用：Parser 在每条顶层声明完成后调用。
    // mark 期间（回溯重解析）不能动 buf。
    if (marks || pos == 0 || buf.empty()) return;
    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(pos));
    ++epoch_;
    pos = 0;
    token = buf.empty() ? nullptr : &buf[0];
}

#ifndef NDEBUG
// 判断 t 是否仍指向 buf 里的有效元素。
// buf 是 deque，元素地址不保证连续，只能线性比较（仅在调试构建、仅在
// Parser 显式调用处执行，错误路径上才有开销）。
bool Lexer::debugLookDangling(const Token* t) const {
    if (!t) return true;
    for (const Token& x : buf) {
        if (&x == t) return true;
    }
    for (const Token& x : pinned) {
        if (&x == t) return true;
    }
    return false;
}
#endif

void Lexer::mark() { ++marks; }
void Lexer::unmark() { if (marks) --marks; }

void Lexer::dropLook(int from, int count) {
    if (from < 0 || count <= 0) return;
    const size_t begin = pos + static_cast<size_t>(from);
    if (begin >= buf.size()) return;
    size_t end = begin + static_cast<size_t>(count);
    if (end > buf.size()) end = buf.size();
    buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(begin), buf.begin() + static_cast<std::ptrdiff_t>(end));
    // 同 release()：erase 会让 buf 里所有 Token* 失效，调用方必须重新取。
    ++epoch_;
    // 擦除区间可能覆盖 pos 本身（from == 0 时），此时 pos 已经越界。
    // std::deque::operator[] 不做边界检查，必须先收回到合法范围。
    if (buf.empty()) {
        pos = 0;
        token = nullptr;
        return;
    }
    if (pos >= buf.size()) pos = buf.size() - 1;
    token = &buf[pos];
}

void Lexer::seek(size_t p) {
    if (p >= buf.size()) p = buf.empty() ? 0 : buf.size() - 1;
    pos = p;
    token = buf.empty() ? nullptr : &buf[pos];
}

void bindLexer(Lexer* lexer) {
    boundLexers.push_back(lexer);
}

void unbindLexer() {
    if (!boundLexers.empty()) boundLexers.pop_back();
}

void Lexer::skipBom() {
    if (source.size() >= 3 &&
        at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) {
        index = 3;
    } else {
        index = 0;
    }
    row = 1;
    col = 1;
}

void Lexer::freeTokens() {
    buf.clear();
    pinned.clear();
    token = nullptr;
    pos = 0;
}

Lexer::~Lexer() {
    unregisterFile(this);
    freeTokens();
}

bool Lexer::eof() const {
    return index >= static_cast<int>(source.length());
}

unsigned char Lexer::at(int i) const {
    // 越界返回 0：调用方都在 eof() 之后才读，这里只做兜底，避免未定义行为。
    if (i < 0 || static_cast<std::size_t>(i) >= source.size()) return 0;
    return static_cast<unsigned char>(source[i]);
}

// 前进一个字节。列号按 **UTF-8 码点** 计：续字节（10xxxxxx）不占新列。
//
// 以前无条件 col++，于是「中文」占 3 列而不是 1 列，而 Lexer::positionOf
// 算出来的列是按码点的 —— 词法错误（唯一消费 Lexer 的 col 的地方）与
// 语法/语义错误的列号因此不一致，插入符会偏出去两三倍。
// 放在这里统一判断，不用改二十多个调用点。
void Lexer::advanceByte() {
    const size_t n = source.size();
    const bool continuation = index >= 0 && static_cast<size_t>(index) < n &&
                              (static_cast<unsigned char>(source[index]) & 0xC0) == 0x80;
    index++;
    if (!continuation) col++;
}

Utf8Char Lexer::consumeUtf8() {
    Utf8Char ch = decodeUtf8(source, index);
    if (ch.size <= 0) {
        throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
    }
    index += ch.size;
    col += 1;   // 一个码点一列（不按字节数加）
    return ch;
}

Token* Lexer::next() {
    if (pendingInterpOpen_) {
        return emitInterpOpen();
    }
    if (resumeInterpText_) {
        resumeInterpText_ = false;
        return lexInterpText();
    }
    while (!eof()) {
        switch (source[index]) {
            case ' ':
            case '\t':
            case '\f':
            case '\v': {
                advanceByte();
                break;
            }
            case '\n': {
                row++;
                col = 1;
                index++;
                break;
            }
            case '\r': {
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                    index++;
                }
                row++;
                col = 1;
                index++;
                break;
            }
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9': {
                return lexDigit();
            }
            case '(': {
                return add(index++, row, col++, TokEnum::L_PAREN, "(");
            }
            case ')': {
                return add(index++, row, col++, TokEnum::R_PAREN, ")");
            }
            case '[': {
                return add(index++, row, col++, TokEnum::L_BRACKET, "[");
            }
            case ']': {
                return add(index++, row, col++, TokEnum::R_BRACKET, "]");
            }
            case '{': {
                Token* t = add(index++, row, col++, TokEnum::L_CURLY, "{");
                if (!exprs_.empty()) {
                    exprs_.back().braceDepth++;
                }
                return t;
            }
            case '}': {
                if (!exprs_.empty() && exprs_.back().braceDepth == 0) {
                    Token* t = add(index++, row, col++, TokEnum::INTERP_CLOSE, "}");
                    exprs_.pop_back();
                    resumeInterpText_ = true;
                    return t;
                }
                Token* t = add(index++, row, col++, TokEnum::R_CURLY, "}");
                if (!exprs_.empty()) {
                    exprs_.back().braceDepth--;
                }
                return t;
            }
            case '~': {
                Token* t = add(index++, row, col++, TokEnum::TILDE, "~");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::TILDE_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '@': {
                return add(index++, row, col++, TokEnum::AT, "@");
            }
            case '.': {
                Token* t = add(index++, row, col++, TokEnum::DOT, ".");
                if (!eof() && source[index] == '.') {
                    t->tokenType = TokEnum::DOT_DOT;
                    t->length = 2;
                    int i = index + 1;
                    if (i < static_cast<int>(source.length()) && source[i] == '.') {
                        t->tokenType = TokEnum::DOT_DOT_DOT;
                        t->length = 3;
                        index += 2;
                        col += 2;
                        return t;
                    }
                    index++; col++;
                }
                return t;
            }
            case ',': {
                return add(index++, row, col++, TokEnum::COMMA, ",");
            }
            case ';': {
                return add(index++, row, col++, TokEnum::SEMICOLON, ";");
            }
            case '?': {
                return add(index++, row, col++, TokEnum::QUESTION, "?");
            }
            case '\\': {
                return add(index++, row, col++, TokEnum::BACK_SLASH, "\\");
            }
            case '<': { // < << <= <<=
                Token* t = add(index++, row, col++, TokEnum::LT, "<");
                if (!eof() && source[index] == '<') {
                    t->tokenType = TokEnum::SH_L;
                    t->length = 2;
                    index++;
                    col++;
                    if (!eof() && source[index] == '=') {
                        t->tokenType = TokEnum::SHL_ASS;
                        t->length = 3;
                        index++;
                        col++;
                    }
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::LE;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '>': { // > >> >= >>=
                Token* t = add(index++, row, col++, TokEnum::GT, ">");
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::SH_R;
                    t->length = 2;
                    index++;
                    col++;
                    if (!eof() && source[index] == '=') {
                        t->tokenType = TokEnum::SHR_ASS;
                        t->length = 3;
                        index++;
                        col++;
                    }
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::GE;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '=': { // = == =>
                Token* t = add(index++, row, col++, TokEnum::ASSIGN, "=");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::EQ;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::GOSE_TO;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '+': { // + ++ +=
                Token* t = add(index++, row, col++, TokEnum::ADD, "+");
                if (!eof() && source[index] == '+') {
                    t->tokenType = TokEnum::ADD_ADD;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::ADD_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '-': { // - -- -= ->
                Token* t = add(index++, row, col++, TokEnum::MIN, "-");
                if (!eof() && source[index] == '-') {
                    t->tokenType = TokEnum::MIN_MIN;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MIN_ASS;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::FIND;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '*': { // * *=
                Token* t = add(index++, row, col++, TokEnum::MUL, "*");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MUL_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '/': { // / /=  //  /*
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '/') {
                    skipLineComment();
                    break;
                }
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '*') {
                    skipBlockComment();
                    break;
                }
                Token* t = add(index++, row, col++, TokEnum::DIV, "/");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::DIV_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '%': { // % %=
                Token* t = add(index++, row, col++, TokEnum::MOD, "%");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MOD_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '&': { // & &= &&
                Token* t = add(index++, row, col++, TokEnum::AND, "&");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::AND_ASS;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '&') {
                    t->tokenType = TokEnum::AND_AND;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '|': { // | |= ||
                Token* t = add(index++, row, col++, TokEnum::OR, "|");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::OR_ASS;
                    t->length = 2;
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '|') {
                    t->tokenType = TokEnum::OR_OR;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '^': { // ^ ^=
                Token* t = add(index++, row, col++, TokEnum::XOR, "^");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::XOR_ASS;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '!': { // ! !=
                Token* t = add(index++, row, col++, TokEnum::NOT, "!");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::NOT_EQ;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case ':': { // : ::
                Token* t = add(index++, row, col++, TokEnum::COLON, ":");
                if (!eof() && source[index] == ':') {
                    t->tokenType = TokEnum::FIND_STATIC;
                    t->length = 2;
                    index++;
                    col++;
                }
                return t;
            }
            case '\'': {
                return lexCharacterLiteral();
            }
            case '"': {
                return lexStringLiteral();
            }
            case '`': {
                return beginInterpString();
            }
            default: {
                return lexIdentifier();
            }
        }
    }
    if (!templates_.empty() || !exprs_.empty()) {
        int startIndex = index;
        int startRow = row;
        int startCol = col;
        if (!exprs_.empty()) {
            startIndex = exprs_.back().startIndex;
            startRow = exprs_.back().startRow;
            startCol = exprs_.back().startCol;
        } else {
            startIndex = templates_.back().startIndex;
            startRow = templates_.back().startRow;
            startCol = templates_.back().startCol;
        }
        throw LexerException(startIndex, startRow, startCol, source, filePath,
                             exprs_.empty() ? "插值字符串未正确关闭" : "插值表达式未正确关闭");
    }
    return add(index, row, col, TokEnum::RESERVED, "");
}

void Lexer::skipLineComment() {
    index += 2;
    col += 2;
    while (!eof() && source[index] != '\r' && source[index] != '\n') {
        advanceByte();
    }
}

void Lexer::skipBlockComment() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    index += 2;
    col += 2;
    while (index + 1 < static_cast<int>(source.length()) &&
           !(source[index] == '*' && source[index + 1] == '/')) {
        if (source[index] == '\n') {
            row++;
            col = 1;
            index++;
            continue;
        }
        if (source[index] == '\r') {
            if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                index++;
            }
            row++;
            col = 1;
            index++;
            continue;
        }
        advanceByte();
    }
    if (index + 1 >= static_cast<int>(source.length()) ||
        source[index] != '*' || source[index + 1] != '/') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未闭合的块注释");
    }
    index += 2;
    col += 2;
}

Token* Lexer::lexStringLiteral() {
    std::string value;
    value.reserve(128);
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    advanceByte(); // 跳过开始的 "
    while (!eof()) {
        if (source[index] == '"') {
            break;
        }
        if (source[index] == '\\') {
            value += lexEscape();
            continue;
        }
        if (source[index] == '\n') {
            value += source[index];
            row++;
            col = 1;
            index++;
            continue;
        }
        if (source[index] == '\r') {
            value += '\n';
            if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                index++;
            }
            row++;
            col = 1;
            index++;
            continue;
        }
        Utf8Char ch = consumeUtf8();
        value += encodeUtf8(ch.cp);
    }
    if (eof() || source[index] != '"') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "字符串字面量未正确关闭");
    }
    advanceByte();
    return add(startIndex, startRow, startCol, TokEnum::STR_STRING, value);
}

Token* Lexer::beginInterpString() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    advanceByte(); // 跳过开始的 `
    templates_.push_back(InterpTemplate{startIndex, startRow, startCol, false});
    return lexInterpText();
}

Token* Lexer::lexInterpText() {
    if (templates_.empty()) {
        throw LexerException(index, row, col, source, filePath, "插值字符串未正确关闭");
    }
    std::string value;
    value.reserve(128);
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    while (!eof()) {
        if (source[index] == '`') {
            advanceByte();
            const bool interpolating = templates_.back().interpolating;
            templates_.pop_back();
            return add(startIndex, startRow, startCol,
                       interpolating ? TokEnum::STR_INTERP_PART : TokEnum::STR_STRING, value);
        }
        if (source[index] == '$' && index + 1 < static_cast<int>(source.length()) &&
            source[index + 1] == '{') {
            templates_.back().interpolating = true;
            pendingInterpOpen_ = true;
            pendingOpenIndex_ = index;
            pendingOpenRow_ = row;
            pendingOpenCol_ = col;
            return add(startIndex, startRow, startCol, TokEnum::STR_INTERP_PART, value);
        }
        if (source[index] == '\\') {
            value += lexEscape();
            continue;
        }
        if (source[index] == '\n') {
            value += source[index];
            row++;
            col = 1;
            index++;
            continue;
        }
        if (source[index] == '\r') {
            value += '\n';
            if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                index++;
            }
            row++;
            col = 1;
            index++;
            continue;
        }
        Utf8Char ch = consumeUtf8();
        value += encodeUtf8(ch.cp);
    }
    const InterpTemplate& open = templates_.back();
    throw LexerException(open.startIndex, open.startRow, open.startCol, source, filePath,
                         "插值字符串未正确关闭");
}

Token* Lexer::emitInterpOpen() {
    pendingInterpOpen_ = false;
    const int startIndex = pendingOpenIndex_;
    const int startRow = pendingOpenRow_;
    const int startCol = pendingOpenCol_;
    advanceByte(); // $
    advanceByte(); // {
    exprs_.push_back(InterpExpr{0, startIndex, startRow, startCol});
    return add(startIndex, startRow, startCol, TokEnum::INTERP_OPEN, "${");
}

Token* Lexer::lexCharacterLiteral() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    advanceByte(); // 跳过 '
    if (eof()) {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }
    if (source[index] == '\'') {
        throw LexerException(index, row, col, source, filePath, "空字符字面量或未闭合的单引号");
    }
    if (source[index] == '\n' || source[index] == '\r') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }

    bool wide = false;
    std::string value;
    if (source[index] == '\\') {
        bool unicodeEscape = false;
        value = lexEscape(&unicodeEscape);
        wide = unicodeEscape;
    } else {
        Utf8Char ch = consumeUtf8();
        value = encodeUtf8(ch.cp);
        wide = ch.cp > 0x7F;
    }

    if (eof() || source[index] != '\'') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }
    advanceByte();
    return add(startIndex, startRow, startCol, wide ? TokEnum::WCHAR : TokEnum::CHAR, value);
}

std::string Lexer::lexEscape(bool* unicodeEscape) {
    if (unicodeEscape) {
        *unicodeEscape = false;
    }
    if (eof() || source[index] != '\\') {
        throw LexerException(index, row, col, source, filePath, "未闭合的转义序列");
    }
    advanceByte(); // 跳过反斜杠
    if (eof()) {
        throw LexerException(index - 1, row, col - 1, source, filePath, "未闭合的转义序列");
    }

    const char escChar = source[index];
    advanceByte();

    if (escChar >= '0' && escChar <= '7') {
        std::string octalStr(1, escChar);
        for (int i = 0; i < 2; ++i) {
            if (!eof() && source[index] >= '0' && source[index] <= '7') {
                octalStr += source[index];
                advanceByte();
            } else {
                break;
            }
        }
        const int value = std::stoi(octalStr, nullptr, 8);
        if (value > 0xFF) {
            throw LexerException(index - static_cast<int>(octalStr.length()), row,
                                 col - static_cast<int>(octalStr.length()), source, filePath,
                                 "八进制值超过 0xFF");
        }
        return std::string(1, static_cast<char>(value));
    }

    if (escChar == 'x') {
        std::string hexStr;
        for (int i = 0; i < 2; ++i) {
            if (!eof() && std::isxdigit(at(index))) {
                hexStr += source[index];
                advanceByte();
            } else {
                break;
            }
        }
        if (hexStr.empty()) {
            throw LexerException(index, row, col, source, filePath, "空的十六进制转义");
        }
        return std::string(1, static_cast<char>(std::stoi(hexStr, nullptr, 16)));
    }

    if (escChar == 'u' || escChar == 'U') {
        if (unicodeEscape) {
            *unicodeEscape = true;
        }
        const int hexDigits = (escChar == 'u') ? 4 : 8;
        std::string hexStr;
        hexStr.reserve(static_cast<size_t>(hexDigits));
        for (int i = 0; i < hexDigits; ++i) {
            if (eof() || !std::isxdigit(at(index))) {
                throw LexerException(index, row, col, source, filePath, "需要提供 4/8 位十六进制数字");
            }
            hexStr += source[index];
            advanceByte();
        }
        const auto codePoint = static_cast<std::uint32_t>(std::stoul(hexStr, nullptr, 16));
        if (!isUnicodeScalar(codePoint)) {
            throw LexerException(index - hexDigits, row, col - hexDigits, source, filePath,
                                 "无效的 Unicode 码点");
        }
        return encodeUtf8(codePoint);
    }

    switch (escChar) {
        case 'n':  return "\n";
        case 't':  return "\t";
        case 'r':  return "\r";
        case 'b':  return "\b";
        case 'f':  return "\f";
        case '\\': return "\\";
        case '\'': return "'";
        case '\"': return "\"";
        case '`':  return "`";
        case '$':  return "$";
        case 'v':  return "\v";
        case 'a':  return "\a";
        default:
            throw LexerException(index - 1, row, col - 1, source, filePath,
                                 "未知的转义序列: \\" + std::string(1, escChar));
    }
}

Token* Lexer::lexIdentifier() {
    const int startIndex = index;
    const int startCol = col;
    // 节点里名字长度只有 16 位。超长名字若被截断，符号表会查不到并误报「未声明」，
    // 所以这里直接给出确定性的错误，而不是悄悄截断。
    const unsigned char lead = eof() ? 0 : at(index);
    // ASCII 名字不逐个解码 UTF-8。n = n + 1 里的 n 走这里。
    if (lead < 128 && (lead == '_' || (lead >= 'A' && lead <= 'Z') || (lead >= 'a' && lead <= 'z'))) {
        index++;
        col++;
        while (!eof()) {
            const unsigned char c = at(index);
            if (c >= 128) break;
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_')) break;
            index++;
            col++;
        }
        if (eof() || at(index) < 128) {
            const uint32_t len = static_cast<uint32_t>(index - startIndex);
            if (len > kMaxIdentLength) {
                throw LexerException(startIndex, row, startCol, source, filePath,
                                     "标识符长度超过 " + std::to_string(kMaxIdentLength) + " 字节");
            }
            return assertId(addRaw(static_cast<uint32_t>(startIndex), len, TokEnum::IDENTIFIER));
        }
        index = startIndex;
        col = startCol;
    }
    Utf8Char firstChar = decodeUtf8(source, index);
    if (firstChar.size <= 0) {
        throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
    }
    if (!isIdentStart(firstChar.cp)) {
        throw LexerException(index, row, col, source, filePath,
                             "非法字符");
    }

    while (!eof()) {
        Utf8Char ch = decodeUtf8(source, index);
        if (ch.size <= 0) {
            throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
        }
        if (!isIdentContinue(ch.cp)) {
            break;
        }
        index += ch.size;
        col += 1;   // 一个码点一列
    }
    const auto len = static_cast<uint32_t>(index - startIndex);
    if (len > kMaxIdentLength) {
        throw LexerException(startIndex, row, startCol, source, filePath,
                             "标识符长度超过 " + std::to_string(kMaxIdentLength) + " 字节");
    }
    return assertId(addRaw(static_cast<uint32_t>(startIndex), len, TokEnum::IDENTIFIER));
}

enum {
    DIGIT_BIN = 0,
    DIGIT_OCT = 1,
    DIGIT_HEX = 2
};

static bool isDigitOf(int kind, unsigned char c) {
    if (kind == DIGIT_BIN) return c == '0' || c == '1';
    if (kind == DIGIT_OCT) return c >= '0' && c <= '7';
    return std::isxdigit(c) != 0;
}

static bool isInvalidDigitOf(int kind, unsigned char c) {
    if (!std::isdigit(c) && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
        return false;
    }
    return !isDigitOf(kind, c);
}

Token* Lexer::lexDigit() {
    const int startIndex = index;
    const int startCol = col;
    if (source[index] != '0') {
        return lexDecimalDigit(startIndex, startCol);
    }

    advanceByte(); // 消费 0
    if (eof()) {
        return addRaw(static_cast<uint32_t>(startIndex), 1, TokEnum::NUM_DECIMAL);
    }

    const char c = source[index];
    if (c == 'b' || c == 'B') {
        advanceByte();
        return lexInteger(startIndex, startCol, DIGIT_BIN);
    }
    if (c == 'x' || c == 'X') {
        advanceByte();
        return lexInteger(startIndex, startCol, DIGIT_HEX);
    }
    if (c == '.' || c == 'e' || c == 'E') {
        index--;
        col--;
        return lexDecimalDigit(startIndex, startCol);
    }
    if ((c >= '0' && c <= '7') || c == '_') {
        index--;
        col--;
        return lexInteger(startIndex, startCol, DIGIT_OCT);
    }
    if (c == '8' || c == '9') {
        throw LexerException(index, row, col, source, filePath, "不支持的八进制描述字符");
    }
    return addRaw(static_cast<uint32_t>(startIndex), 1, TokEnum::NUM_DECIMAL);
}

Token* Lexer::lexInteger(int startIndex, int startCol, int kind) {
    std::string buff;
    int underscoreCount = 0;
    bool hasDigit = false;
    const char* emptyMsg = "无效的数字";
    const char* badMsg = "不支持的数字描述字符";
    const char* startMsg = "数字不能以下划线开头";
    const char* contMsg = "数字中不能有连续的下划线";
    const char* endMsg = "数字不能以下划线结尾";
    if (kind == DIGIT_BIN) {
        emptyMsg = "无效的二进制";
        badMsg = "不支持的二进制描述字符";
        startMsg = "二进制描述不支持_开始";
        contMsg = "二进制描述不支持连续的_";
        endMsg = "二进制描述不支持_结尾";
    } else if (kind == DIGIT_OCT) {
        emptyMsg = "无效的八进制";
        badMsg = "不支持的八进制描述字符";
        startMsg = "八进制描述不支持_开始";
        contMsg = "八进制描述不支持连续的_";
        endMsg = "八进制描述不支持_结尾";
    } else if (kind == DIGIT_HEX) {
        emptyMsg = "无效的十六进制";
        badMsg = "不支持的十六进制描述字符";
        startMsg = "十六进制描述不支持_开始";
        contMsg = "十六进制描述不支持连续的_";
        endMsg = "十六进制描述不支持_结尾";
    }

    while (!eof()) {
        const unsigned char c = at(index);
        if (isDigitOf(kind, c)) {
            buff += source[index];
            advanceByte();
            hasDigit = true;
            underscoreCount = 0;
            continue;
        }
        if (c == '_') {
            if (!hasDigit) {
                throw LexerException(index, row, col, source, filePath, startMsg);
            }
            if (underscoreCount >= 1) {
                throw LexerException(index, row, col, source, filePath, contMsg);
            }
            underscoreCount++;
            advanceByte();
            continue;
        }
        if (isInvalidDigitOf(kind, c)) {
            throw LexerException(index, row, col, source, filePath, badMsg);
        }
        break;
    }
    if (underscoreCount > 0) {
        throw LexerException(index, row, col, source, filePath, endMsg);
    }
    if (!hasDigit) {
        throw LexerException(index, row, col, source, filePath, emptyMsg);
    }

    TokEnum type = TokEnum::NUM_DECIMAL;
    if (kind == DIGIT_BIN) type = TokEnum::NUM_BINARY;
    else if (kind == DIGIT_OCT) type = TokEnum::NUM_OCTAL;
    else if (kind == DIGIT_HEX) type = TokEnum::NUM_HEX;
    return add(startIndex, row, startCol, type, buff);
}

Token* Lexer::lexDecimalDigit(int startIndex, int startCol) {
    // 纯十进制、后面不是小数点或指数时，直接切源码，不造字符串。
    int scan = index;
    const int limit = static_cast<int>(source.size());
    while (scan < limit && source[scan] >= '0' && source[scan] <= '9') ++scan;
    if (scan > index) {
        const char next = scan < limit ? source[scan] : 0;
        if (next != '_' && next != '.' && next != 'e' && next != 'E') {
            const int len = scan - startIndex;
            while (index < scan) advanceByte();
            return addRaw(static_cast<uint32_t>(startIndex), static_cast<uint32_t>(len), TokEnum::NUM_DECIMAL);
        }
    }
    std::string buff;
    bool isDouble = false;
    bool hasDigit = false;
    int underscoreCount = 0;

    while (!eof()) {
        const unsigned char c = at(index);
        if (std::isdigit(c)) {
            buff += source[index];
            advanceByte();
            hasDigit = true;
            underscoreCount = 0;
        } else if (c == '_') {
            if (!hasDigit) {
                throw LexerException(index, row, col, source, filePath, "数字不能以下划线开头");
            }
            if (underscoreCount >= 1) {
                throw LexerException(index, row, col, source, filePath, "数字中不能有连续的下划线");
            }
            underscoreCount++;
            advanceByte();
        } else {
            break;
        }
    }
    if (underscoreCount > 0) {
        throw LexerException(index, row, col, source, filePath, "数字不能以下划线结尾");
    }

    if (!eof() && source[index] == '.' &&
        !(index + 1 < static_cast<int>(source.size()) && source[index + 1] == '.')) {
        isDouble = true;
        buff += '.';
        advanceByte();

        bool hasDecimal = false;
        underscoreCount = 0;
        while (!eof()) {
            const unsigned char c = at(index);
            if (std::isdigit(c)) {
                buff += source[index];
                advanceByte();
                hasDecimal = true;
                underscoreCount = 0;
            } else if (c == '_') {
                if (!hasDecimal) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线开头");
                }
                if (underscoreCount >= 1) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能有连续的下划线");
                }
                underscoreCount++;
                advanceByte();
            } else {
                break;
            }
        }
        if (underscoreCount > 0) {
            throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线结尾");
        }
        if (!hasDecimal && !hasDigit) {
            throw LexerException(index, row, col, source, filePath, "无效的小数格式");
        }
    }

    if (!eof() && (source[index] == 'e' || source[index] == 'E')) {
        isDouble = true;
        buff += source[index];
        advanceByte();
        if (!eof() && (source[index] == '+' || source[index] == '-')) {
            buff += source[index];
            advanceByte();
        }

        bool hasExponent = false;
        underscoreCount = 0;
        while (!eof()) {
            const unsigned char c = at(index);
            if (std::isdigit(c)) {
                buff += source[index];
                advanceByte();
                hasExponent = true;
                underscoreCount = 0;
            } else if (c == '_') {
                if (!hasExponent) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线开头");
                }
                if (underscoreCount >= 1) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能有连续的下划线");
                }
                underscoreCount++;
                advanceByte();
            } else {
                break;
            }
        }
        if (underscoreCount > 0) {
            throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线结尾");
        }
        if (!hasExponent) {
            throw LexerException(index, row, col, source, filePath, "指数部分缺少数字");
        }
    }

    if (!hasDigit && buff.empty()) {
        throw LexerException(index, row, col, source, filePath, "无效的数字格式");
    }

    const TokEnum type = isDouble ? TokEnum::NUM_DOUBLE : TokEnum::NUM_DECIMAL;
    return add(startIndex, row, startCol, type, buff);
}

// 按单词长度分开比。true / false 不是关键字，允许同名变量。
// int64 是 5 个字符，uint16 和 uint64 才是 6 个。放错长度就会被当成普通标识符，后面报「未声明的类型」。
static bool sameWord(const char* s, const char* lit, uint32_t n) {
    return std::memcmp(s, lit, n) == 0;
}

static TokEnum keywordKind(const char* s, uint32_t n) {
    switch (n) {
        case 2:
            if (sameWord(s, "as", 2)) return TokEnum::AS;
            if (sameWord(s, "do", 2)) return TokEnum::DO;
            if (sameWord(s, "go", 2)) return TokEnum::GO;
            if (sameWord(s, "if", 2)) return TokEnum::IF;
            if (sameWord(s, "is", 2)) return TokEnum::IS;
            break;
        case 3:
            if (sameWord(s, "for", 3)) return TokEnum::FOR;
            if (sameWord(s, "int", 3)) return TokEnum::type_int;
            if (sameWord(s, "new", 3)) return TokEnum::NEW;
            if (sameWord(s, "try", 3)) return TokEnum::TRY;
            if (sameWord(s, "var", 3)) return TokEnum::type_var;
            break;
        case 4:
            if (sameWord(s, "bool", 4)) return TokEnum::type_bool;
            if (sameWord(s, "case", 4)) return TokEnum::CASE;
            if (sameWord(s, "cptr", 4)) return TokEnum::type_cptr;
            if (sameWord(s, "char", 4)) return TokEnum::type_char;
            if (sameWord(s, "else", 4)) return TokEnum::ELSE;
            if (sameWord(s, "enum", 4)) return TokEnum::ENUM;
            if (sameWord(s, "from", 4)) return TokEnum::FROM;
            if (sameWord(s, "int8", 4)) return TokEnum::type_int8;
            if (sameWord(s, "null", 4)) return TokEnum::NULL_VALUE;
            if (sameWord(s, "this", 4)) return TokEnum::THIS;
            if (sameWord(s, "uint", 4)) return TokEnum::type_uint;
            if (sameWord(s, "void", 4)) return TokEnum::type_void;
            if (sameWord(s, "when", 4)) return TokEnum::WHEN;
            break;
        case 5:
            if (sameWord(s, "await", 5)) return TokEnum::AWAIT;
            if (sameWord(s, "break", 5)) return TokEnum::BREAK;
            if (sameWord(s, "catch", 5)) return TokEnum::CATCH;
            if (sameWord(s, "class", 5)) return TokEnum::CLASS;
            if (sameWord(s, "const", 5)) return TokEnum::CONST;
            if (sameWord(s, "defer", 5)) return TokEnum::DEFER;
            if (sameWord(s, "float", 5)) return TokEnum::type_float;
            if (sameWord(s, "int16", 5)) return TokEnum::type_int16;
            if (sameWord(s, "int64", 5)) return TokEnum::type_int64;
            if (sameWord(s, "throw", 5)) return TokEnum::THROW;
            if (sameWord(s, "uint8", 5)) return TokEnum::type_uint8;
            if (sameWord(s, "wchar", 5)) return TokEnum::type_wchar;
            if (sameWord(s, "while", 5)) return TokEnum::WHILE;
            break;
        case 6:
            if (sameWord(s, "atomic", 6)) return TokEnum::ATOMIC;
            if (sameWord(s, "double", 6)) return TokEnum::type_double;
            if (sameWord(s, "extern", 6)) return TokEnum::EXTERN;
            if (sameWord(s, "import", 6)) return TokEnum::IMPORT;
            if (sameWord(s, "module", 6)) return TokEnum::MODULE;
            if (sameWord(s, "public", 6)) return TokEnum::PUBLIC;
            if (sameWord(s, "return", 6)) return TokEnum::RETURN;
            if (sameWord(s, "static", 6)) return TokEnum::STATIC;
            if (sameWord(s, "string", 6)) return TokEnum::type_string;
            if (sameWord(s, "switch", 6)) return TokEnum::SWITCH;
            if (sameWord(s, "uint16", 6)) return TokEnum::type_uint16;
            if (sameWord(s, "uint64", 6)) return TokEnum::type_uint64;
            break;
        case 7:
            if (sameWord(s, "default", 7)) return TokEnum::DEFAULT;
            if (sameWord(s, "private", 7)) return TokEnum::PRIVATE;
            break;
        case 8:
            if (sameWord(s, "continue", 8)) return TokEnum::CONTINUE;
            break;
        case 9:
            if (sameWord(s, "protected", 9)) return TokEnum::PROTECTED;
            break;
        default:
            break;
    }
    return TokEnum::IDENTIFIER;
}

Token* Lexer::assertId(Token* t) {
    TokEnum kind = keywordKind(t->text, t->length);
    if (kind != TokEnum::IDENTIFIER) t->tokenType = kind;
    return t;
}
