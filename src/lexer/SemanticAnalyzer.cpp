#include "SymbolTable.h"
#include "SemanticAnalyzer.h"

/**
 * 解析函数，目前package里面就只有变量声明和函数声明。
 */
void SemanticAnalyzer::analyze(Packages* pkg) {
    for(auto i : pkg->body){
        if (FunctionDeclaration* f = dynamic_cast<FunctionDeclaration*>(i)) {
            std::cout << f->toString() << std::endl;
        } else {
            std::cout << i->toString() << std::endl;
        }
    }
}
