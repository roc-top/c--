// Lexer.h：词法分析器声明
#ifndef lexer__Lexer_h
#define lexer__Lexer_h
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "TokEnum.h"
#include "Unicode.h"
#include "Token.h"

/**
 * Lexer 将源代码拆解分词，如 a+b 将拆分为 a + b 三个 token。
 */

// 标识符与类型名的字节上限。语法节点里这些长度只有 16 位，超出会截断，
// 导致符号表查不到并误报「未声明」，所以词法器在源头拒绝。
constexpr uint32_t kMaxIdentLength = 65535;

class Token;
class Lexer {
public:
    std::string filePath;
    std::string source;
    int index = 0, row = 1, col = 1;
    Token* token;

    // 读取代码文件，获取代码字符串
    explicit Lexer(std::string filePath);
    // 对已加载的源码分词，filePath 仅用于报错
    Lexer(std::string source, std::string filePath);
    ~Lexer();

    // 语法分析按需取记号。buf 里只留还没提交的那一段，提交后前面的会丢掉。
    Token* pull();
    Token* look(int n);
    Token* at();
    Token* pin(const Token& t);
    // 提交当前位置之后的记号只更新 token 指针，不擦除 buf：嵌套解析期间
    // 外部持有的 Token* 必须保持有效。真正的回收见 compact()。
    void release();
    // 回收已提交的前缀。只能在**没有外部 Token* 存活**时调用（顶层声明之间）。
    void compact();
    // 当前代数。dropLook() 会让 buf 里的 Token* 全部失效。
    unsigned epoch() const { return epoch_; }
#ifndef NDEBUG
    // 调试期校验：t 是否仍指向 buf 里的一个有效元素。
    // Parser 在跨越 commit() 复用 Token* 的地方调用它，把「读已释放内存」
    // 变成一条明确的断言。release 构建下是空语句（零成本）。
    bool debugLookDangling(const Token* t) const;
#endif
    void mark();
    void unmark();
    bool marking() const { return marks != 0; }
    void dropLook(int from, int count);
    size_t tell() const { return pos; }
    void seek(size_t p);

    // 这个词法器在源文件表里的编号。0 表示还没登记。
    uint8_t fileId = 0;

    // 记号文本是不是源码里的一段。编译器造出来的名字不在源码里。
    bool owns(const Token* t) const;
    uint32_t offsetOf(const Token* t) const;
    void position(const Token* t, int& row, int& col) const;
    // 同上，但直接给源码里的指针。生成调试信息时每个位置都要查一次，
    // 省掉包装成 Token 再解包的开销。
    void positionOf(const char* text, int& row, int& col) const;
    // 复制到一块不再搬迁的缓冲区，返回的指针一直有效。
    const char* keep(const std::string& text);
    const char* keep(const char* s, size_t n);

private:
    // 登记源文件并开始分词。init() 失败时自动注销，保证构造失败不留槽位。
    void registerFileAndInit();
    void positionByOffset(uint32_t off, int& row, int& col) const;
    // 行内显示列（1 起，按 UTF-8 码点计，不是字节）。
    int displayColumn(uint32_t lineStart, uint32_t off) const;

