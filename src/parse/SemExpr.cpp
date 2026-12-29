#include "Sem.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include <cmath>
#include <unordered_set>

// 表达式的类型。
using namespace sem;

// 二元运算的类型。赋值类运算符的结果是左边的类型。
// 数组字面量只能出现在 = 的右边，+= 这类复合赋值不行。
// a[] = v 和 a[lo:hi] = v 只接受 =，字符串不能做切片赋值，也不能改下标。
// length、capacity、byteLength 是只读属性。
Type BinaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    // 深度守卫在 ExprNode::keepType 里统一加（见 ExprNode.h），
    // 覆盖二元链、成员链、下标链与调用链。
    const TokEnum op = opKind();
    // 普通整数运算不进后面那条同时处理数组、切片和成员的路径。
    if (op == TokEnum::ADD || op == TokEnum::MIN || op == TokEnum::MUL || op == TokEnum::DIV || op == TokEnum::MOD) {
        // 只给局部变量的普通运算走捷径。常量表达式仍走完整检查，才能报溢出。
        if (auto var = as<VariableExpr>(left)) {
            Type leftType = left->keepType(p, b);
            if ((var->binding() == VariableExpr::Binding::Local || var->binding() == VariableExpr::Binding::Param)
                && !(var->decl && var->decl->isConst)
                && leftType.dimensions == 0 && leftType.kind == TokEnum::type_int) {
                Type rightType = right->keepType(p, b);
                if (rightType.dimensions == 0 && rightType.kind == TokEnum::type_int)
                    return Type::integer();
            }
        }
    }
    if (op == TokEnum::ASSIGN) {
        if (auto var = as<VariableExpr>(left)) {
            Type leftType = left->keepType(p, b);
            if (!as<ArrayLiteralExpr>(right) && leftType.dimensions == 0 && leftType.kind == TokEnum::type_int
                && var->binding() == VariableExpr::Binding::Local) {
                Type rightType = right->keepType(p, b);
                if (rightType.dimensions == 0 && rightType.kind == TokEnum::type_int) {
                    require(p, opLoc(), writableLocation(left), "赋值左侧需要可写位置");
                    return leftType;
                }
            }
        }
    }
    Type leftType = left->keepType(p, b);
    auto* rightList = as<ArrayLiteralExpr>(right);
    if (rightList) {
        require(p, opLoc(), op == TokEnum::ASSIGN, "数组字面量只能用于声明初始化或 = 赋值");
    }
    if (op == TokEnum::ASSIGN && !rightList) applyExpected(right, leftType);
    Type rightType = rightList ? Type::none() : right->keepType(p, b);

    if (Token::getAssignment(opKind())) {
        if (as<ArrayAppendExpr>(left) || as<ArraySliceExpr>(left)) {
            require(p, opLoc(), !(as<ArraySliceExpr>(left) && leftType.isString()), "字符串不支持切片赋值");
            require(p, opLoc(), op == TokEnum::ASSIGN,
                    as<ArrayAppendExpr>(left) ? "追加写法 a[] 只支持 = 赋值" : "切片赋值只支持 =");
            if (rightList) {
                checkLiteralInit(p, b, rightList, leftType, opLoc());
            } else {
                checkAssignable(p, opLoc(), leftType, rightType, "赋值");
            }
            return leftType;
        }
        if (auto m = as<MemberAccessExpr>(left)) {
            Type recv = m->opKind() == TokEnum::FIND_STATIC ? Type::none() : m->object->keepType(p, b);
            require(p, opLoc(), !(recv.isArray() && (m->memberName().spell() == "length" || m->memberName().spell() == "capacity")),
                    "数组的 length 和 capacity 是只读属性");
            require(p, opLoc(), !(recv.isString() && (m->memberName().spell() == "length" || m->memberName().spell() == "byteLength")),
                    "字符串的 length 和 byteLength 是只读属性");
        }
        if (auto var = as<VariableExpr>(left)) {
            if ((var->spell() == "true" || var->spell() == "false")
                && lookupVariable(p, b, var->loc()).isNone()) {
                throw ParseException(p->lexer, opLoc(), "不能给 true/false 赋值");
            }
            if (var->tokenType() == TokEnum::THIS) {
                throw ParseException(p->lexer, opLoc(), "不能给 this 赋值");
            }
        }
        require(p, opLoc(), writableLocation(left), "赋值左侧需要可写位置");
        if (auto access = as<ArrayAccessExpr>(left)) {
            Type arr = access->array->keepType(p, b);
            require(p, opLoc(), !arr.isString(), "字符串不支持按下标修改");
        }
        if (op == TokEnum::ASSIGN) {
            if (rightList) {
                if (leftType.isVar()) {
                    // var x = [1, 2]：字面量建成 var[]，再装进 var 盒子。
                    Type arr = Type::primitive(TokEnum::type_var, 1);
                    checkLiteralInit(p, b, rightList, arr, opLoc());
                } else {
                    checkLiteralInit(p, b, rightList, leftType, opLoc());
                }
            } else {
                checkAssignable(p, opLoc(), leftType, rightType, "赋值");
            }
            return leftType;
        }
        if (op == TokEnum::TILDE_ASS) {
            require(p, opLoc(), leftType.isString() || leftType.isArray(),
                    "拼接赋值左侧需要 string 或数组");
            if (leftType.isArray()) {
                require(p, opLoc(), leftType == rightType, "数组合并要求两边类型相同");
            } else {
                requireIf(p, opLoc(), isConcatPiece(rightType),
                          [&] { return "不能把 " + rightType.toString() + " 拼接到 string"; });
            }
            return leftType;
        }
        // 有 var 时，运算在运行时按 C 的提升规则做，再按左边的静态类型写回。
        // var 写回后留下提升结果；int8 写回时再截断成 int8。
        if (leftType.isVar() || rightType.isVar()) {
            const bool shift = op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS;
            const bool bitwise = shift || op == TokEnum::AND_ASS || op == TokEnum::OR_ASS ||
                                 op == TokEnum::XOR_ASS || op == TokEnum::MOD_ASS;
            auto sideOk = [&](const Type& side, bool integerOnly) {
                if (side.isVar()) return;
                if (integerOnly) {
                    require(p, opLoc(), side.isInteger() && !side.isWchar(),
                            "位运算复合赋值需要整数类型");
                } else {
                    require(p, opLoc(), side.isNumeric() && !side.isArray() && !side.isWchar(),
                            "算术复合赋值需要数值类型");
                }
            };
            sideOk(leftType, bitwise);
            sideOk(rightType, bitwise);
            if (shift && !leftType.isVar()) checkShiftAmount(p, leftType, right);
            return leftType;
        }
        Type computed;
        if (op == TokEnum::ADD_ASS || op == TokEnum::MIN_ASS || op == TokEnum::MUL_ASS || op == TokEnum::DIV_ASS) {
            require(p, opLoc(), leftType.isNumeric() && rightType.isNumeric() && !leftType.isArray(),
                    "算术复合赋值需要数值类型");
            computed = usualArithmetic(leftType, rightType);
        } else {
            require(p, opLoc(), leftType.isInteger() && rightType.isInteger(),
                    "位运算复合赋值需要整数类型");
            if (op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS) {
                computed = integerPromote(leftType);
                checkShiftAmount(p, leftType, right);
            } else {
                computed = usualArithmetic(leftType, rightType);
            }
        }
        (void)computed;
        return leftType;
    }

    if (leftType.isNull() || rightType.isNull()) {
        Type other = leftType.isNull() ? rightType : leftType;
        require(p,opLoc(),(op == TokEnum::EQ || op == TokEnum::NOT_EQ) &&
                (other.isNull() || other.isVar() || other.isClass() || other.isArray() || other.isCptr() || other.isFunction()),
                "null 只能与 var 或引用类型进行相等比较");
        return Type::boolean();
    }
    // var 参与运算：不必先写 (T)v。
    // 比较结果是 bool。算术、按位、一元运算的静态类型仍是 var，
    // 具体标签在运行时按 C 的整数提升决定。移位结果只看左边：
    // 左边是静态类型时，结果就是它提升后的类型。
    const bool leftVar = leftType.isVar();
    const bool rightVar = rightType.isVar();
    if (leftVar || rightVar) {
        if (op == TokEnum::EQ || op == TokEnum::NOT_EQ) {
            if (!(leftVar && rightVar)) {
                require(p, opLoc(),
                        (leftVar && (rightType.isNumeric() || rightType.isWchar() || rightType.isString() ||
                                     rightType.isBool() || rightType.isClass() || rightType.isArray())) ||
                        (rightVar && (leftType.isNumeric() || leftType.isWchar() || leftType.isString() ||
                                      leftType.isBool() || leftType.isClass() || leftType.isArray())),
                        "var 只能与标量、string、类或数组做相等比较");
            }
            return Type::boolean();
        }
        if (op == TokEnum::TILDE) {
            require(p, opLoc(),
                    (leftVar || isConcatPiece(leftType)) && (rightVar || isConcatPiece(rightType)),
                    "拼接操作数不支持该类型");
            return Type::str();
        }
        if (op == TokEnum::AND_AND || op == TokEnum::OR_OR) {
            require(p, opLoc(), isConditionType(leftType) && isConditionType(rightType),
                    "逻辑运算需要可判断真假的操作数");
            return Type::boolean();
        }
        if (op == TokEnum::LT || op == TokEnum::LE || op == TokEnum::GT || op == TokEnum::GE) {
            if (!(leftVar && rightVar)) {
                Type concrete = leftVar ? rightType : leftType;
                require(p, opLoc(), concrete.isNumeric() || concrete.isWchar(),
                        "var 与非数值类型的运算需要先断言");
            }
            return Type::boolean();
        }
        if (op == TokEnum::SH_L || op == TokEnum::SH_R) {
            if (!leftType.isVar()) {
                require(p, opLoc(), leftType.isInteger() && !leftType.isWchar(), "移位需要整数操作数");
                if (!rightType.isVar()) {
                    require(p, opLoc(), rightType.isInteger() && !rightType.isWchar(),
                            "移位需要整数操作数");
                }
                checkShiftAmount(p, leftType, right);
                return integerPromote(leftType);
            }
            if (!rightType.isVar()) {
                require(p, opLoc(), rightType.isInteger() && !rightType.isWchar(),
                        "移位需要整数操作数");
            }
            return Type::primitive(TokEnum::type_var);
        }
        if (!(leftVar && rightVar)) {
            Type concrete = leftVar ? rightType : leftType;
            const bool bitwise = op == TokEnum::AND || op == TokEnum::OR || op == TokEnum::XOR ||
                                 op == TokEnum::MOD;
            if (bitwise) {
                require(p, opLoc(), concrete.isInteger() && !concrete.isWchar(),
                        opSpell() + " 需要整数操作数");
            } else {
                require(p, opLoc(), concrete.isNumeric() && !concrete.isWchar() && !concrete.isArray(),
                        "var 与非数值类型的运算需要先断言");
            }
        }
        return Type::primitive(TokEnum::type_var);
    }

    if (op == TokEnum::TILDE) {
        if (leftType.isArray() || rightType.isArray()) {
            require(p, opLoc(), leftType == rightType && leftType.isArray(),
                    "数组合并要求两边是相同的数组类型");
            return leftType;
        }
        requireIf(p, opLoc(), isConcatPiece(leftType) && isConcatPiece(rightType),
                  [&] { return "拼接不支持 " + leftType.toString() + " ~ " + rightType.toString(); });
        return Type::str();
    }

    if (op == TokEnum::AND_AND || op == TokEnum::OR_OR) {
        require(p, opLoc(), isConditionType(leftType) && isConditionType(rightType),
                "逻辑运算需要可判断真假的操作数");
        return Type::boolean();
    }

    if (op == TokEnum::EQ || op == TokEnum::NOT_EQ) {
        require(p, opLoc(), !leftType.isVoid() && !rightType.isVoid(), "相等比较不能使用 void 值");
        if (leftType.isClass() && rightType.isClass()) {
            require(p, opLoc(), relatedObjects(p, leftType, rightType),
                    "对象比较需要相同或存在继承关系的类型");
            return Type::boolean();
        }
        if (leftType.isString() && rightType.isString()) {
            return Type::boolean();
        }
        if (leftType.isWchar() && rightType.isWchar()) {
            return Type::boolean();
        }
        if (leftType.isWchar() && rightType.isChar()) {
            return Type::boolean();
        }
        if (leftType.isChar() && rightType.isWchar()) {
            return Type::boolean();
        }
        if (leftType.isNumeric() && rightType.isNumeric()) {
            return Type::boolean();
        }
        require(p, opLoc(), leftType == rightType, "相等比较类型不兼容");
        return Type::boolean();
    }

    if (op == TokEnum::LT || op == TokEnum::GT || op == TokEnum::LE || op == TokEnum::GE) {
        if (leftType.isString() && rightType.isString()) {
            return Type::boolean();
        }
        if ((leftType.isWchar() || leftType.isChar()) && (rightType.isWchar() || rightType.isChar())) {
            return Type::boolean();
        }
        require(p, opLoc(), leftType.isNumeric() && rightType.isNumeric(),
                "关系比较需要数值或字符串");
        return Type::boolean();
    }

    if (op == TokEnum::SH_L || op == TokEnum::SH_R) {
        require(p, opLoc(), leftType.isInteger() && rightType.isInteger(), "移位需要整数操作数");
        require(p, opLoc(), !leftType.isWchar() && !rightType.isWchar(), "wchar 不参与移位");
        checkShiftAmount(p, leftType, right);
        checkConstArithmetic(p, this);
        return integerPromote(leftType);
    }

    if (op == TokEnum::MOD || op == TokEnum::AND || op == TokEnum::OR || op == TokEnum::XOR) {
        require(p, opLoc(), leftType.isInteger() && rightType.isInteger(),
                opSpell() + " 需要整数操作数");
        checkConstArithmetic(p, this);
        return usualArithmetic(leftType, rightType);
    }

    requireIf(p, opLoc(), leftType.isNumeric() && rightType.isNumeric(),
              [&] { return "算术运算需要数值类型，得到 " + leftType.toString() + " 与 " + rightType.toString(); });
    require(p, opLoc(), !leftType.isWchar() && !rightType.isWchar(), "wchar 不隐式参与整数算术");
    checkConstArithmetic(p, this);
    return usualArithmetic(leftType, rightType);
}
bool BinaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}
// 一个名字是什么。由近到远：局部或字段、形参、全局，最后才是字面 true/false。
// 这里自己走作用域，因为除了类型还要写下绑定，后面生成代码靠绑定知道去栈上还是去字段。
// 和 lookupVariable 的差别：那边只返回类型，形参也能返回类型；这边还要记下是第几个形参。
Type VariableExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (tokenType() == TokEnum::THIS) {
        auto fn = enclosingFunction(b);
        while (fn && fn->isLambda) fn = enclosingFunction(fn->parent);
        require(p, loc(), fn != nullptr, "this 只能用在方法中");
        require(p, loc(), !fn->isStatic, "静态方法没有 this");
        auto cls = enclosingClass(b);
        require(p, loc(), cls != nullptr, "this 只能用在实例方法中");
        setBinding(Binding::This);
        noteThisCapture(p);
        return Type::object(cls->name().spell());
    }
    // 名字解析规则只写在 resolveVar 里，这里只负责把结果记到节点上。
    const ResolvedVar found = resolveVar(p, b, loc());
    switch (found.kind) {
        case ResolvedVar::Kind::Local:
        case ResolvedVar::Kind::Field:
            decl = found.decl;
            setBinding(found.kind == ResolvedVar::Kind::Field ? Binding::Field : Binding::Local);
            p->noteVarUsed(found.decl);
            if (found.kind == ResolvedVar::Kind::Local) noteCapture(p, b, found);
            return found.type;
        case ResolvedVar::Kind::Param:
            decl = nullptr;
            setBinding(Binding::Param);
            paramIndex = static_cast<uint16_t>(found.paramIndex);
            paramFn = found.fn;
            noteCapture(p, b, found);
            return found.type;
        case ResolvedVar::Kind::Global:
            decl = found.decl;
            setBinding(Binding::Global);
            return found.type;
        case ResolvedVar::Kind::BoolLiteral:
            setBinding(Binding::BoolLiteral);
            setBoolValue(found.boolValue);
            return found.type;
        case ResolvedVar::Kind::None:
            break;
    }
    // 名字就在节点上，必须带进诊断：拼写错误时用户最需要看到自己拼成了什么，
    // 所以这里的措辞要和「未声明的函数 xxx」保持一致。
    // 再给一个最接近的可见名字，拼错时能直接看出差在哪。
    {
        std::string msg = "未声明的变量 " + loc().spell().str();
        std::vector<const std::string*> candidates;
        for (BlockExprNode* cur = b; cur; cur = cur->parent) {
            for (const auto& item : cur->varTable)
                if (item.first) candidates.push_back(item.first);
            if (auto fn = as<FunctionDeclaration>(cur)) {
                for (size_t i = 0; i < fn->nparams; ++i)
                    if (fn->params[i].name) candidates.push_back(fn->params[i].name);
            }
        }
        if (p) {
            for (const auto& item : p->varTable)
                if (item.first) candidates.push_back(item.first);
        }
        // 名字其实是类名时，最可能的原因是用户把静态成员写成了 `C.member`。
        // 静态成员要用 `C::member`，但 `.` 在词法上是合法的成员访问，所以
        // 会走到「变量 C 未声明」这条分支。直接点明正确写法，比让用户
        // 以为类没定义要好。C.member 里 member 是变量时也走这里。
        {
            const std::string spelled = loc().spell().str();
            if (p && !spelled.empty() &&
                p->classTable.get(spelled) != nullptr) {
                require(p, loc(), false,
                        spelled + " 是类名，静态成员要写成 " + spelled +
                        "::成员名（点号只用于实例成员，例如 obj.字段）");
            }
        }
        const std::string guess = sem::suggestName(loc().spell().str(), candidates);
        if (!guess.empty()) msg += "（是否想写 " + guess + "？）";
        require(p, loc(), false, msg);
    }
    return Type::none();
}
bool VariableExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

