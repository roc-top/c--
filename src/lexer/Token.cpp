// Token.cpp：词法单元的实现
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
    binOpPrecedence[TokEnum::AND]     = weight; // &

    weight--;
    // 乘除模
    binOpPrecedence[TokEnum::MUL] = weight; // *
    binOpPrecedence[TokEnum::DIV] = weight; // /
    binOpPrecedence[TokEnum::MOD] = weight; // %

    weight--;
    // 加减与拼接
    binOpPrecedence[TokEnum::ADD]   = weight; // +
    binOpPrecedence[TokEnum::MIN]   = weight; // -
    binOpPrecedence[TokEnum::TILDE] = weight; // ~  字符串/数组拼接

    weight--;
    // 位移
    binOpPrecedence[TokEnum::SH_L] = weight; // <<
    binOpPrecedence[TokEnum::SH_R] = weight; // >>

    weight--;
    binOpPrecedence[TokEnum::IS] = weight - 1;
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
    binOpPrecedence[TokEnum::SHR_ASS]   = weight; // >>=
    binOpPrecedence[TokEnum::TILDE_ASS] = weight; // ~=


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
    isAssignment[TokEnum::SHR_ASS]   = 1; // >>=
    isAssignment[TokEnum::TILDE_ASS] = 1; // ~=
}

