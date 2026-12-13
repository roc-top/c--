// Tips.cpp：把诊断渲染出来立即输出。保留旧接口，内部走 diagnostic::emit。
#include "Tips.h"
#include "Diagnostic.h"
#include "../lexer/Lexer.h"
#include "../lexer/Token.h"

int Tips::print(Lexer* lexer, Token* token, std::string message, char level) {
    diagnostic::emit(diagnostic::make(lexer, token, std::move(message), level != 1),
                     diagnostic::colorSupported());
    return 0;
}
