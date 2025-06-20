#include "Helper.h"
#include "../exception/ParseException.h"
#include "ExprNode.h"
#include "Parser.h"

std::map<std::string, Packages*> Helper::pkg;

int Helper::drive(std::string file) {
    // 如果文件已经处理过，就不再处理了。
    if(Helper::pkg[file]){
        return 0;
    }
    Packages* p = Helper::pkg[file] = new Packages();

    p->lexer = new Lexer(file);
    p->name  = file;
    p->parser= new Parser(p->lexer);

    return 0;
}

void Helper::debug() {
    for (auto i : Helper::pkg) {
        std::cout << "\033[1;31m" << i.first << "\033[0m" << std::endl;

        auto body = i.second->parser->body;
        for (auto b : body) {
            std::cout << b->toString() << std::endl;
        }
    }
}