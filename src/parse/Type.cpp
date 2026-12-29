// Type.cpp：类型系统实现
#include "Type.h"
#include "ExprNode.h"
#include "Parser.h"
#include "Sem.h"
#include "../lexer/Lexer.h"
#include "../lexer/Token.h"
#include <cstdint>
#include <deque>
#include <unordered_map>

const Type* internType(const Type& type) {
    struct Key {
        const std::string* name;
        TokEnum kind;
        int dims;
        bool operator==(const Key& other) const {
            return name == other.name && kind == other.kind && dims == other.dims;
        }
    };
    struct Hash {
        size_t operator()(const Key& key) const {
            return reinterpret_cast<size_t>(key.name) ^ (static_cast<size_t>(key.kind) << 8) ^ (static_cast<size_t>(key.dims) * 131u);
        }
    };
    // deque 尾部插入不搬动已有元素，节点里的指针一直有效。
    static std::deque<Type> store;
    static std::unordered_map<Key, const Type*, Hash> index;
    Key key{type.name.p, type.kind, type.dimensions};
    auto it = index.find(key);
    if (it != index.end()) return it->second;
    store.push_back(type);
    const Type* kept = &store.back();
    index.emplace(key, kept);
    return kept;
}

Type Type::none() {
    return Type();
}

Type Type::voidType() {
    return primitive(TokEnum::type_void);
}

Type Type::boolean() {
    return primitive(TokEnum::type_bool);
}

Type Type::character() {
    return primitive(TokEnum::type_char);
}

Type Type::wideChar() {
    return primitive(TokEnum::type_wchar);
}

Type Type::integer() {
    return primitive(TokEnum::type_int);
}

Type Type::integer64() {
    return primitive(TokEnum::type_int64);
}

Type Type::unsignedInteger() {
    return primitive(TokEnum::type_uint);
}

Type Type::unsignedInteger64() {
    return primitive(TokEnum::type_uint64);
}

Type Type::floating() {
    return primitive(TokEnum::type_float);
}

Type Type::floating64() {
    return primitive(TokEnum::type_double);
}

Type Type::str() {
    return primitive(TokEnum::type_string);
}

Type Type::primitive(TokEnum kind, int dimensions) {
    // 常用类型只造一份：名字的驻留与字符串构造只在第一次发生。
    if (dimensions == 0) {
        static const Type cache[] = {
            [] { Type t; t.kind = TokEnum::type_char;   t.name = "char";   return t; }(),
            [] { Type t; t.kind = TokEnum::type_var;    t.name = "var";    return t; }(),
            [] { Type t; t.kind = TokEnum::type_wchar;  t.name = "wchar";  return t; }(),
            [] { Type t; t.kind = TokEnum::type_bool;   t.name = "bool";   return t; }(),
            [] { Type t; t.kind = TokEnum::type_void;   t.name = "void";   return t; }(),
            [] { Type t; t.kind = TokEnum::type_int8;   t.name = "int8";   return t; }(),
            [] { Type t; t.kind = TokEnum::type_uint8;  t.name = "uint8";  return t; }(),
            [] { Type t; t.kind = TokEnum::type_int16;  t.name = "int16";  return t; }(),
            [] { Type t; t.kind = TokEnum::type_uint16; t.name = "uint16"; return t; }(),
            [] { Type t; t.kind = TokEnum::type_int;    t.name = "int";    return t; }(),
            [] { Type t; t.kind = TokEnum::type_uint;   t.name = "uint";   return t; }(),
            [] { Type t; t.kind = TokEnum::type_int64;  t.name = "int64";  return t; }(),
            [] { Type t; t.kind = TokEnum::type_uint64; t.name = "uint64"; return t; }(),
            [] { Type t; t.kind = TokEnum::type_float;  t.name = "float";  return t; }(),
            [] { Type t; t.kind = TokEnum::type_double; t.name = "double"; return t; }(),
            [] { Type t; t.kind = TokEnum::type_string; t.name = "string"; return t; }(),
            [] { Type t; t.kind = TokEnum::type_cptr; t.name = "cptr"; return t; }(),
        };
        const unsigned base = static_cast<unsigned>(TokEnum::type_char);
        const unsigned index = static_cast<unsigned>(kind) - base;
        if (index < sizeof(cache) / sizeof(cache[0])) return cache[index];
    }
    Type t;
    t.kind = kind;
    t.dimensions = dimensions;
    switch (kind) {
        case TokEnum::NULL_VALUE: t.name = "null"; break;
        case TokEnum::type_var: t.name = "var"; break;
        case TokEnum::type_char:   t.name = "char"; break;
        case TokEnum::type_wchar:  t.name = "wchar"; break;
        case TokEnum::type_bool:   t.name = "bool"; break;
        case TokEnum::type_void:   t.name = "void"; break;
        case TokEnum::type_int8:   t.name = "int8"; break;
        case TokEnum::type_uint8:  t.name = "uint8"; break;
        case TokEnum::type_int16:  t.name = "int16"; break;
        case TokEnum::type_uint16: t.name = "uint16"; break;
        case TokEnum::type_int:    t.name = "int"; break;
        case TokEnum::type_uint:   t.name = "uint"; break;
        case TokEnum::type_int64:  t.name = "int64"; break;
        case TokEnum::type_uint64: t.name = "uint64"; break;
        case TokEnum::type_float:  t.name = "float"; break;
        case TokEnum::type_double: t.name = "double"; break;
        case TokEnum::type_cptr: t.name = "cptr"; break;
        case TokEnum::type_string: t.name = "string"; break;
        default: t.name = "?"; break;
    }
    return t;
}

