// Token.cpp：词法单元的实现
#include "Token.h"

int Token::precOf[512];
unsigned char Token::assignOf[512];

void Token::setBinOpPrecedence() {
    for (int i = 0; i < 512; ++i) {
        precOf[i] = 0;
        assignOf[i] = 0;
    }
    auto put = [](TokEnum kind, int weight) {
        precOf[static_cast<unsigned>(kind)] = weight;
    };
    // 数组访问、自增自减、逻辑非。& 在这里先记一笔，下面按位与会改掉它。
    put(TokEnum::L_BRACKET, 999);
    put(TokEnum::ADD_ADD, 999);
    put(TokEnum::MIN_MIN, 999);
    put(TokEnum::NOT, 999);
    put(TokEnum::AND, 999);

    put(TokEnum::MUL, 998);
    put(TokEnum::DIV, 998);
    put(TokEnum::MOD, 998);

    put(TokEnum::ADD, 997);
    put(TokEnum::MIN, 997);
    put(TokEnum::TILDE, 997);

    put(TokEnum::SH_L, 996);
    put(TokEnum::SH_R, 996);

    put(TokEnum::LT, 995);
    put(TokEnum::GT, 995);
    put(TokEnum::LE, 995);
    put(TokEnum::GE, 995);
    put(TokEnum::IS, 994);

    put(TokEnum::EQ, 994);
    put(TokEnum::NOT_EQ, 994);

    put(TokEnum::AND, 993);
    put(TokEnum::XOR, 992);
    put(TokEnum::OR, 991);
    put(TokEnum::AND_AND, 990);
    put(TokEnum::OR_OR, 989);

    put(TokEnum::ASSIGN, 988);
    put(TokEnum::ADD_ASS, 988);
    put(TokEnum::MIN_ASS, 988);
    put(TokEnum::MUL_ASS, 988);
    put(TokEnum::DIV_ASS, 988);
    put(TokEnum::MOD_ASS, 988);
    put(TokEnum::AND_ASS, 988);
    put(TokEnum::OR_ASS, 988);
    put(TokEnum::XOR_ASS, 988);
    put(TokEnum::SHL_ASS, 988);
    put(TokEnum::SHR_ASS, 988);
    put(TokEnum::TILDE_ASS, 988);

    const TokEnum assigns[] = {
        TokEnum::ASSIGN, TokEnum::ADD_ASS, TokEnum::MIN_ASS, TokEnum::MUL_ASS,
        TokEnum::DIV_ASS, TokEnum::MOD_ASS, TokEnum::AND_ASS, TokEnum::OR_ASS,
        TokEnum::XOR_ASS, TokEnum::SHL_ASS, TokEnum::SHR_ASS, TokEnum::TILDE_ASS,
    };
    for (TokEnum kind : assigns) assignOf[static_cast<unsigned>(kind)] = 1;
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
        case TokEnum::type_cptr: return "type_cptr";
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
        case TokEnum::type_fn:      return "type_fn";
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
        case TokEnum::WHEN:         return "WHEN";
        case TokEnum::KEYWORDS_END: return "KEYWORDS_END";
        case TokEnum::NOTES:        return "NOTES";
        case TokEnum::CHAR:         return "CHAR";
        case TokEnum::WCHAR:        return "WCHAR";
        case TokEnum::NUM_DECIMAL:  return "NUM_DECIMAL";
        case TokEnum::NUM_BINARY:   return "NUM_BINARY";
        case TokEnum::NUM_OCTAL:    return "NUM_OCTAL";
        case TokEnum::NUM_HEX:      return "NUM_HEX";
        case TokEnum::NUM_DOUBLE:   return "NUM_DOUBLE";
        case TokEnum::STR_STRING:   return "STR_STRING";
        case TokEnum::STR_INTERP_PART: return "STR_INTERP_PART";
        case TokEnum::INTERP_OPEN:  return "INTERP_OPEN";
        case TokEnum::INTERP_CLOSE: return "INTERP_CLOSE";
        case TokEnum::ARRAY:        return "ARRAY";
        case TokEnum::NUM_END:      return "NUM_END";
    }
    return "UNKNOWN";
}