Type LiteralExpr::inferType(Parser* p, BlockExprNode* b) const {
    (void)b;
    if (tokenType() == TokEnum::NUM_DOUBLE) {
        try {
            size_t idx = 0;
            double v = std::stod(spell(), &idx);
            if (idx != spell().size() || !std::isfinite(v)) {
                throw std::runtime_error("bad");
            }
        } catch (...) {
            throw ParseException(p->lexer, loc(), "无法表示为有限 double 的字面量");
        }
        return Type::floating64();
    }
    if (tokenType() == TokEnum::NUM_DECIMAL || tokenType() == TokEnum::NUM_BINARY
        || tokenType() == TokEnum::NUM_OCTAL || tokenType() == TokEnum::NUM_HEX) {
        std::uint64_t value = 0;
        require(p, loc(), parseIntegerLiteralValue(loc(), value), "整数字面量超出 uint64 范围");
    }
    Type t = Type::fromLiteral(loc());
    require(p, loc(), !t.isNone(), "无法识别的字面量类型");
    return t;
}
bool LiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 前缀 ! ~ + - ++ --。负号加在整数字面量上时，按这个字面量自己的宽度解释，不先提升。
//   -2147483648    是 int 的最小值，不是「先把 2147483648 当成 int 再取负」
// ++ 和 -- 只能作用在数值变量上，wchar 不行。
Type UnaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    const TokEnum op = opKind();
    if (op == TokEnum::MIN && isIntegerLiteral(operand)) {
        auto lit = static_cast<LiteralExpr*>(operand);
        std::uint64_t mag = 0;
        require(p, lit->loc(), parseIntegerLiteralValue(lit->loc(), mag), "整数字面量超出 uint64 范围");
        Type t = typeOfNegatedLiteral(lit->loc());
        require(p, opLoc(), !t.isNone(), "无法对字面量取负");
        return t;
    }
    Type t = operand->keepType(p, b);
    if (t.isVar() && (op == TokEnum::TILDE || op == TokEnum::ADD || op == TokEnum::MIN)) {
        return Type::primitive(TokEnum::type_var);
    }
    if (op == TokEnum::NOT) {
        require(p, opLoc(), isConditionType(t), "逻辑非需要可判断真假的操作数");
        return Type::boolean();
    }
    if (op == TokEnum::TILDE) {
        require(p, opLoc(), t.isInteger(), "按位取反需要整数");
        checkConstArithmetic(p, this);
        return integerPromote(t);
    }
    if (op == TokEnum::ADD || op == TokEnum::MIN) {
        require(p, opLoc(), t.isNumeric(), "正负号需要数值类型");
        checkConstArithmetic(p, this);
        if (t.isFloat()) {
            return t.kind == TokEnum::type_double ? Type::floating64() : Type::floating();
        }
        return integerPromote(t);
    }
    if (op == TokEnum::ADD_ADD || op == TokEnum::MIN_MIN) {
        require(p, opLoc(), writableLocation(operand), "自增或自减需要可写变量");
        require(p, opLoc(), t.isVar() || (t.isNumeric() && !t.isWchar()), "wchar 不支持自增减");
        return t;
    }
    throw ParseException(p->lexer, opLoc(), "无法识别的一元运算");
}
bool UnaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 名字以 __ 开头、对应运行时入口的函数，只有标准库源文件可以调用。
static void checkIntrinsic(Parser* p, Loc at, FunctionDeclaration* fn) {
    require(p, at, !fn->intrinsic || p->isStd, "内部函数 " + fn->name().spell() + " 只能在标准库中使用");
}