Type Type::object(const std::string& className, int dimensions) {
    Type t;
    t.kind = TokEnum::IDENTIFIER;
    t.name = className;
    t.dimensions = dimensions;
    return t;
}

// 函数类型的参数和返回值。名字是规范拼写，例如 (int,int)=>int。
struct FnSig {
    Type ret;
    std::vector<Type> params;
};

static std::unordered_map<const std::string*, FnSig>& fnSigs() {
    static std::unordered_map<const std::string*, FnSig> table;
    return table;
}

Type Type::function(const Type& ret, const std::vector<Type>& params) {
    std::string s = "(";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i) s += ",";
        s += params[i].toString();
    }
    s += ")=>";
    s += ret.toString();
    Type t;
    t.kind = TokEnum::type_fn;
    t.name = s;
    t.dimensions = 0;
    fnSigs()[t.name.p] = FnSig{ret, params};
    return t;
}

Type Type::fromToken(Loc token, int dimensions) {
    if (!token) {
        return none();
    }
    if (token.tokenType() == TokEnum::type_fn) {
        const std::string* key = internName(token.spell().str());
        auto it = fnSigs().find(key);
        if (it == fnSigs().end()) return none();
        Type t;
        t.kind = TokEnum::type_fn;
        t.name = *key;
        t.dimensions = dimensions;
        return t;
    }
    if (token.tokenType() >= TokEnum::type_char && token.tokenType() < TokEnum::type_end) {
        return primitive(token.tokenType(), dimensions);
    }
    if (token.tokenType() == TokEnum::IDENTIFIER) {
        return object(token.spell(), dimensions);
    }
    return none();
}

static bool parseIntegerLiteral(Loc token, std::uint64_t& value) {
    if (!token || token.spell().empty()) {
        return false;
    }
    int base = 10;
    if (token.tokenType() == TokEnum::NUM_BINARY) base = 2;
    else if (token.tokenType() == TokEnum::NUM_OCTAL) base = 8;
    else if (token.tokenType() == TokEnum::NUM_HEX) base = 16;
    else if (token.tokenType() == TokEnum::NUM_DECIMAL) base = 10;
    else return false;
    try {
        size_t idx = 0;
        value = std::stoull(token.spell(), &idx, base);
        return idx == token.spell().size();
    } catch (...) {
        return false;
    }
}

