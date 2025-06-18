// Token.h
#ifndef lexer__Token_h
#define lexer__Token_h
#include <string>
#include <map>
#include <sstream>

enum class TokEnum{
    RESERVED   = 200,
    L_PAREN,        R_PAREN,         // (    )
    L_BRACKET,      R_BRACKET,       // [    ]
    L_CURLY,        R_CURLY,         // {    }
    LT, SH_L, LE, SHL_ASS,           // < <<  <= <<=
    GT, SH_R, GE, SHR_ASS,           // > >>  >= >>=
    ASSIGN,  EQ, GOSE_TO,      // = == =>
    ADD, ADD_ADD, ADD_ASS,     // +    ++   +=
    MIN, MIN_MIN, MIN_ASS, FIND, // -    --   -=   ->
    MUL, DIV,     MOD,         // *    /    %
    MUL_ASS, DIV_ASS, MOD_ASS, // *=   /=   %=
    AND,     OR,      XOR,     // &    |    ^
    AND_ASS, OR_ASS,  XOR_ASS, // &=   |=   ^=
    NOT, NOT_EQ,  // ! !=
    TILDE,      // ~
    AT,         // @
    DOT,        // .
    COLON,      // :
    FIND_STATIC,// ::
    COMMA,      // ,
    SEMICOLON,  // ;
    QUESTION,   // ?
    AND_AND,    // &&
    OR_OR,      // ||
    BACK_SLASH, // \

    IDENTIFIER,      // identifier

    type_char,       // char
    type_int8,       // int8
    type_uint8,
    type_int16,      // int16
    type_uint16,
    type_int,        // int32
    type_uint,
    type_int64,      // int64
    type_uint64,
    type_float,      // float
    type_double,     // double
    type_string,     // string
    type_end,        //


    // 关键字：
    KEYWORDS_START, // 关键字的开始
    MODULE,     // module
    IMPORT,     // import
    FROM,       // from
    AS,         // as

    ENUM,       // enum
    NEW,        // new
    CLASS,      // class
    PUBLIC,     // public
    PRIVATE,    // private
    PROTECTED,  // protected
    STATIC,     // static
    CONST,      // const

    // 流程控制
    RETURN,     // return
    IF,         // if
    ELSE,       // else
    FOR,        // for
    DO,         // do
    WHILE,      // while
    SWITCH,     // switch
    CASE,       // case
    DEFAULT,    // default
    CONTINUE,   // continue
    BREAK,      // break

    // 流程控制
    TRY,           // try
    CATCH,         // catch
    THROW,         // throw


    KEYWORDS_END, // 关键字的结束

    NOTES,        // 注释

    CHAR,          // char
    NUM_INT,       // 整数
    NUM_DECIMAL,   // 十进制
    NUM_BINARY,    // 二进制
    NUM_OCTAL,     // 八进制
    NUM_HEX,       // 16进制
    NUM_DOUBLE,    // 小数
    STR_STRING,        // 字符串
    ARRAY,         // 数组
    NUM_END,       // 结束
};

class Token {
public:
    TokEnum tokenType;
    std::string value;
    int index = 0;
    int row = 0;
    int col = 0;
    Token* next = 0;

    static std::map<char, int> specialChars;
    static std::map<TokEnum, int> binOpPrecedence;
    static std::map<TokEnum, int> isAssignment;

    Token(int index, int row, int col, TokEnum tokenType, std::string value)
            : index(index), row(row), col(col), tokenType(tokenType), value(value), next(nullptr) {}

    // 设置这些特殊字符用于判断是否为变量开始。
    static void setSpecialChars();

    // 设置运算符优先级，解析 a+b*c 这类表达式的时候会用到。
    static void setBinOpPrecedence();
    static int getPrecedence(Token* token) {
        auto it = binOpPrecedence.find(token->tokenType);
        return (it != Token::binOpPrecedence.end()) ? it->second : 0;
    }
    static int getAssignment(Token* token) {
        auto it = isAssignment.find(token->tokenType);
        return (it != Token::isAssignment.end()) ? it->second : 0;
    }
    std::string toString() const {
        std::ostringstream oss;
        oss << "Token: [" << row << ":" << col << "]@{"
            << "tokenType=" << std::to_string((int)tokenType)
            << ", value=\"" << value << "\"}";
        return oss.str();
    }
};

#endif // lexer__Token_h