    // 还没被语法分析提交的记号。提交之后只留下被 pin 走的那部分。
    //
    // **生命周期**：release() 不擦除 buf，因此在一个顶层声明内部，任何
    // Token* 都保持有效（这正是 `Token* kw = consume(...)` 依赖的前提）。
    // 只有 dropLook()（模块别名折叠，调用方随后立刻重取 current）与
    // compact()（顶层声明之间，Parser 保证没有存活的 Token*）会 erase。
    // compact()/dropLook() 都会递增 epoch_。
    std::deque<Token> buf;
    std::deque<Token> pinned;
    Token slot;
    size_t pos = 0;
    int marks = 0;
    // 每次 release()/dropLook() 递增的代数。配合下面的 debugLookDangling 使用。
    unsigned epoch_ = 0;
    mutable bool lined = false;
    mutable std::vector<uint32_t> lines;
    // 上一次定位到的行下标。生成调试信息时查询顺序基本单调，
    // 从这里向前扫比二分查找快得多。
    mutable size_t lastLine_ = 0;
    // 行内码点列号的增量扫描状态：当前扫到第几行（行首偏移）、扫到哪个字节、
    // 该处是第几列。见 displayColumn。
    //
    // **positionOf 因此不是可重入/线程安全的**：这些 mutable 缓存会被并发调用
    // 互相覆盖（结果仍然是正确的列号，只是缓存失效、退化为从行首重扫）。
    // 目前词法器按文件独占使用，没有并发调用点。
    mutable uint32_t colScanLine_ = 0;
    mutable uint32_t colScanOff_ = 0;
    mutable int colScanCount_ = 1;
    struct Chunk {
        std::unique_ptr<char[]> data;
        size_t cap = 0;
        size_t used = 0;
    };
    std::vector<Chunk> chunks;

    // 文本正好是 source[begin, begin+len) 时直接指向源码，否则复制到稳定缓冲区。
    Token* add(int begin, int row, int col, TokEnum type, std::string text);
    Token* addRaw(uint32_t begin, uint32_t len, TokEnum kind);
    void init();
    void skipBom();
    void freeTokens();
    Token* next();
    Token* lexStringLiteral();
    Token* beginInterpString();
    Token* lexInterpText();
    Token* emitInterpOpen();
    Token* lexCharacterLiteral();
    Token* lexIdentifier();
    std::string lexEscape(bool* unicodeEscape = nullptr);
    // 反引号字符串可以嵌套：外层 `${ ... }` 里还能再写反引号。
    struct InterpTemplate {
        int startIndex = 0;
        int startRow = 1;
        int startCol = 1;
        bool interpolating = false;
    };
    struct InterpExpr {
        int braceDepth = 0;
        int startIndex = 0;
        int startRow = 1;
        int startCol = 1;
    };
    std::vector<InterpTemplate> templates_;
    std::vector<InterpExpr> exprs_;
    bool resumeInterpText_ = false;
    bool pendingInterpOpen_ = false;
    int pendingOpenIndex_ = 0;
    int pendingOpenRow_ = 1;
    int pendingOpenCol_ = 1;
    /**
     * 尝试解析数字。
     * 如果出现 12.33.4 会被解析成 12.33  . 4 三个 token。
     */
    Token* lexDigit();
    Token* lexInteger(int startIndex, int startCol, int kind);
    Token* lexDecimalDigit(int startIndex, int startCol);
    Token* assertId(Token* t);
    void skipLineComment();
    void skipBlockComment();
    unsigned char at(int i) const;
    bool eof() const;
    void advanceByte();
    Utf8Char consumeUtf8();
};

void bindLexer(Lexer* lexer);
void unbindLexer();

// 记号种类收成一个字节。节点头里同时要放下文件编号和源码偏移，种类不能再占两个字节。
uint8_t packTok(TokEnum kind);
TokEnum unpackTok(uint8_t packed);
// 运算符和关键字的拼写长度是固定的。标识符和字面量返回 0，长度记在节点自己身上。
uint8_t fixedLen(uint8_t packed);

// 一个记号在源码里的位置。file 为 0 时文本不在任何源文件里，off 是外部拼写表的下标。
struct At {
    uint8_t file = 0;
    uint8_t tok = 0;
    uint32_t off = 0;
    uint32_t len = 0;
};
At locateToken(const Token* t);
// 由文件编号和偏移拼回一段位置，给报错和拼写用。
Loc locFrom(uint8_t file, uint8_t packed, uint32_t off, uint32_t len);
// 文本落在哪个已登记的源文件里。导入的文件和当前文件都能找到。
Lexer* lexerOwning(const char* text);

#endif // 结束条件编译：lexer__Lexer_h。