Type Type::fromLiteral(Loc token) {
    if (!token) {
        return none();
    }
    switch (token.tokenType()) {
        case TokEnum::NULL_VALUE:
            return primitive(TokEnum::NULL_VALUE);
        case TokEnum::CHAR:
            return character();
        case TokEnum::WCHAR:
            return wideChar();
        case TokEnum::STR_STRING:
            return str();
        case TokEnum::NUM_DOUBLE:
            return floating64();
        case TokEnum::NUM_DECIMAL:
        case TokEnum::NUM_BINARY:
        case TokEnum::NUM_OCTAL:
        case TokEnum::NUM_HEX: {
            std::uint64_t value = 0;
            if (!parseIntegerLiteral(token, value)) {
                return unsignedInteger64();
            }
            if (value <= 2147483647ull) {
                return integer();
            }
            if (value <= 9223372036854775807ull) {
                return integer64();
            }
            return unsignedInteger64();
        }
        default:
            return none();
    }
}

std::string Type::toString() const {
    std::string s = name.empty() ? std::string("?") : name.str();
    for (int i = 0; i < dimensions; ++i) {
        s += "[]";
    }
    return s;
}

bool Type::isCptr() const { return kind == TokEnum::type_cptr && dimensions == 0; }
bool Type::isNull() const { return kind == TokEnum::NULL_VALUE && dimensions == 0; }
bool Type::isVar() const { return kind == TokEnum::type_var && dimensions == 0; }
bool Type::canBoxVar() const {
    // var 可包装：标量、string、类实例、数组引用（含任意维）。
    return isNumeric() || isWchar() || isString() || isClass() || isArray();
}

bool Type::isNone() const { return kind == TokEnum::RESERVED && name.empty(); }
bool Type::isVoid() const { return kind == TokEnum::type_void && dimensions == 0; }
bool Type::isBool() const { return kind == TokEnum::type_bool && dimensions == 0; }
bool Type::isChar() const { return kind == TokEnum::type_char && dimensions == 0; }
bool Type::isWchar() const { return kind == TokEnum::type_wchar && dimensions == 0; }
bool Type::isString() const { return kind == TokEnum::type_string && dimensions == 0; }
bool Type::isInteger() const {
    if (dimensions) return false;
    switch (kind) {
        case TokEnum::type_char:
        case TokEnum::type_bool:
        case TokEnum::type_int8:
        case TokEnum::type_uint8:
        case TokEnum::type_int16:
        case TokEnum::type_uint16:
        case TokEnum::type_int:
        case TokEnum::type_uint:
        case TokEnum::type_int64:
        case TokEnum::type_uint64:
            return true;
        default:
            return false;
    }
}
bool Type::isUnsigned() const {
    if (dimensions) return false;
    switch (kind) {
        case TokEnum::type_uint8:
        case TokEnum::type_uint16:
        case TokEnum::type_uint:
        case TokEnum::type_uint64:
            return true;
        default:
            return false;
    }
}
bool Type::isFloat() const {
    return dimensions == 0 && (kind == TokEnum::type_float || kind == TokEnum::type_double);
}
bool Type::isNumeric() const { return isInteger() || isFloat(); }
bool Type::isClass() const { return kind == TokEnum::IDENTIFIER && dimensions == 0 && !name.empty(); }
bool Type::isArray() const { return dimensions > 0; }
bool Type::isFunction() const { return kind == TokEnum::type_fn && dimensions == 0; }
bool Type::isPrimitive() const {
    return kind >= TokEnum::type_char && kind < TokEnum::type_end;
}
Type Type::fnReturn() const {
    if (!isFunction()) return none();
    auto it = fnSigs().find(name.p);
    return it == fnSigs().end() ? none() : it->second.ret;
}
std::vector<Type> Type::fnParams() const {
    if (!isFunction()) return {};
    auto it = fnSigs().find(name.p);
    return it == fnSigs().end() ? std::vector<Type>{} : it->second.params;
}

