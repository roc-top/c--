#ifndef exception__ParseException_h
#define exception__ParseException_h
#include <iostream>
#include <exception>
#include <string>
#include "../lexer/Lexer.h"
#include "Tips.h"

class ParseException : public std::exception {
private:
    std::string message;

public:
    // 构造函数
    ParseException(Lexer* lexer, Token* token, std::string message){
        Tips::error(lexer, token, message);
    }

    // 重写 what() 方法
    virtual const char* what() const noexcept override {
        return "";
    }
};


#endif // 结束条件编译：exception__ParseException_h。
