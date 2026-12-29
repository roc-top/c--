// Type.h：类型系统声明
// 语义分型：表达式类型、整数提升、通常算术转换与赋值兼容。
#ifndef parse__Type_h
#define parse__Type_h

#include "Names.h"
#include <cstdint>
#include <string>
#include <vector>
#include "../lexer/Token.h"

class Token;
class Lexer;
class Parser;
class BlockExprNode;
class ObjectDeclaration;
class FunctionDeclaration;
class VarDeclarator;
class ExprNode;

struct Type {
    // 名字指针放前面，整个类型是 16 字节，而不是把枚举放前面再补齐到 24。
    Name name;
    TokEnum kind = TokEnum::RESERVED;
    int dimensions = 0;

    static Type none();
    static Type voidType();
    static Type boolean();
    static Type character();
    static Type wideChar();
    static Type integer();
    static Type integer64();
    static Type unsignedInteger();
    static Type unsignedInteger64();
    static Type floating();
    static Type floating64();
    static Type str();
    static Type primitive(TokEnum kind, int dimensions = 0);
    static Type object(const std::string& className, int dimensions = 0);
    static Type function(const Type& ret, const std::vector<Type>& params);
    static Type fromToken(Loc token, int dimensions = 0);
    static Type fromLiteral(Loc token);

    std::string toString() const;
    bool isCptr() const;
    bool isNull() const;
    bool isVar() const;
    bool canBoxVar() const;
    bool isNone() const;
    bool isVoid() const;
    bool isBool() const;
    bool isChar() const;
    bool isWchar() const;
    bool isString() const;
    bool isInteger() const;
    bool isUnsigned() const;
    bool isFloat() const;
    bool isNumeric() const;
    bool isClass() const;
    bool isArray() const;
    bool isFunction() const;
    bool isPrimitive() const;
    Type fnReturn() const;
    std::vector<Type> fnParams() const;
    int integerBits() const;
    Type element() const;

    bool operator==(const Type& other) const;
    bool operator!=(const Type& other) const;
};

// 相同的类型在进程里只留一份。节点存指针，语句可以不写类型。
const Type* internType(const Type& type);

Type integerPromote(const Type& type);
Type usualArithmetic(const Type& left, const Type& right);
bool parseIntegerLiteralValue(Loc token, std::uint64_t& value);
Type typeOfNegatedLiteral(Loc token);
bool assignable(Parser* p, const Type& dst, const Type& src);
bool sameClassOrDerived(Parser* p, const Type& dst, const Type& src);
bool isConditionType(const Type& type);
bool isConcatPiece(const Type& type);
bool relatedObjects(Parser* p, const Type& a, const Type& b);

// 一个名字在作用域里指什么。局部、字段、形参、全局、字面 true/false 都从这里走。
// 形参会挡住外层同名变量。true/false 只有在没有任何变量用这个名字时才是字面量。
struct ResolvedVar {
    enum class Kind { None, Local, Field, Param, Global, BoolLiteral };
    Kind kind = Kind::None;
    VarDeclarator* decl = nullptr;
    FunctionDeclaration* fn = nullptr;
    int paramIndex = -1;
    Type type;
    bool boolValue = false;
};

ResolvedVar resolveVar(Parser* p, BlockExprNode* b, Loc name);

ObjectDeclaration* enclosingClass(BlockExprNode* b);
FunctionDeclaration* enclosingFunction(BlockExprNode* b);
// 局部变量必须在声明之后才能被名称查找命中；类字段不受源码位置限制。
bool localVisibleAt(Lexer* lexer, BlockExprNode* scope, VarDeclarator* decl, Loc use);
Type lookupVariable(Parser* p, BlockExprNode* b, Loc name);
VarDeclarator* lookupVariableDecl(Parser* p, BlockExprNode* b, Loc name);
VarDeclarator* lookupField(Parser* p, const Type& objectType, const char* member, size_t memberLen);
FunctionDeclaration* lookupMethod(Parser* p, const Type& objectType, const char* member, size_t memberLen);
// 成员名常常直接来自源码片段，用 Text 重载可以省掉一次 std::string 构造。
inline VarDeclarator* lookupField(Parser* p, const Type& t, const std::string& m) {
    return lookupField(p, t, m.data(), m.size());
}
inline VarDeclarator* lookupField(Parser* p, const Type& t, Text m) {
    return lookupField(p, t, m.data(), m.size());
}
inline FunctionDeclaration* lookupMethod(Parser* p, const Type& t, const std::string& m) {
    return lookupMethod(p, t, m.data(), m.size());
}
inline FunctionDeclaration* lookupMethod(Parser* p, const Type& t, Text m) {
    return lookupMethod(p, t, m.data(), m.size());
}
FunctionDeclaration* lookupFunction(Parser* p, const std::string& name);
bool writableLocation(ExprNode* expr);

// 访问控制：成员的声明类、以及 from 所在位置能否访问 access 级别的成员。
enum class Access;
ObjectDeclaration* fieldOwner(Parser* p, const Type& objectType, const char* member, size_t memberLen);
ObjectDeclaration* methodOwner(Parser* p, const Type& objectType, const char* member, size_t memberLen);
inline ObjectDeclaration* fieldOwner(Parser* p, const Type& t, const std::string& m) {
    return fieldOwner(p, t, m.data(), m.size());
}
inline ObjectDeclaration* fieldOwner(Parser* p, const Type& t, Text m) {
    return fieldOwner(p, t, m.data(), m.size());
}
inline ObjectDeclaration* methodOwner(Parser* p, const Type& t, const std::string& m) {
    return methodOwner(p, t, m.data(), m.size());
}
inline ObjectDeclaration* methodOwner(Parser* p, const Type& t, Text m) {
    return methodOwner(p, t, m.data(), m.size());
}
bool canAccessMember(Parser* p, BlockExprNode* from, ObjectDeclaration* owner, Access access);

#endif // 结束条件编译：parse__Type_h。