int Type::integerBits() const {
    if (dimensions) return 0;
    switch (kind) {
        case TokEnum::type_bool:
        case TokEnum::type_char:
        case TokEnum::type_int8:
        case TokEnum::type_uint8:
            return 8;
        case TokEnum::type_int16:
        case TokEnum::type_uint16:
            return 16;
        case TokEnum::type_int:
        case TokEnum::type_uint:
            return 32;
        case TokEnum::type_int64:
        case TokEnum::type_uint64:
            return 64;
        default:
            return 0;
    }
}

Type Type::element() const {
    Type t = *this;
    if (t.dimensions > 0) {
        t.dimensions--;
    }
    return t;
}

bool Type::operator==(const Type& other) const {
    return kind == other.kind && name == other.name && dimensions == other.dimensions;
}

bool Type::operator!=(const Type& other) const {
    return !(*this == other);
}

// 比 int 窄的整数先抬到 int，再参加运算。int、uint、int64、uint64 保持原样。
//   int8 + int8    两边都抬成 int
//   int64 + int8   只有 int8 抬成 int，再和 int64 做通常算术转换
Type integerPromote(const Type& type) {
    if (type.dimensions || !type.isInteger()) {
        return type;
    }
    switch (type.kind) {
        case TokEnum::type_bool:
        case TokEnum::type_char:
        case TokEnum::type_int8:
        case TokEnum::type_uint8:
        case TokEnum::type_int16:
        case TokEnum::type_uint16:
            return Type::integer();
        default:
            return type;
    }
}

static int integerRank(const Type& type) {
    switch (type.kind) {
        case TokEnum::type_int:
        case TokEnum::type_uint:
            return 3;
        case TokEnum::type_int64:
        case TokEnum::type_uint64:
            return 4;
        default:
            return 0;
    }
}

// 两个数值运算时，结果用哪一个类型。有浮点就用浮点，double 优先于 float。
// 整数先提升，再按下面的顺序选：
//   相同类型直接用
//   都有符号或都无符号时，用更宽的那个
//   uint 和 int64：int64 装得下全部 uint，结果是 int64
//   int64 和 uint64：结果是 uint64
//   其他有符号配无符号：无符号更宽或一样宽时用无符号
Type usualArithmetic(const Type& left, const Type& right) {
    if (left.isFloat() || right.isFloat()) {
        if (left.kind == TokEnum::type_double || right.kind == TokEnum::type_double) {
            return Type::floating64();
        }
        return Type::floating();
    }
    Type a = integerPromote(left);
    Type b = integerPromote(right);
    if (a == b) {
        return a;
    }
    const int ra = integerRank(a);
    const int rb = integerRank(b);
    if (a.isUnsigned() == b.isUnsigned()) {
        return ra >= rb ? a : b;
    }
    const Type& unsignedType = a.isUnsigned() ? a : b;
    const Type& signedType = a.isUnsigned() ? b : a;
    if (integerRank(unsignedType) >= integerRank(signedType)) {
        return unsignedType;
    }
    // int64 可容纳全部 uint 值
    if (signedType.kind == TokEnum::type_int64 && unsignedType.kind == TokEnum::type_uint) {
        return signedType;
    }
    if (signedType.kind == TokEnum::type_int64) {
        return Type::unsignedInteger64();
    }
    return unsignedType;
}

static ObjectDeclaration* classOf(Parser* p, const Type& type) {
    if (!p || !type.isClass()) {
        return nullptr;
    }
    auto it = p->classTable.find(type.name);
    if (it == p->classTable.end()) {
        return nullptr;
    }
    return it->second;
}

