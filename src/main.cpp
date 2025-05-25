#include <iostream>
#include "lexer/Lexer.h"
#include "lexer/Parse.h"
#include "lexer/SemanticAnalyzer.h"

/**
 * 朋友，终于来了。非常感谢您会对c--项目感兴趣并阅读。
 * 处于学习和交流的目的，我们尽量将注释写的很仔细。
 * 这里是整个编译器的入口，您需要有一定的编译原理和基础才能读懂这些代码。
 * 祝你好运，骚年。
 *
 * @author c-- team
 * @email little.c@roc.top
 */

int main(int argc, char* argv[]){
    Token::setSpecialChars();
    Token::setBinOpPrecedence();

    // 语法分析器
    Parser parser;

    std::vector<Packages*> p;
    // 解析指定的文件。
    for (int i = 1; i < argc; ++i) {
        std::cout << argv[i] << std::endl;
        // 分词，然后交给parser解析成语法树。
        Lexer* l = new Lexer(argv[i]);
        p.push_back(parser.parse(l));
    }
    // 开始进行语义分析
    SemanticAnalyzer analyzer;
    for (auto i : p) {
        analyzer.analyze(i);
    }

    return 0;
}
