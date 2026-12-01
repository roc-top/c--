#include <iostream>
#include <exception>
#include <string>
#include "Tips.h"
#include "../lexer/Lexer.h"
#include "../lexer/Token.h"

#define FATAL_COLOR   "\033[1;31m"   // 红色 - 致命错误
#define WARNING_COLOR "\033[1;35m"   // 紫色 - 警告
#define NOTICE_COLOR  "\033[1;32m"   // 绿色 - 通知
#define RESET_COLOR   "\033[0m"      // 重置颜色

int Tips::print(Lexer* lexer, Token* token, std::string message, char level){
    // 没有定位记号时只输出消息，避免空指针。
    if (!token || !lexer) {
        const char* tag = level == 3 ? "致命错误" : level == 2 ? "警告" : "提示";
        printf("[%s]: %s\n", tag, message.c_str());
        return 0;
    }
    // 展示报错的源码
    std::string buff;
    std::string errBuff;

    // 向前读取三行
    int i = token->index-1;
    int len = 0;
    for (; i>=0; i--){
        if(len==0 and !(lexer->source[i] == '\n' || lexer->source[i] == '\r')){
            errBuff += ' ';
        }
        if(lexer->source[i] == '\n' || lexer->source[i] == '\r')
            len++;
        if(len == 3)
            break;
    }
    for (i++; i< lexer->source.length(); i++){
        if(i>token->index and (lexer->source[i] == '\n' || lexer->source[i] == '\r')){
            break;
        }
        buff += lexer->source[i];
    }
    switch (level) {
        case 3: {
            printf(FATAL_COLOR "%s [%d:%d]" RESET_COLOR "\n", lexer->filePath.c_str(), token->row, token->col);
            printf("%s\n", buff.c_str());
            printf(FATAL_COLOR "%s^~~~~ [%s]: %s" RESET_COLOR "\n", errBuff.c_str(), "致命错误", message.c_str());
            break;
        }
        case 2: {
            printf(WARNING_COLOR "%s [%d:%d]" RESET_COLOR "\n", lexer->filePath.c_str(), token->row, token->col);
            printf("%s\n", buff.c_str());
            printf(WARNING_COLOR "%s^~~~~ [%s]: %s" RESET_COLOR "\n", errBuff.c_str(), "警告", message.c_str());
            break;
        }
        default: {
            printf(NOTICE_COLOR "%s [%d:%d]" RESET_COLOR "\n", lexer->filePath.c_str(), token->row, token->col);
            printf("%s\n", buff.c_str());
            printf(NOTICE_COLOR "%s^~~~~ [%s]: %s" RESET_COLOR "\n", errBuff.c_str(), "提示", message.c_str());
            break;
        }
    }
    return 0;
}