// src 是不是 dst 本身，或者 dst 的子类。比较的是类声明对象，不是名字字符串。
// 这样 import { Counter as C } 之后，C 和 Counter 算同一个类。
//
//   Dog 继承 Animal
//   sameClassOrDerived(Animal, Dog)     真
//   sameClassOrDerived(Dog, Animal)     假
bool sameClassOrDerived(Parser* p, const Type& dst, const Type& src) {
    if (!dst.isClass() || !src.isClass()) {
        return false;
    }
    ObjectDeclaration* want = classOf(p, dst);
    ObjectDeclaration* cls = classOf(p, src);
    if (!want || !cls) return dst.name == src.name;
    while (cls) {
        if (cls == want) return true;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return false;
}

bool relatedObjects(Parser* p, const Type& a, const Type& b) {
    return sameClassOrDerived(p, a, b) || sameClassOrDerived(p, b, a);
}

// 值 src 能不能放进 dst。
//   完全相同           可以
//   null               可以给类、数组、var
//   标量或 string      可以装进 var
//   数组               必须维数和元素类型都相同，子类数组不能赋给父类数组
//   类                 子类可以赋给父类
//   char               可以赋给 wchar；wchar 不能赋给 char
//   数值               彼此可以赋，窄类型接宽类型也允许，由调用处决定要不要再查常量范围
bool assignable(Parser* p, const Type& dst, const Type& src) {
    if (dst.isNone() || src.isNone() || dst.isVoid() || src.isVoid()) {
        return false;
    }
    if (dst == src) {
        return true;
    }
    if (src.isNull()) return dst.isVar() || dst.isClass() || dst.isArray() || dst.isCptr() || dst.isFunction();
    if (dst.isVar() && src.canBoxVar()) return true;
    if (dst.isFunction() || src.isFunction()) return dst.isFunction() && src.isFunction() && dst == src;
    if (dst.isArray() || src.isArray()) {
        return dst == src;
    }
    if (dst.isClass() && src.isClass()) {
        return sameClassOrDerived(p, dst, src);
    }
    if (dst.isWchar() && src.isChar()) {
        return true;
    }
    // bool 属于 isInteger()，char 也是；下面的 numeric 分支已经覆盖它们，
    // 所以 dst 是 bool/char 而 src 是 wchar 的情况只能落到末尾的 false。
    if (dst.isNumeric() && src.isNumeric()) {
        return true;
    }
    return false;
}

// 能不能放在 if / while 的括号里。数组不行，见 checkCondition。
// var 可以：编译期只看见 var，真假按运行时里面的值判断。
bool isConditionType(const Type& type) {
    if (type.isVoid() || type.isNone() || type.isArray()) {
        return false;
    }
    return type.isVar() || type.isNumeric() || type.isBool() || type.isWchar() ||
           type.isString() || type.isClass() || type.isFunction();
}

// 能不能用 ~ 接到字符串后面。数值、布尔、wchar、string 可以。
// char、类、数组不行：char 会和整数加法混淆，类没有约定的文本形式。
bool isConcatPiece(const Type& type) {
    if (type.isChar() || type.isClass() || type.isArray() || type.isVoid() || type.isNone()) {
        return false;
    }
    return type.isString() || type.isWchar() || type.isBool() || type.isNumeric();
}

ObjectDeclaration* enclosingClass(BlockExprNode* b) {
    while (b) {
        if (auto o = as<ObjectDeclaration>(b)) {
            return o;
        }
        b = b->parent;
    }
    return nullptr;
}

FunctionDeclaration* enclosingFunction(BlockExprNode* b) {
    while (b) {
        if (auto f = as<FunctionDeclaration>(b)) {
            return f;
        }
        b = b->parent;
    }
    return nullptr;
}

// 局部变量必须写在使用点前面。类字段在整个类里都能用，不受先后限制。
// 记号下标是 0 的是编译器造出来的名字，不当成「写在源码前面」。
//
//   println(x); int x = 1;    局部 x 还看不见
//   class C { int m() { return f; } int f; }   字段 f 可以写在方法后面
bool localVisibleAt(Lexer* lexer, BlockExprNode* scope, VarDeclarator* decl, Loc use) {
    if (as<ObjectDeclaration>(scope)) return true;
    if (!decl || !use || !lexer) return true;
    Token useTok = use.token();
    Token defTok = decl->name().token();
    if (!lexer->owns(&useTok) || !lexer->owns(&defTok)) return true;
    return lexer->offsetOf(&defTok) < lexer->offsetOf(&useTok);
}

// 由近到远：当前块的变量或类字段、函数形参、再外层，最后是全局。
// 找到形参就停，不再看更外面的同名变量。没有任何绑定时，true 和 false 才是字面量。
// 名字解析只有这一份实现：语法分析按源码顺序维护的绑定栈优先，
// 栈上没有时再沿块链回溯。VariableExpr 与原子目标校验都走它。
ResolvedVar resolveVar(Parser* p, BlockExprNode* b, Loc name) {
    ResolvedVar out;
    if (!name || name.tokenType() == TokEnum::THIS) return out;
    const Text spell = name.spell();
    const char* text = spell.data();
    const std::size_t len = spell.size();

    // 1. 语义分析进行中：作用域栈已经按源码顺序收好了局部变量和形参。
    // 绑定栈按内容查名字，变量引用不用每次驻留字符串。
    if (b && len) {
        if (sem::NameBind* found = sem::topBind(text, len)) {
            if (found->kind == sem::NameBind::Kind::Local && found->decl) {
                out.decl = found->decl;
                out.type = Type::fromToken(found->decl->type(), static_cast<int>(found->decl->dims().size()));
                out.kind = ResolvedVar::Kind::Local;
                return out;
            }
            if (found->kind == sem::NameBind::Kind::Param && found->fn) {
                out.kind = ResolvedVar::Kind::Param;
                out.fn = found->fn;
                out.paramIndex = found->paramIndex;
                out.type = found->fn->paramType(static_cast<size_t>(found->paramIndex));
                return out;
            }
        }
    }
    // 2. 沿块链回溯：类字段、外层局部，然后是本函数的形参。
    for (BlockExprNode* cur = b; cur; cur = cur->parent) {
        if (VarDeclarator* decl = cur->varTable.get(text, len)) {
            if (localVisibleAt(p ? p->lexer : nullptr, cur, decl, name)) {
                out.decl = decl;
                out.type = Type::fromToken(decl->type(), static_cast<int>(decl->dims().size()));
                out.kind = as<ObjectDeclaration>(cur) ? ResolvedVar::Kind::Field : ResolvedVar::Kind::Local;
                return out;
            }
        }
        if (auto fn = as<FunctionDeclaration>(cur)) {
            for (size_t i = 0; i < fn->nparams; ++i) {
                if (*fn->params[i].name == spell) {
                    out.kind = ResolvedVar::Kind::Param;
                    out.fn = fn;
                    out.paramIndex = static_cast<int>(i);
                    out.type = fn->paramType(i);
                    return out;
                }
            }
        }
    }
    // 3. 文件级全局变量。
    if (p) {
        if (VarDeclarator* g = p->varTable.get(text, len)) {
            out.kind = ResolvedVar::Kind::Global;
            out.decl = g;
            out.type = Type::fromToken(g->type(), static_cast<int>(g->dims().size()));
            return out;
        }
    }
    // 4. 没有任何变量占用这个名字时，true/false 才是布尔字面量。
    if (spell == "true" || spell == "false") {
        out.kind = ResolvedVar::Kind::BoolLiteral;
        out.boolValue = spell == "true";
        out.type = Type::boolean();
    }
    return out;
}

// 只要带声明的变量。形参和字面 true/false 没有 VarDeclarator，返回空。
// switch 的 case 用这个函数，所以形参常量不会被当成 case 常量。
VarDeclarator* lookupVariableDecl(Parser* p, BlockExprNode* b, Loc name) {
    ResolvedVar found = resolveVar(p, b, name);
    if (found.kind == ResolvedVar::Kind::Param || found.kind == ResolvedVar::Kind::BoolLiteral) return nullptr;
    return found.decl;
}

// 名字的类型。字面 true/false 不算变量，调用方要自己识别布尔字面量。
Type lookupVariable(Parser* p, BlockExprNode* b, Loc name) {
    ResolvedVar found = resolveVar(p, b, name);
    if (found.kind == ResolvedVar::Kind::None || found.kind == ResolvedVar::Kind::BoolLiteral) return Type::none();
    return found.type;
}

VarDeclarator* lookupField(Parser* p, const Type& objectType, const char* member, size_t memberLen) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        if (VarDeclarator* found = cls->varTable.get(member, memberLen)) return found;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return nullptr;
}

