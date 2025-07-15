#include "Helper.h"
#include "../exception/ParseException.h"
#include "Parser.h"
#include "ExprNode.h"

std::map<std::string, Parser*> Helper::pkg;

int Helper::drive(std::string file) {
    // 如果文件已经处理过，就不再处理了。
    if(Helper::pkg[file]){
        return 0;
    }

    Lexer* l = new Lexer(file);
    Helper::pkg[file] = new Parser(l);

    return 0;
}

void Helper::semanticAnalysis(){
    for (auto i : Helper::pkg) {
        auto body = i.second->body;
        for (auto b : body) {
            b->semanticAnalysis(i.second, 0);
        }
    }
}

void Helper::debug() {
    for (auto i : Helper::pkg) {
        std::cout << "\033[1;31m" << i.first << "\033[0m" << std::endl;

        auto body = i.second->body;
        for (auto b : body) {
            std::cout << b->toString() << std::endl;
        }
    }
}

void Helper::printJsonAst() {
    size_t cnt = 0;
    std::string pad(JsonIdent, ' ');

    std::cout << "{\n";
    for (auto i = Helper::pkg.begin(); i != Helper::pkg.end(); ++i) {
        auto body = i->second->body;

        std::cout << pad + "\"" << i->first << "\": [\n";
        for (size_t j = 0; j < body.size(); ++j) {
            std::cout << body[j]->toJsonString(JsonIdent);
            if (j + 1 < body.size()) std::cout << ",";
            std::cout << "\n";
        }
        std::cout << pad + "]";

        if (++cnt < Helper::pkg.size()) std::cout << ",";
        std::cout << "\n";
    }
    std::cout << "}\n";
}