// 沿继承链收集「最先声明该方法名的那一层」上的重载。
// 基类同签名方法是覆写关系，不能和子类同名方法一起当重载候选。
static void collectMethodOverloads(Parser* p, ObjectDeclaration* start, const std::string& name,
                                   bool wantStatic, std::vector<FunctionDeclaration*>& cands) {
    std::unordered_set<ObjectDeclaration*> visited;
    for (ObjectDeclaration* cls = start; cls; ) {
        if (!visited.insert(cls).second) break;
        std::string ck = cls->name().spell().str() + "::" + name;
        auto it = p->overloads.find(ck);
        if (it != p->overloads.end()) {
            for (FunctionDeclaration* fn : it->second)
                if (fn->isStatic == wantStatic) cands.push_back(fn);
        } else if (FunctionDeclaration* fn = p->funcTable.get(ck)) {
            if (fn->isStatic == wantStatic) cands.push_back(fn);
        }
        if (!cands.empty()) break;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
}

static ObjectDeclaration* ownerOfMethod(FunctionDeclaration* method) {
    if (!method) return nullptr;
    if (method->owner) return method->owner;
    return enclosingClass(method->parent);
}

// 调用分成四种，结果写在 target 上。
//   f(1)         自由函数
//   o.m(1)       对象方法
//   C::m(1)      静态方法
//   o.f(1)       没有这个方法时，试着当成自由函数 f(o, 1)，这就是 UFCS
//   a.dup()      数组或字符串的复制，不是普通方法
Type CallExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (auto member = as<MemberAccessExpr>(callee)) {
        const Text nameText = member->memberName().spell();
        const std::string name = nameText.str();
        if (member->opKind() == TokEnum::FIND_STATIC) {
            // 类名::静态方法(...)
            auto cls = as<VariableExpr>(member->object);
            require(p, member->opLoc(), cls != nullptr, "静态调用需要类名");
            require(p, cls->loc(), hasClass(p, cls->spell()), "未声明的类 " + cls->spell());
            FunctionDeclaration* method = lookupMethod(p, Type::object(cls->spell()), name);
            require(p, member->memberName(), method != nullptr, cls->spell() + " 没有方法 " + name);
            std::vector<FunctionDeclaration*> cands;
            collectMethodOverloads(p, p->classTable.get(cls->spell().data(), cls->spell().size()),
                                   name, true, cands);
            require(p, member->memberName(), !cands.empty(), "实例方法 " + name + " 需要通过对象调用");
            method = resolveOverload(p, b, cands, arguments(), parenToken(), false, Type::none(),
                                     cls->spell() + "::" + name, argNames());
            checkAccess(p, b, member->memberName(), ownerOfMethod(method),
                        method->access, "方法 " + cls->spell() + "::" + name);
            target = Target::Function;
            function = method;
            return method->resultType();
        }
        Type recv = member->object->keepType(p, b);
        if (recv.isVar() && name == "keys") {
            require(p, parenToken(), arguments().empty(), "keys() 不接受参数");
            target = Target::DynKeys;
            return Type::primitive(TokEnum::type_string, 1);
        }
        if (recv.isVar() && name == "remove") {
            require(p, parenToken(), arguments().size() == 1, "remove 需要一个字符串键");
            if (hasNamedArgs()) {
                require(p, argNames()[0].named() ? argNames()[0].loc() : parenToken(),
                        !argNames()[0].named() || argNames()[0].spell() == "key",
                        "remove 的命名参数只能是 key");
                argNames()[0].slot = 0;
            }
            Type kt = arguments()[0]->keepType(p, b);
            require(p, parenToken(), kt.isString(), "remove 的键必须是 string");
            target = Target::DynRemove;
            return Type::voidType();
        }
        if ((recv.isArray() || recv.isString()) && name == "dup") {
            require(p, parenToken(), arguments().empty(), "dup() 不接受参数");
            target = Target::Dup;
            return recv;
        }
        if (recv.isString() && name == "byteAt") {
            require(p, parenToken(), arguments().size() == 1, "byteAt 需要一个下标");
            if (hasNamedArgs()) {
                require(p, argNames()[0].named() ? argNames()[0].loc() : parenToken(),
                        !argNames()[0].named() || argNames()[0].spell() == "index",
                        "byteAt 的命名参数只能是 index");
                argNames()[0].slot = 0;
            }
            Type idx = arguments()[0]->keepType(p, b);
            require(p, arguments().empty() ? parenToken() : exprToken(arguments()[0]),
                    idx.isInteger(), "byteAt 的下标必须是整数");
            target = Target::StringByteAt;
            return Type::character();
        }
        if (FunctionDeclaration* method = lookupMethod(p, recv, name)) {
            std::vector<FunctionDeclaration*> cands;
            ObjectDeclaration* cls = recv.isClass()
                ? p->classTable.get(recv.name.c_str(), recv.name.size()) : nullptr;
            collectMethodOverloads(p, cls, name, false, cands);
            require(p, member->memberName(), !cands.empty(),
                    "静态方法 " + name + " 需要通过类名调用(类名::方法)");
            method = resolveOverload(p, b, cands, arguments(), parenToken(), false, Type::none(),
                                     recv.name + "." + name, argNames());
            checkAccess(p, b, member->memberName(), ownerOfMethod(method), method->access,
                        "方法 " + recv.name + "." + name);
            target = Target::Method;
            function = method;
            return method->resultType();
        }
        // UFCS 规则 1：实例成员(含继承成员)优先；存在但不能按方法调用时直接报错，不回退到自由函数。
        if (recv.isClass() && lookupField(p, recv, name)) {
            throw ParseException(p->lexer, member->memberName(), "成员 " + name + " 是字段，不能按方法调用");
        }
        if (FunctionDeclaration* fn = lookupFunction(p, name)) {
            // UFCS 规则 4：自由函数名被局部变量、形参或字段遮蔽时拒绝。
            require(p, member->memberName(), lookupVariable(p, b, member->memberName()).isNone(),
                    "自由函数 " + name + " 被同名变量遮蔽，不能按 UFCS 调用");
            checkIntrinsic(p, member->memberName(), fn);
            std::vector<FunctionDeclaration*> cands;
            auto it = p->overloads.find(name);
            if (it != p->overloads.end()) cands = it->second;
            else cands.push_back(fn);
            fn = resolveOverload(p, b, cands, arguments(), parenToken(), true, recv, name, argNames());
            target = Target::Ufcs;
            function = fn;
            return fn->resultType();
        }
        // 给出最接近的方法名，拼错时能直接看出差在哪。
        // 候选来自接收者类型对应的类（沿继承链向上），以及同名自由函数。
        {
            std::string msg = "未找到方法 " + name;
            std::vector<const std::string*> candidates;
            std::vector<std::string> methodNames;
            if (recv.isClass()) {
                ObjectDeclaration* cls = p->classTable.get(recv.name.c_str(), recv.name.size());
                std::unordered_set<ObjectDeclaration*> visited;
                for (; cls && visited.insert(cls).second; ) {
                    // 类的方法以 FunctionDeclaration 的形式挂在 body 里，
                    // 名字用节点自己的 Loc 拼出临时串即可 —— 这里只在出错路径上，
                    // 不会影响正常编译的分配次数。
                    for (Node* member2 : cls->body) {
                        if (auto* m = as<FunctionDeclaration>(member2)) {
                            Loc n = m->name();
                            if (n) methodNames.push_back(n.spell().str());
                        }
                    }
                    if (!cls->baseClass) break;
                    cls = cls->baseClass;
                }
                for (const std::string& n : methodNames) candidates.push_back(&n);
            }
            for (const auto& item : p->funcTable)
                if (item.first) candidates.push_back(item.first);
            const std::string guess = sem::suggestName(name, candidates);
            if (!guess.empty()) msg += "（是否想写 " + guess + "？）";
            throw ParseException(p->lexer, member->memberName(), msg);
        }
    }
    auto callable = [&](const Type& ft) -> Type {
        require(p, parenToken(), ft.isFunction(), "只能调用函数或方法");
        require(p, parenToken(), !hasNamedArgs(), "通过函数值调用时暂不支持命名参数");
        std::vector<Type> pts = ft.fnParams();
        require(p, parenToken(), arguments().size() == pts.size(), "参数个数不匹配");
        for (uint32_t i = 0; i < arguments().size(); ++i) {
            applyExpected(arguments()[i], pts[i]);
            Type got = arguments()[i]->keepType(p, b);
            checkAssignable(p, parenToken(), pts[i], got, "参数");
        }
        target = Target::Indirect;
        function = nullptr;
        return ft.fnReturn();
    };
    if (!as<VariableExpr>(callee) || as<VariableExpr>(callee)->tokenType() == TokEnum::THIS) {
        return callable(callee->keepType(p, b));
    }
    auto var = as<VariableExpr>(callee);
    Type varType = lookupVariable(p, b, var->loc());
    if (varType.isFunction()) {
        var->keepType(p, b);
        return callable(varType);
    }
    FunctionDeclaration* fn = lookupFunction(p, var->spell());
    if (!fn) {
        std::string msg = "未声明的函数 " + var->spell();
        std::vector<const std::string*> candidates;
        for (const auto& item : p->funcTable)
            if (item.first) candidates.push_back(item.first);
        const std::string guess = sem::suggestName(var->spell(), candidates);
        if (!guess.empty()) msg += "（是否想写 " + guess + "？）";
        throw ParseException(p->lexer, var->loc(), msg);
    }
    checkIntrinsic(p, var->loc(), fn);
    std::vector<FunctionDeclaration*> cands;
    auto it = p->overloads.find(var->spell().str());
    if (it != p->overloads.end()) cands = it->second;
    else cands.push_back(fn);
    fn = resolveOverload(p, b, cands, arguments(), parenToken(), false, Type::none(),
                         var->spell().str(), argNames());
    target = Target::Function;
    function = fn;
    return fn->resultType();
}
bool CallExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// a[i]：数组元素、字符串码点，或动态对象的字符串键（结果为 var）。
Type ArrayAccessExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type arr = array->keepType(p, b);
    Type idx = index->keepType(p, b);
    if (arr.isVar()) {
        require(p, exprToken(index), idx.isString(), "动态对象下标键必须是 string");
        return Type::primitive(TokEnum::type_var);
    }
    require(p, exprToken(index), idx.isInteger(), "下标必须是整数");
    if (arr.isString()) {
        return Type::wideChar();
    }
    require(p, exprToken(array), arr.isArray(), arr.toString() + " 不能按下标访问");
    return arr.element();
}
bool ArrayAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// a[] 只能出现在 a[] = 值 的左边，表示追加。单独写 a[] 是错的。
Type ArrayAppendExpr::inferType(Parser* p, BlockExprNode* b) const {
    require(p, bracket(), assignTarget(), "追加写法 a[] 只能作为 = 赋值的左侧");
    Type arr = array->keepType(p, b);
    require(p, bracket(), arr.isArray(), arr.toString() + " 不能使用追加写法 a[]");
    require(p, bracket(), !knownFixedArray(array), "定长数组不能追加");
    return arr.element();
}
bool ArrayAppendExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// a[lo:hi] 作右值时得到同类型的新数组。两端都可以省略：省略 lo 从 0 开始，省略 hi 到 length。
// 作赋值左边时替换这一段，规则在二元赋值里。
Type ArraySliceExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type arr = array->keepType(p, b);
    require(p, bracket(), arr.isArray() || arr.isString(), arr.toString() + " 不能切片");
    for (ExprNode* e : {lo, hi}) {
        if (!e) continue;
        rejectLiteral(p, e, "切片端点");
        Type t = e->keepType(p, b);
        require(p, exprToken(e) ? exprToken(e) : bracket(), t.isInteger(), "切片端点必须是整数");
    }
    return arr;
}
bool ArraySliceExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 点出来的名字。数组有 length 和 capacity，字符串有 length 和 byteLength。
// 其余按字段找。C::f 是静态字段，o.f 是实例字段。方法调用不走这里，由 CallExpr 处理。
Type MemberAccessExpr::inferType(Parser* p, BlockExprNode* b) const {
    const bool viaClass = opKind() == TokEnum::FIND_STATIC;
    Type recv = viaClass ? Type::none() : object->keepType(p, b);   // 类名::成员 的类名不是表达式
    const Text name = memberName().spell();
    if (viaClass) {
        auto var = as<VariableExpr>(object);
        require(p, opLoc(), var != nullptr, "静态访问需要类名");
        Type cls = Type::object(var->spell());
        require(p, var->loc(), hasClass(p, var->spell()), "未声明的类 " + var->spell());
        recv = cls;
        setKind(Kind::StaticField);
    }
    if (recv.isArray() && name == "length") {
        setKind(Kind::ArrayLength);
        return Type::unsignedInteger64();
    }
    if (recv.isArray() && name == "capacity") {
        setKind(Kind::ArrayCapacity);
        return Type::unsignedInteger64();
    }
    if (recv.isString() && name == "length") {
        setKind(Kind::StringLength);
        return Type::integer();
    }
    if (recv.isString() && name == "byteLength") {
        setKind(Kind::StringByteLength);
        return Type::integer();
    }
    if (recv.isVar() && !viaClass) {
        setKind(Kind::DynField);
        return Type::primitive(TokEnum::type_var);
    }
    if (VarDeclarator* found = lookupField(p, recv, name)) {
        bool viaClassName = opKind() == TokEnum::FIND_STATIC;
        require(p, memberName(), found->isStatic == viaClassName,
                found->isStatic ? "静态字段 " + name + " 需要通过类名访问(类名::字段)"
                                : "实例字段 " + name + " 需要通过对象访问");
        checkAccess(p, b, memberName(), fieldOwner(p, recv, name), found->access,
                    "字段 " + recv.name + (viaClassName ? "::" : ".") + name);
        if (kind() == Kind::Unresolved) setKind(Kind::Field);
        field = found;
        owner = fieldOwner(p, recv, name);
        return Type::fromToken(found->type(), static_cast<int>(found->dims().size()));
    }
    if (lookupMethod(p, recv, name) || lookupFunction(p, name)) {
        throw ParseException(p->lexer, memberName(), "方法 " + name + " 需要通过调用使用");
    }
    throw ParseException(p->lexer, memberName(), recv.toString() + " 没有成员 " + name);
}
bool MemberAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// a++ 和 a--。静态数值写回原类型。var 写回提升后的结果，标签可以变。
Type PostfixExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type t = left->keepType(p, b);
    require(p, opLoc(), writableLocation(left), "自增或自减需要可写位置");
    if (auto access = as<ArrayAccessExpr>(left)) {
        Type arr = access->array->keepType(p, b);
        require(p, opLoc(), !arr.isString(), "字符串不支持按下标修改");
    }
    require(p, opLoc(), t.isVar() || (t.isNumeric() && !t.isWchar()), "wchar 不支持自增减");
    return t;
}
bool PostfixExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 条件 ? 真分支 : 假分支。两个分支的类型必须能统一：相同，或者数值能做通常算术转换。
// 一边是 null、另一边是类时，结果用类的类型。
Type TernaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    checkCondition(p, b, condition, exprToken(condition), "三元表达式");
    Type a = thenExpr->keepType(p, b);
    Type c = elseExpr->keepType(p, b);
    if (a.isNumeric() && c.isNumeric()) {
        return usualArithmetic(a, c);
    }
    if (a == c) {
        return a;
    }
    if (assignable(p, a, c)) {
        return a;
    }
    if (assignable(p, c, a)) {
        return c;
    }
    throw ParseException(p->lexer, exprToken(condition),
                         "三元表达式分支类型不兼容: " + a.toString() + " 与 " + c.toString());
}
bool TernaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 没有目标类型时，从元素推出数组类型。有声明类型时由 checkLiteralInit 覆盖这里的结果。
Type ArrayLiteralExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (elements().empty()) {
        return Type::none();
    }
    return unifyArrayElements(p, b, elements(), exprToken(elements()[0]));
}
bool ArrayLiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

