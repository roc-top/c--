#ifndef exception__Tips_h
#define exception__Tips_h
#include <string>

class Lexer;
class Token;

class Tips{
private:
    Tips(){}
    static int print(Lexer* lexer, Token* token, std::string message, char level);
public:
    static int error(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 3);
    }
    static int waring(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 2);
    }
    static int remind(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 1);
    }
};

#endif // 结束条件编译：exception__Tips_h。
