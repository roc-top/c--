// Type.cpp：类型系统实现
#include "Type.h"
#include "ExprNode.h"
#include "Parser.h"
#include "../lexer/Token.h"
#include <cstdint>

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

Type Type::fromToken(Token* token, int dimensions) {
    if (!token) {
        return none();
    }
    if (token->tokenType >= TokEnum::type_char && token->tokenType < TokEnum::type_end) {
        return primitive(token->tokenType, dimensions);
    }
    if (token->tokenType == TokEnum::IDENTIFIER) {
        return object(token->value, dimensions);
    }
    return none();
}

static bool parseIntegerLiteral(Token* token, std::uint64_t& value) {
    if (!token || token->value.empty()) {
        return false;
    }
    int base = 10;
    if (token->tokenType == TokEnum::NUM_BINARY) base = 2;
    else if (token->tokenType == TokEnum::NUM_OCTAL) base = 8;
    else if (token->tokenType == TokEnum::NUM_HEX) base = 16;
    else if (token->tokenType == TokEnum::NUM_DECIMAL || token->tokenType == TokEnum::NUM_INT) base = 10;
    else return false;
    try {
        size_t idx = 0;
        value = std::stoull(token->value, &idx, base);
        return idx == token->value.size();
    } catch (...) {
        return false;
    }
}

Type Type::fromLiteral(Token* token) {
    if (!token) {
        return none();
    }
    switch (token->tokenType) {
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
        case TokEnum::NUM_INT:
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
    std::string s = name.empty() ? "?" : name;
    for (int i = 0; i < dimensions; ++i) {
        s += "[]";
    }
    return s;
}

bool Type::isNull() const { return kind == TokEnum::NULL_VALUE && dimensions == 0; }
bool Type::isVar() const { return kind == TokEnum::type_var && dimensions == 0; }
bool Type::canBoxVar() const { return isNumeric() || isWchar() || isString(); }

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
bool Type::isPrimitive() const {
    return kind >= TokEnum::type_char && kind < TokEnum::type_end;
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

bool sameClassOrDerived(Parser* p, const Type& dst, const Type& src) {
    if (!dst.isClass() || !src.isClass()) {
        return false;
    }
    if (dst.name == src.name) {
        return true;
    }
    ObjectDeclaration* cls = classOf(p, src);
    while (cls && cls->extends) {
        if (cls->extends->value == dst.name) {
            return true;
        }
        auto it = p->classTable.find(cls->extends->value);
        if (it == p->classTable.end()) {
            break;
        }
        cls = it->second;
    }
    return false;
}

bool relatedObjects(Parser* p, const Type& a, const Type& b) {
    return sameClassOrDerived(p, a, b) || sameClassOrDerived(p, b, a);
}

bool assignable(Parser* p, const Type& dst, const Type& src) {
    if (dst.isNone() || src.isNone() || dst.isVoid() || src.isVoid()) {
        return false;
    }
    if (dst == src) {
        return true;
    }
    if (src.isNull()) return dst.isVar() || dst.isClass() || dst.isArray();
    if (dst.isVar() && src.canBoxVar()) return true;
    if (dst.isArray() || src.isArray()) {
        return dst == src;
    }
    if (dst.isClass() && src.isClass()) {
        return sameClassOrDerived(p, dst, src);
    }
    if (dst.isWchar() && src.isChar()) {
        return true;
    }
    if (dst.isChar() && src.isWchar()) {
        return false;
    }
    if (dst.isNumeric() && src.isNumeric()) {
        return true;
    }
    if (dst.isBool() && src.isBool()) {
        return true;
    }
    if (dst.isString() && src.isString()) {
        return true;
    }
    if (dst.isWchar() && src.isInteger() && !src.isChar() && !src.isBool()) {
        return false;
    }
    return false;
}

bool isConditionType(const Type& type) {
    if (type.isVoid() || type.isNone() || type.isArray()) {
        return false;
    }
    return type.isNumeric() || type.isBool() || type.isWchar() || type.isString() || type.isClass();
}

bool isConcatPiece(const Type& type) {
    if (type.isChar() || type.isClass() || type.isArray() || type.isVoid() || type.isNone()) {
        return false;
    }
    return type.isString() || type.isWchar() || type.isBool() || type.isNumeric();
}

ObjectDeclaration* enclosingClass(BlockExprNode* b) {
    while (b) {
        if (auto o = dynamic_cast<ObjectDeclaration*>(b)) {
            return o;
        }
        b = b->parent;
    }
    return nullptr;
}

FunctionDeclaration* enclosingFunction(BlockExprNode* b) {
    while (b) {
        if (auto f = dynamic_cast<FunctionDeclaration*>(b)) {
            return f;
        }
        b = b->parent;
    }
    return nullptr;
}

// 沿作用域链找变量声明；函数形参没有 VarDeclarator，返回空。
bool localVisibleAt(BlockExprNode* scope, VarDeclarator* decl, Token* use) {
    if (dynamic_cast<ObjectDeclaration*>(scope)) return true;
    if (!decl || !decl->name || !use || use->index == 0) return true;
    return decl->name->index < use->index;
}

VarDeclarator* lookupVariableDecl(Parser* p, BlockExprNode* b, Token* name) {
    if (!name) {
        return nullptr;
    }
    for (BlockExprNode* cur = b; cur; cur = cur->parent) {
        auto it = cur->varTable.find(name->value);
        if (it != cur->varTable.end() && it->second && localVisibleAt(cur, it->second, name)) {
            return it->second;
        }
        if (auto func = dynamic_cast<FunctionDeclaration*>(cur)) {
            for (const auto& param : func->paramOrder) {
                if (param.first == name->value) {
                    return nullptr;
                }
            }
        }
    }
    if (p) {
        auto git = p->varTable.find(name->value);
        if (git != p->varTable.end() && git->second) {
            return git->second;
        }
    }
    return nullptr;
}

Type lookupVariable(Parser* p, BlockExprNode* b, Token* name) {
    if (!name) {
        return Type::none();
    }
    BlockExprNode* cur = b;
    while (cur) {
        auto it = cur->varTable.find(name->value);
        if (it != cur->varTable.end() && it->second && localVisibleAt(cur, it->second, name)) {
            return Type::fromToken(it->second->type, static_cast<int>(it->second->dimensions.size()));
        }
        if (auto func = dynamic_cast<FunctionDeclaration*>(cur)) {
            for (size_t i = 0; i < func->paramOrder.size(); ++i) {
                if (func->paramOrder[i].first == name->value) {
                    return func->paramType(i);
                }
            }
        }
        cur = cur->parent;
    }
    if (p) {
        auto git = p->varTable.find(name->value);
        if (git != p->varTable.end() && git->second) {
            return Type::fromToken(git->second->type, static_cast<int>(git->second->dimensions.size()));
        }
    }
    return Type::none();
}

VarDeclarator* lookupField(Parser* p, const Type& objectType, const std::string& member) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        auto it = cls->varTable.find(member);
        if (it != cls->varTable.end()) {
            return it->second;
        }
        if (!cls->extends) {
            break;
        }
        auto next = p->classTable.find(cls->extends->value);
        if (next == p->classTable.end()) {
            break;
        }
        cls = next->second;
    }
    return nullptr;
}