Type ObjectLiteralExpr::inferType(Parser* p, BlockExprNode* b) const {
    std::vector<std::string> seen;
    for (uint32_t i = 0; i < n; ++i) {
        ObjectLitField& f = fields()[i];
        const std::string key = f.keyLoc().spell().str();
        for (const std::string& s : seen) {
            require(p, f.keyLoc(), s != key, "动态对象字面量重复键 \"" + key + "\"");
        }
        seen.push_back(key);
        if (auto* lit = as<ArrayLiteralExpr>(f.value)) {
            Type arr = Type::primitive(TokEnum::type_var, 1);
            checkLiteralInit(p, b, lit, arr, f.keyLoc());
        } else {
            Type vt = f.value->keepType(p, b);
            require(p, f.keyLoc(), vt.isNull() || vt.canBoxVar() || vt.isVar(),
                    "动态对象字段值不能包装为 var");
        }
    }
    return Type::primitive(TokEnum::type_var);
}
bool ObjectLiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}
// new 类名(实参)。类型用类声明的原名，不用别名的拼写。
// 构造方法选哪个见 resolveConstructor。选中之后再查它是不是静态、这里能不能访问。
Type NewExpr::inferType(Parser* p, BlockExprNode* b) const {
    require(p, constructorName(), hasClass(p, constructorName().spell()),
            "未声明的类 " + constructorName().spell());
    ObjectDeclaration* found = p->classTable.find(constructorName().spell())->second;
    cls = found;
    ctor = resolveConstructor(p, b, found, arguments(), constructorName(), argNames());
    if (ctor) {
        require(p, constructorName(), !ctor->isStatic, "构造方法 " + constructorName().spell() + " 不能是静态方法");
        checkAccess(p, b, constructorName(), found, ctor->access, "构造方法 " + constructorName().spell());
    } else if (sameClassOrDerived(p, Type::object("Exception"), Type::object(constructorName().spell()))) {
        // 异常类的隐式构造：可选的 message 字符串。
        require(p, constructorName(), arguments().size() <= 1,
                constructorName().spell() + " 最多接受一个 message 参数");
        if (arguments().size() == 1) {
            if (hasNamedArgs()) {
                require(p, argNames()[0].named() ? argNames()[0].loc() : constructorName(),
                        !argNames()[0].named() || argNames()[0].spell() == "message",
                        constructorName().spell() + " 的命名参数只能是 message");
                argNames()[0].slot = 0;
            }
            checkAssignable(p, constructorName(), Type::str(), arguments()[0]->keepType(p, b), "异常 message");
        }
    } else {
        require(p, constructorName(), arguments().empty(),
                constructorName().spell() + " 没有匹配的构造函数");
    }
    return Type::object(found->name().spell());
}
bool NewExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// 只认浮点字面量和它前面的负号。1.0 + 2.0 这种不算，避免把舍入误差当成超范围。
static bool constFloat(const ExprNode* e, double& out) {
    if (auto lit = as<LiteralExpr>(e)) {
        if (lit->tokenType() != TokEnum::NUM_DOUBLE) return false;
        out = std::stod(lit->spell());
        return true;
    }
    if (auto u = as<UnaryExpr>(e)) {
        if (u->opKind() != TokEnum::MIN) return false;
        if (!constFloat(u->operand, out)) return false;
        out = -out;
        return true;
    }
    return false;
}