const char* tokenName(TokEnum t) {
    switch (t) {
        case TokEnum::RESERVED:     return "RESERVED";
        case TokEnum::L_PAREN:      return "L_PAREN";
        case TokEnum::R_PAREN:      return "R_PAREN";
        case TokEnum::L_BRACKET:    return "L_BRACKET";
        case TokEnum::R_BRACKET:    return "R_BRACKET";
        case TokEnum::L_CURLY:      return "L_CURLY";
        case TokEnum::R_CURLY:      return "R_CURLY";
        case TokEnum::LT:           return "LT";
        case TokEnum::SH_L:         return "SH_L";
        case TokEnum::LE:           return "LE";
        case TokEnum::SHL_ASS:      return "SHL_ASS";
        case TokEnum::GT:           return "GT";
        case TokEnum::SH_R:         return "SH_R";
        case TokEnum::GE:           return "GE";
        case TokEnum::SHR_ASS:      return "SHR_ASS";
        case TokEnum::ASSIGN:       return "ASSIGN";
        case TokEnum::EQ:           return "EQ";
        case TokEnum::GOSE_TO:      return "GOSE_TO";
        case TokEnum::ADD:          return "ADD";
        case TokEnum::ADD_ADD:      return "ADD_ADD";
        case TokEnum::ADD_ASS:      return "ADD_ASS";
        case TokEnum::MIN:          return "MIN";
        case TokEnum::MIN_MIN:      return "MIN_MIN";
        case TokEnum::MIN_ASS:      return "MIN_ASS";
        case TokEnum::FIND:         return "FIND";
        case TokEnum::MUL:          return "MUL";
        case TokEnum::DIV:          return "DIV";
        case TokEnum::MOD:          return "MOD";
        case TokEnum::MUL_ASS:      return "MUL_ASS";
        case TokEnum::DIV_ASS:      return "DIV_ASS";
        case TokEnum::MOD_ASS:      return "MOD_ASS";
        case TokEnum::AND:          return "AND";
        case TokEnum::OR:           return "OR";
        case TokEnum::XOR:          return "XOR";
        case TokEnum::AND_ASS:      return "AND_ASS";
        case TokEnum::OR_ASS:       return "OR_ASS";
        case TokEnum::XOR_ASS:      return "XOR_ASS";
        case TokEnum::NOT:          return "NOT";
        case TokEnum::NOT_EQ:       return "NOT_EQ";
        case TokEnum::TILDE:        return "TILDE";
        case TokEnum::TILDE_ASS:    return "TILDE_ASS";
        case TokEnum::AT:           return "AT";
        case TokEnum::DOT_DOT: return "DOT_DOT";
        case TokEnum::DOT:          return "DOT";
        case TokEnum::DOT_DOT_DOT:  return "DOT_DOT_DOT";
        case TokEnum::COLON:        return "COLON";
        case TokEnum::FIND_STATIC:  return "FIND_STATIC";
        case TokEnum::COMMA:        return "COMMA";
        case TokEnum::SEMICOLON:    return "SEMICOLON";
        case TokEnum::QUESTION:     return "QUESTION";
        case TokEnum::AND_AND:      return "AND_AND";
        case TokEnum::OR_OR:        return "OR_OR";
        case TokEnum::BACK_SLASH:   return "BACK_SLASH";
        case TokEnum::IS: return "IS";
        case TokEnum::NULL_VALUE: return "NULL";
        case TokEnum::type_var: return "VAR";
        case TokEnum::IDENTIFIER:   return "IDENTIFIER";
        case TokEnum::type_char:    return "type_char";
        case TokEnum::type_wchar:   return "type_wchar";
        case TokEnum::type_bool:    return "type_bool";
        case TokEnum::type_void:    return "type_void";
        case TokEnum::type_int8:    return "type_int8";
        case TokEnum::type_uint8:   return "type_uint8";
        case TokEnum::type_int16:   return "type_int16";
        case TokEnum::type_uint16:  return "type_uint16";
        case TokEnum::type_int:     return "type_int";
        case TokEnum::type_uint:    return "type_uint";
        case TokEnum::type_int64:   return "type_int64";
        case TokEnum::type_uint64:  return "type_uint64";
        case TokEnum::type_float:   return "type_float";
        case TokEnum::type_double:  return "type_double";
        case TokEnum::type_string:  return "type_string";
        case TokEnum::type_end:     return "type_end";
        case TokEnum::KEYWORDS_START: return "KEYWORDS_START";
        case TokEnum::MODULE:       return "MODULE";
        case TokEnum::IMPORT:       return "IMPORT";
        case TokEnum::FROM:         return "FROM";
        case TokEnum::AS:           return "AS";
        case TokEnum::ENUM:         return "ENUM";
        case TokEnum::NEW:          return "NEW";
        case TokEnum::CLASS:        return "CLASS";
        case TokEnum::PUBLIC:       return "PUBLIC";
        case TokEnum::PRIVATE:      return "PRIVATE";
        case TokEnum::PROTECTED:    return "PROTECTED";
        case TokEnum::STATIC:       return "STATIC";
        case TokEnum::CONST:        return "CONST";
        case TokEnum::THIS:         return "THIS";
        case TokEnum::EXTERN:       return "EXTERN";
        case TokEnum::RETURN:       return "RETURN";
        case TokEnum::IF:           return "IF";
        case TokEnum::ELSE:         return "ELSE";
        case TokEnum::FOR:          return "FOR";
        case TokEnum::DO:           return "DO";
        case TokEnum::WHILE:        return "WHILE";
        case TokEnum::SWITCH:       return "SWITCH";
        case TokEnum::CASE:         return "CASE";
        case TokEnum::DEFAULT:      return "DEFAULT";
        case TokEnum::CONTINUE:     return "CONTINUE";
        case TokEnum::BREAK:        return "BREAK";
        case TokEnum::TRY:          return "TRY";
        case TokEnum::CATCH:        return "CATCH";
        case TokEnum::THROW:        return "THROW";
        case TokEnum::DEFER:        return "DEFER";
        case TokEnum::GO:           return "GO";
        case TokEnum::AWAIT:        return "AWAIT";
        case TokEnum::ATOMIC:       return "ATOMIC";
        case TokEnum::KEYWORDS_END: return "KEYWORDS_END";
        case TokEnum::NOTES:        return "NOTES";
        case TokEnum::CHAR:         return "CHAR";
        case TokEnum::WCHAR:        return "WCHAR";
        case TokEnum::NUM_INT:      return "NUM_INT";
        case TokEnum::NUM_DECIMAL:  return "NUM_DECIMAL";
        case TokEnum::NUM_BINARY:   return "NUM_BINARY";
        case TokEnum::NUM_OCTAL:    return "NUM_OCTAL";
        case TokEnum::NUM_HEX:      return "NUM_HEX";
        case TokEnum::NUM_DOUBLE:   return "NUM_DOUBLE";
        case TokEnum::STR_STRING:   return "STR_STRING";
        case TokEnum::ARRAY:        return "ARRAY";
        case TokEnum::NUM_END:      return "NUM_END";
    }
    return "UNKNOWN";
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