FunctionDeclaration* lookupMethod(Parser* p, const Type& objectType, const std::string& member) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        auto it = p->funcTable.find(cls->name->value + "::" + member);
        if (it != p->funcTable.end()) {
            return it->second;
        }
        if (!cls->extends) {
            break;
        }
        auto next = p->classTable.find(cls->extends->value);
        if (next == p->classTable.end()) {
            break;
        }
        cls = next->second;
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

ObjectDeclaration* fieldOwner(Parser* p, const Type& objectType, const std::string& member) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        if (cls->varTable.count(member)) return cls;
        if (!cls->extends) break;
        auto next = p->classTable.find(cls->extends->value);
        if (next == p->classTable.end()) break;
        cls = next->second;
    }
    return nullptr;
}

ObjectDeclaration* methodOwner(Parser* p, const Type& objectType, const std::string& member) {
    ObjectDeclaration* cls = classOf(p, objectType);
    while (cls) {
        if (p->funcTable.count(cls->name->value + "::" + member)) return cls;
        if (!cls->extends) break;
        auto next = p->classTable.find(cls->extends->value);
        if (next == p->classTable.end()) break;
        cls = next->second;
    }
    return nullptr;
}

// private：只有声明类内部；protected：声明类及其子类内部；public：任何位置。
bool canAccessMember(Parser* p, BlockExprNode* from, ObjectDeclaration* owner, Access access) {
    if (access == Access::Public || !owner) return true;
    ObjectDeclaration* here = enclosingClass(from);
    if (!here) return false;
    if (here == owner) return true;
    if (access == Access::Private) return false;
    return sameClassOrDerived(p, Type::object(owner->name->value), Type::object(here->name->value));
}

bool writableLocation(ExprNode* expr) {
    if (!expr) {
        return false;
    }
    if (auto var = dynamic_cast<VariableExpr*>(expr)) {
        if (var->token->tokenType == TokEnum::THIS) {
            return false;
        }
        const auto& n = var->token->value;
        if (n == "true" || n == "false") {
            return lookupVariable(nullptr, nullptr, var->token).isNone() == false;
        }
        return true;
    }
    if (dynamic_cast<ArrayAccessExpr*>(expr)) {
        return true;
    }
    if (dynamic_cast<MemberAccessExpr*>(expr)) {
        return true;
    }
    return false;
}

bool parseIntegerLiteralValue(Token* token, std::uint64_t& value) {
    return parseIntegerLiteral(token, value);
}

Type typeOfNegatedLiteral(Token* token) {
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