// 浮点转整数向零截断。NaN、无穷大和超出目标整数范围的都不合法。
//   (int)1.9     常量 1，合法
//   (int8)200.0  200 放不进 int8，报超出范围
static bool floatFitsInt(double d, const Type& dst) {
    if (!(std::fabs(d) < 18446744073709551616.0)) return false;  // 2^64；同时拒绝 NaN
    const i128 t = static_cast<i128>(std::trunc(d));
    const int bits = dst.integerBits();
    const bool uns = dst.isUnsigned();
    const i128 lo = uns ? 0 : -(static_cast<i128>(1) << (bits - 1));
    const i128 hi = uns ? (static_cast<i128>(1) << bits) - 1 : (static_cast<i128>(1) << (bits - 1)) - 1;
    return t >= lo && t <= hi;
}

// wchar 的合法标量是 Unicode 码点：0 到 0x10FFFF，去掉代理项 U+D800 到 U+DFFF。
static bool validScalarValue(i128 v) {
    return v >= 0 && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF);
}

// (类型)表达式。数值之间可以转。常量浮点转整数、常量整数转 wchar 时，超出范围就报错。
// 类之间只有继承关系上的两者可以转。var 只能包装或断言标量和 string。
// null 只能转成 var 或引用类型。
Type TypeCastExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type dst = Type::fromToken(typeToken(), 0);
    require(p, typeToken(), !dst.isNone() && !dst.isVoid(), "无效的转换目标类型");
    if (dst.isClass() && !hasClass(p, dst.name)) {
        throw ParseException(p->lexer, typeToken(), "未声明的类型 " + dst.name);
    }
    Type src = expr->keepType(p, b);
    if (dst == src) { return dst; }
    if (src.isNull()) {
        require(p, typeToken(), dst.isVar() || dst.isClass() || dst.isCptr(), "null 只能转换为 var 或引用类型");
        return dst;
    }
    if (dst.isVar() || src.isVar()) {
        require(p, typeToken(), (dst.isVar() && src.canBoxVar()) || (src.isVar() && dst.canBoxVar()),
                "var 不支持该类型的包装或严格断言");
        return dst;
    }
    if (dst.isInteger() && src.isFloat()) {
        double d = 0;
        if (constFloat(expr, d) && !floatFitsInt(d, dst)) {
            throw ParseException(p->lexer, exprToken(expr),
                                 "常量浮点数超出 " + dst.toString() + " 的范围");
        }
    }
    if (dst.isNumeric() && src.isNumeric()) {
        return dst;
    }
    if (dst.isWchar() && src.isInteger()) {
        ConstInt c;
        if (constEval(p, expr, c) && !validScalarValue(c.v)) {
            throw ParseException(p->lexer, exprToken(expr),
                                 "常量 " + std::to_string(static_cast<long long>(c.v)) + " 不是合法的 wchar 标量");
        }
    }
    if (dst.isWchar() && (src.isInteger() || src.isChar() || src.isWchar())) {
        return dst;
    }
    if (dst.isInteger() && src.isWchar()) {
        return dst;
    }
    if (dst.isClass() && src.isClass()) {
        // 两个方向都合法：
        //   向上转换（目标是源的基类或同类）只换静态类型，零开销；
        //   向下转换（源是目标的基类）由 irgen 生成 cm_cast_check，
        //   运行时沿类描述的 base 链核对，不匹配抛 RuntimeError。
        if (relatedObjects(p, dst, src)) return dst;
    }
    throw ParseException(p->lexer, typeToken(),
                         "不能将 " + src.toString() + " 转换为 " + dst.toString());
}
bool TypeCastExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}
// var 左侧的分类名。同名类仍留给对象引用，例如 class integer 之后写 obj is integer。
static int varCategoryName(Loc target) {
    if (!target || target.tokenType() != TokEnum::IDENTIFIER) return 0;
    if (target.spell() == "integer") return 1;
    if (target.spell() == "floating") return 2;
    if (target.spell() == "numeric") return 3;
    return 0;
}