// 方法在表里的键是「类名::方法名」。调用方给的是字符串，这里拼到栈缓冲里按字节查，
// 不构造 std::string、不驻留，也不为每一层继承重新分配。
static void methodKey(const ObjectDeclaration* cls, const char* member, size_t memberLen, std::string& out) {
    const Text name = cls->name().spell();
    out.assign(name.data(), name.size());
    out += "::";
    out.append(member, memberLen);
}

FunctionDeclaration* lookupMethod(Parser* p, const Type& objectType, const char* member, size_t memberLen) {
    ObjectDeclaration* cls = classOf(p, objectType);
    std::string key;
    key.reserve(memberLen + 24);
    while (cls) {
        methodKey(cls, member, memberLen, key);
        if (FunctionDeclaration* fn = p->funcTable.get(key.data(), key.size())) return fn;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return nullptr;
}

FunctionDeclaration* lookupFunction(Parser* p, const std::string& name) {
    if (!p) {
        return nullptr;
    }
    auto it = p->funcTable.find(name);
    if (it == p->funcTable.end()) {
        return nullptr;
    }
    return it->second;
}

ObjectDeclaration* fieldOwner(Parser* p, const Type& objectType, const char* member, size_t memberLen) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        if (cls->varTable.has(member, memberLen)) return cls;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return nullptr;
}

