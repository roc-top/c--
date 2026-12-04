// TokEnum.h：词法单元类型枚举
#ifndef lexer__TokEnum_h
#define lexer__TokEnum_h

enum class TokEnum {
    RESERVED = 200,
    L_PAREN,        R_PAREN,         // (    )
    L_BRACKET,      R_BRACKET,       // [    ]
    L_CURLY,        R_CURLY,         // {    }
    LT, SH_L, LE, SHL_ASS,           // < <<  <= <<=
    GT, SH_R, GE, SHR_ASS,           // > >>  >= >>=
    ASSIGN,  EQ, GOSE_TO,            // = == =>
    ADD, ADD_ADD, ADD_ASS,           // +    ++   +=
    MIN, MIN_MIN, MIN_ASS, FIND,     // -    --   -=   ->
    MUL, DIV,     MOD,               // *    /    %
    MUL_ASS, DIV_ASS, MOD_ASS,       // *=   /=   %=
    AND,     OR,      XOR,           // &    |    ^
    AND_ASS, OR_ASS,  XOR_ASS,       // &=   |=   ^=
    NOT, NOT_EQ,                     // ! !=
    TILDE, TILDE_ASS,                // ~  ~=
    AT,                              // @
    DOT_DOT,
    DOT,                             // .
    DOT_DOT_DOT,                     // ...
    COLON,                           // :
    FIND_STATIC,                     // ::
    COMMA,                           // ,
    SEMICOLON,                       // ;
    QUESTION,                        // ?
    AND_AND,                         // &&
    OR_OR,                           // ||
    BACK_SLASH,                      // \

    IS, NULL_VALUE,
    IDENTIFIER,                      // 标识符

    type_char,                       // char 类型
    type_var,
    type_wchar,                      // wchar 类型
    type_bool,                       // bool 类型
    type_void,                       // void 类型
    type_int8,                       // int8 类型
    type_uint8,
    type_int16,                      // int16 类型
    type_uint16,
    type_int,                        // int32 类型
    type_uint,
    type_int64,                      // int64 类型
    type_uint64,
    type_float,                      // float 类型
    type_double,                     // double 类型
    type_string,                     // string 类型
    type_end,                        // 哨兵，标记类型关键字的结束

    KEYWORDS_START,
    MODULE,                          // module 关键字
    IMPORT,                          // import 关键字
    FROM,                            // from 关键字
    AS,                              // as 关键字

    ENUM,                            // enum 关键字
    NEW,                             // new 关键字
    CLASS,                           // class 关键字
    PUBLIC,                          // public 关键字
    PRIVATE,                         // private 关键字
    PROTECTED,                       // protected 关键字
    STATIC,                          // static 关键字
    CONST,                           // const 关键字
    THIS,                            // this 关键字
    EXTERN,                          // extern 关键字

    RETURN,                          // return 关键字
    IF,                              // if 关键字
    ELSE,                            // else 关键字
    FOR,                             // for 关键字
    DO,                              // do 关键字
    WHILE,                           // while 关键字
    SWITCH,                          // switch 关键字
    CASE,                            // case 关键字
    DEFAULT,                         // default 关键字
    CONTINUE,                        // continue 关键字
    BREAK,                           // break 关键字

    TRY,                             // try 关键字
    CATCH,                           // catch 关键字
    THROW,                           // throw 关键字
    DEFER,                           // defer 关键字

    GO,                              // go 关键字
    AWAIT,                           // await 关键字
    ATOMIC,                          // atomic 关键字

    KEYWORDS_END,

    NOTES,                           // 注释（词法阶段丢弃，不进入 token 流）

    CHAR,                            // char 字面量
    WCHAR,                           // wchar 字面量
    NUM_INT,                         // 整数
    NUM_DECIMAL,                     // 十进制
    NUM_BINARY,                      // 二进制
    NUM_OCTAL,                       // 八进制
    NUM_HEX,                         // 16进制
    NUM_DOUBLE,                      // 小数
    STR_STRING,                      // 字符串
    ARRAY,                           // 数组
    NUM_END,
};

const char* tokenName(TokEnum t);

#endif // 结束条件编译：lexer__TokEnum_h。