// x is T。左边是 var 时可以测标量、string、null，以及 integer / floating / numeric。
// 类和数组只允许 is null，或 is 有继承关系的类名。
Type TypeTestExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type source = value->keepType(p,b);
    if (varCategoryName(target())) {
        if (source.isVar()) return Type::boolean();
        if (!hasClass(p, target().spell())) {
            requireFail(p, target(), "is " + target().spell().str() + " 的左侧必须是 var");
        }
    }
    Type t = Type::fromToken(target());
    // obj is 类名：运行时读对象 word 0 的类描述，沿 base 链核验动态类型。
    // 空引用为 false；两个类必须有继承关系，否则结果恒假，编译期直接拒绝。
    if (t.isClass()) {
        require(p, target(), hasClass(p, t.name), "未声明的类型 " + t.name);
        require(p, target(), source.isClass() || source.isNull(),
                "is " + t.toString() + " 的左侧必须是对象引用");
        if (source.isClass()) {
            if (!relatedObjects(p, t, source)) {
                requireFail(p, target(),
                            "is 只适用于有继承关系的类型：" + source.toString() +
                                " 与 " + t.toString() + " 无关");
            }
        }
        return Type::boolean();
    }
    // is null：var、类、数组引用都可以测。
    require(p, target(), source.isVar() || (target().tokenType() == TokEnum::NULL_VALUE &&
            (source.isNull() || source.isClass() || source.isArray())),
            "is 的左侧必须是 var；引用类型仅支持 is null 或 is 类名");
    require(p, target(), target().tokenType() == TokEnum::NULL_VALUE || t.canBoxVar(),
            "is 仅支持标量、string、类名或 null");
    return Type::boolean();
}
bool TypeTestExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b); return true;
}