ObjectDeclaration* methodOwner(Parser* p, const Type& objectType, const char* member, size_t memberLen) {
    ObjectDeclaration* cls = classOf(p, objectType);
    std::string key;
    key.reserve(memberLen + 24);
    while (cls) {
        methodKey(cls, member, memberLen, key);
        if (p->funcTable.has(key.data(), key.size())) return cls;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return nullptr;
}

// private：只有声明类内部；protected：声明类及其子类内部；public：任何位置。
// 从 from 所在的类出发，能不能看见 owner 上这个访问级别的成员。
// public 到处可以。private 必须就在 owner 里。protected 可以在 owner 或其子类里。
bool canAccessMember(Parser* p, BlockExprNode* from, ObjectDeclaration* owner, Access access) {
    if (access == Access::Public || !owner) return true;
    ObjectDeclaration* here = enclosingClass(from);
    if (!here) return false;
    if (here == owner) return true;
    if (access == Access::Private) return false;
    return sameClassOrDerived(p, Type::object(owner->name().spell()), Type::object(here->name().spell()));
}

// 赋值左边必须是变量、字段、下标或切片。字面量、调用结果、this 都不行。
bool writableLocation(ExprNode* expr) {
    if (!expr) {
        return false;
    }
    if (auto var = as<VariableExpr>(expr)) {
        if (var->tokenType() == TokEnum::THIS) {
            return false;
        }
        const auto n = var->spell();
        if (n == "true" || n == "false") {
            // 名字解析已经按作用域定过性：有同名变量时绑定不是 BoolLiteral，
            // 这时它是可写变量；否则它只是字面量，不能赋值。
            return var->binding() != VariableExpr::Binding::BoolLiteral;
        }
        return true;
    }
    if (as<ArrayAccessExpr>(expr)) {
        return true;
    }
    if (as<MemberAccessExpr>(expr)) {
        return true;
    }
    return false;
}

bool parseIntegerLiteralValue(Loc token, std::uint64_t& value) {
    return parseIntegerLiteral(token, value);
}

Type typeOfNegatedLiteral(Loc token) {
    std::uint64_t magnitude = 0;
    if (!parseIntegerLiteral(token, magnitude)) {
        return Type::none();
    }
    if (magnitude <= 2147483648ull) {
        return Type::integer();
    }
    if (magnitude <= 9223372036854775808ull) {
        return Type::integer64();
    }
    return Type::unsignedInteger64();
}
