// Token.cpp
#include "Token.h"

// 初始化特殊字符和运算符优先级。
std::map<char, int> Token::specialChars;
std::map<TokEnum, int> Token::binOpPrecedence;
std::map<TokEnum, int> Token::isAssignment;


void Token::setBinOpPrecedence(){
    int weight = 999;
    // 单目运算符（最高优先级）
    binOpPrecedence[TokEnum::L_BRACKET] = weight;// 数组访问

    binOpPrecedence[TokEnum::ADD_ADD] = weight; // ++
    binOpPrecedence[TokEnum::MIN_MIN] = weight; // --
    binOpPrecedence[TokEnum::NOT]     = weight; // !
    binOpPrecedence[TokEnum::TILDE]   = weight; // ~
    binOpPrecedence[TokEnum::AND]     = weight; // &

    weight--;
    // 乘除模
    binOpPrecedence[TokEnum::MUL] = weight; // *
    binOpPrecedence[TokEnum::DIV] = weight; // /
    binOpPrecedence[TokEnum::MOD] = weight; // %

    weight--;
    // 加减
    binOpPrecedence[TokEnum::ADD] = weight; // +
    binOpPrecedence[TokEnum::MIN] = weight; // -

    weight--;
    // 位移
    binOpPrecedence[TokEnum::SH_L] = weight; // <<
    binOpPrecedence[TokEnum::SH_R] = weight; // >>

    weight--;
    // 关系运算符
    binOpPrecedence[TokEnum::LT]     = weight; // <
    binOpPrecedence[TokEnum::GT]     = weight; // >
    binOpPrecedence[TokEnum::LE]     = weight; // <=
    binOpPrecedence[TokEnum::GE]     = weight; // >=

    weight--;
    // 相等性
    binOpPrecedence[TokEnum::EQ]     = weight; // ==
    binOpPrecedence[TokEnum::NOT_EQ] = weight; // !=

    weight--;
    // 按位与
    binOpPrecedence[TokEnum::AND]     = weight; // &

    weight--;
    // 按位异或
    binOpPrecedence[TokEnum::XOR] = weight; // ^

    weight--;
    // 按位或
    binOpPrecedence[TokEnum::OR]  = weight; // |

    weight--;
    // 逻辑运算符
    binOpPrecedence[TokEnum::AND_AND]= weight; // &&
    binOpPrecedence[TokEnum::OR_OR]  = weight; // ||

    weight--;
    binOpPrecedence[TokEnum::ASSIGN]  = weight; // =
    binOpPrecedence[TokEnum::ADD_ASS] = weight; // +=
    binOpPrecedence[TokEnum::MIN_ASS] = weight; // -=
    binOpPrecedence[TokEnum::MUL_ASS] = weight; // *=
    binOpPrecedence[TokEnum::DIV_ASS] = weight; // /=
    binOpPrecedence[TokEnum::MOD_ASS] = weight; // %=
    binOpPrecedence[TokEnum::AND_ASS] = weight; // &=
    binOpPrecedence[TokEnum::OR_ASS]  = weight; // |=
    binOpPrecedence[TokEnum::XOR_ASS] = weight; // ^=
    binOpPrecedence[TokEnum::SHL_ASS] = weight; // <<=
    binOpPrecedence[TokEnum::SHR_ASS] = weight; // >>=


    isAssignment[TokEnum::ASSIGN]  = 1; // =
    isAssignment[TokEnum::ADD_ASS] = 1; // +=
    isAssignment[TokEnum::MIN_ASS] = 1; // -=
    isAssignment[TokEnum::MUL_ASS] = 1; // *=
    isAssignment[TokEnum::DIV_ASS] = 1; // /=
    isAssignment[TokEnum::MOD_ASS] = 1; // %=
    isAssignment[TokEnum::AND_ASS] = 1; // &=
    isAssignment[TokEnum::OR_ASS]  = 1; // |=
    isAssignment[TokEnum::XOR_ASS] = 1; // ^=
    isAssignment[TokEnum::SHL_ASS] = 1; // <<=
    isAssignment[TokEnum::SHR_ASS] = 1; // >>=
}

void Token::setSpecialChars() {
    specialChars['('] = 1;
    specialChars[')'] = 1;
    specialChars['['] = 1;
    specialChars[']'] = 1;
    specialChars['{'] = 1;
    specialChars['}'] = 1;
    specialChars['~'] = 1;
    specialChars['@'] = 1;
    specialChars['.'] = 1;
    specialChars[','] = 1;
    specialChars[';'] = 1;
    specialChars['?'] = 1;
    specialChars['<'] = 1;
    specialChars['>'] = 1;
    specialChars['='] = 1;
    specialChars['+'] = 1;
    specialChars['-'] = 1;
    specialChars['*'] = 1;
    specialChars['/'] = 1;
    specialChars['%'] = 1;
    specialChars['&'] = 1;
    specialChars['|'] = 1;
    specialChars['^'] = 1;
    specialChars['!'] = 1;
    specialChars[':'] = 1;
    specialChars[' '] = 1;
    specialChars['\t'] = 1;
    specialChars['\f'] = 1;
    specialChars['\r'] = 1;
    specialChars['\n'] = 1;
    specialChars['\''] = 1;
    specialChars['\\'] = 1;
    specialChars['"'] = 1;
}