void sem::applyExpected(ExprNode* e, const Type& expected) {
    if (auto* lam = as<LambdaExpr>(e)) {
        if (expected.isFunction()) lam->expected = internType(expected);
    }
}

static FunctionDeclaration* ownerOfLocal(BlockExprNode* b, VarDeclarator* decl) {
    for (BlockExprNode* cur = b; cur; cur = cur->parent) {
        if (!decl) break;
        if (cur->varTable.get(decl->name().spell().data(), decl->name().spell().size()) == decl) {
            return enclosingFunction(cur);
        }
    }
    return enclosingFunction(b);
}

static bool lambdaInside(FunctionDeclaration* lam, FunctionDeclaration* owner) {
    if (!lam || !owner) return false;
    for (BlockExprNode* cur = lam->parent; cur; cur = cur->parent) {
        if (cur == owner) return true;
    }
    return false;
}

static void addCapture(Parser* p, FunctionDeclaration* lam, const Capture& cap) {
    for (uint16_t i = 0; i < lam->ncaptures; ++i) {
        const Capture& old = lam->captures[i];
        if (old.kind == cap.kind && old.decl == cap.decl && old.fn == cap.fn &&
            old.paramIndex == cap.paramIndex) {
            return;
        }
    }
    Capture* grown = p->pool.array<Capture>(lam->ncaptures + 1);
    for (uint16_t i = 0; i < lam->ncaptures; ++i) grown[i] = lam->captures[i];
    grown[lam->ncaptures] = cap;
    lam->captures = grown;
    lam->ncaptures = static_cast<uint16_t>(lam->ncaptures + 1);
    if (cap.kind == Capture::Local && cap.decl) cap.decl->captured = 1;
    if (cap.kind == Capture::Param && cap.fn) cap.fn->params[cap.paramIndex].captured = 1;
    if (cap.kind == Capture::This) lam->capturesThis = 1;
}

