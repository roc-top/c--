// Type.h：类型系统声明
// 语义分型：表达式类型、整数提升、通常算术转换与赋值兼容。
#ifndef parse__Type_h
#define parse__Type_h

#include <cstdint>
#include <string>
#include "../lexer/TokEnum.h"

class Token;
class Parser;
class BlockExprNode;
class ObjectDeclaration;
class FunctionDeclaration;
class VarDeclarator;
class ExprNode;

struct Type {
    TokEnum kind = TokEnum::RESERVED;
    std::string name;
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
    static Type fromToken(Token* token, int dimensions = 0);
    static Type fromLiteral(Token* token);

    std::string toString() const;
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
    bool isPrimitive() const;
    int integerBits() const;
    Type element() const;

    bool operator==(const Type& other) const;
    bool operator!=(const Type& other) const;
};

Type integerPromote(const Type& type);
Type usualArithmetic(const Type& left, const Type& right);
bool parseIntegerLiteralValue(Token* token, std::uint64_t& value);
Type typeOfNegatedLiteral(Token* token);
bool assignable(Parser* p, const Type& dst, const Type& src);
bool sameClassOrDerived(Parser* p, const Type& dst, const Type& src);
bool isConditionType(const Type& type);
bool isConcatPiece(const Type& type);
bool relatedObjects(Parser* p, const Type& a, const Type& b);

ObjectDeclaration* enclosingClass(BlockExprNode* b);
FunctionDeclaration* enclosingFunction(BlockExprNode* b);
// 局部变量必须在声明之后才能被名称查找命中；类字段不受源码位置限制。
bool localVisibleAt(BlockExprNode* scope, VarDeclarator* decl, Token* use);
Type lookupVariable(Parser* p, BlockExprNode* b, Token* name);
VarDeclarator* lookupVariableDecl(Parser* p, BlockExprNode* b, Token* name);
VarDeclarator* lookupField(Parser* p, const Type& objectType, const std::string& member);
FunctionDeclaration* lookupMethod(Parser* p, const Type& objectType, const std::string& member);
FunctionDeclaration* lookupFunction(Parser* p, const std::string& name);
bool writableLocation(ExprNode* expr);

// 访问控制：成员的声明类、以及 from 所在位置能否访问 access 级别的成员。
enum class Access;
ObjectDeclaration* fieldOwner(Parser* p, const Type& objectType, const std::string& member);
ObjectDeclaration* methodOwner(Parser* p, const Type& objectType, const std::string& member);
bool canAccessMember(Parser* p, BlockExprNode* from, ObjectDeclaration* owner, Access access);

#endif // 结束条件编译：parse__Type_h。