void sem::noteCapture(Parser* p, BlockExprNode* b, const ResolvedVar& found) {
    if (!p || p->lambdaStack.empty()) return;
    FunctionDeclaration* owner = nullptr;
    Capture cap;
    if (found.kind == ResolvedVar::Kind::Local) {
        owner = ownerOfLocal(b, found.decl);
        cap.kind = Capture::Local;
        cap.decl = found.decl;
        cap.type = found.type;
    } else if (found.kind == ResolvedVar::Kind::Param) {
        owner = found.fn;
        cap.kind = Capture::Param;
        cap.fn = found.fn;
        cap.paramIndex = found.paramIndex;
        cap.type = found.type;
    } else {
        return;
    }
    for (FunctionDeclaration* lam : p->lambdaStack) {
        if (lam == owner) continue;
        if (lambdaInside(lam, owner) || owner == nullptr) addCapture(p, lam, cap);
    }
}

void sem::noteThisCapture(Parser* p) {
    if (!p || p->lambdaStack.empty()) return;
    Capture cap;
    cap.kind = Capture::This;
    for (FunctionDeclaration* lam : p->lambdaStack) addCapture(p, lam, cap);
}

static Token* tokenOfType(Parser* p, const Type& t) {
    if (t.isFunction()) return p->tokenForType(t, nullptr);
    Type bare = t;
    bare.dimensions = 0;
    const std::string* spell = internName(bare.toString());
    TokEnum kind = t.isClass() ? TokEnum::IDENTIFIER : t.kind;
    return p->pool.make<Token>(spell->c_str(), static_cast<uint32_t>(spell->size()), kind);
}

static void setParamType(Parser* p, Param& param, const Type& t) {
    Token* tok = tokenOfType(p, t);
    At a = locateToken(tok);
    param.at = a.off;
    param.len = capLen(a.len);
    param.dims = static_cast<uint16_t>(t.dimensions < 0 ? 0 : t.dimensions);
    param.file = a.file;
    param.tok = a.tok;
    param.untyped = 0;
}

static void collectReturnTypes(Parser* p, BlockExprNode* scope, Node* n, std::vector<Type>& out) {
    if (!n) return;
    if (auto* r = as<ReturnStatement>(n)) {
        if (!r->value) out.push_back(Type::voidType());
        else out.push_back(r->value->semType().isNone() ? r->value->keepType(p, scope) : r->value->semType());
        return;
    }
    if (auto* b = as<BlockStatement>(n)) {
        for (Node* s : b->body) collectReturnTypes(p, b, s, out);
        return;
    }
    if (auto* f = as<FunctionDeclaration>(n)) {
        for (Node* s : f->body) collectReturnTypes(p, f, s, out);
        return;
    }
    if (auto* i = as<IfStatement>(n)) {
        collectReturnTypes(p, scope, i->thenBranch, out);
        collectReturnTypes(p, scope, i->elseBranch, out);
        return;
    }
    if (auto* w = as<WhileStatement>(n)) { collectReturnTypes(p, scope, w->body, out); return; }
    if (auto* d = as<DoWhileStatement>(n)) { collectReturnTypes(p, scope, d->body, out); return; }
    if (auto* f = as<ForStatement>(n)) { collectReturnTypes(p, scope, f->body, out); return; }
    if (auto* f = as<RangeForStatement>(n)) { collectReturnTypes(p, scope, f->body, out); return; }
    if (auto* s = as<SwitchStatement>(n)) {
        for (const SwitchCase& c : s->cases) collectReturnTypes(p, scope, c.body, out);
        return;
    }
    if (auto* t = as<TryStatement>(n)) {
        collectReturnTypes(p, scope, t->body, out);
        for (const auto& c : t->catches) collectReturnTypes(p, scope, c.body, out);
        return;
    }
}

Type LambdaExpr::inferType(Parser* p, BlockExprNode* b) const {
    require(p, loc(), fn != nullptr, "无效的 lambda");
    fn->parent = b;
    if (expected && expected->isFunction()) {
        std::vector<Type> want = expected->fnParams();
        require(p, loc(), want.size() == fn->nparams, "lambda 参数个数与期望的函数类型不一致");
        for (size_t i = 0; i < fn->nparams; ++i) {
            if (fn->params[i].untyped) setParamType(p, fn->params[i], want[i]);
            else require(p, loc(), fn->paramType(i) == want[i], "lambda 参数类型与期望的函数类型不一致");
        }
    } else {
        for (size_t i = 0; i < fn->nparams; ++i) {
            require(p, loc(), !fn->params[i].untyped,
                    "无法推断 lambda 参数类型，请写出类型或放进有函数类型的上下文");
        }
    }
    p->lambdaStack.push_back(fn);
    fn->semanticAnalysis(p, b);
    p->lambdaStack.pop_back();

    Type ret = Type::voidType();
    if (expected && expected->isFunction()) {
        ret = expected->fnReturn();
    } else {
        std::vector<Type> rets;
        collectReturnTypes(p, fn, fn, rets);
        bool sawValue = false;
        for (const Type& t : rets) {
            if (t.isVoid() || t.isNone()) continue;
            if (!sawValue) { ret = t; sawValue = true; }
            else require(p, loc(), assignable(p, ret, t) || assignable(p, t, ret),
                         "lambda 的返回类型不一致");
        }
        if (!sawValue) ret = Type::voidType();
    }
    fn->inferredResult = internType(ret);
    std::vector<Type> rets;
    collectReturnTypes(p, fn, fn, rets);
    for (const Type& got : rets) {
        if (ret.isVoid()) {
            require(p, loc(), got.isVoid() || got.isNone(), "void lambda 不能返回值");
        } else {
            require(p, loc(), !got.isVoid() && !got.isNone(), "非 void lambda 需要返回值");
            checkAssignable(p, loc(), ret, got, "lambda 返回值");
        }
    }
    if (!ret.isVoid() && blockCanComplete(fn->body)) {
        require(p, loc(), false, "lambda 不是所有路径都有 return");
    }
    std::vector<Type> params;
    for (size_t i = 0; i < fn->nparams; ++i) params.push_back(fn->paramType(i));
    return Type::function(ret, params);
}
bool LambdaExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}
