#include "Helper.h"
#include "../exception/ParseException.h"
#include "Parser.h"
#include <cstdlib>
#include <set>
#include <unistd.h>
#include "ExprNode.h"

std::map<std::string, Parser*> Helper::pkg;
std::string Helper::stdRoot;
std::string Helper::projectRoot;
std::map<std::string, std::string> Helper::packageRoots;

static std::string directoryOf(const std::string& file) {
    size_t slash = file.find_last_of('/');
    return slash == std::string::npos ? "." : file.substr(0, slash);
}

static std::string canonical(const std::string& file) {
#ifndef _WIN32
    char* resolved = ::realpath(file.c_str(), nullptr);
    if (resolved) {
        std::string result = resolved;
        std::free(resolved);
        return result;
    }
#endif
    return file;
}

// 项目根是最近一层包含 config.json 的祖先目录；找不到时取入口文件所在目录。
static std::string findProjectRoot(const std::string& entry) {
    const std::string fallback = directoryOf(entry);
    std::string dir = directoryOf(canonical(entry));
    for (;;) {
        if (access((dir + "/config.json").c_str(), R_OK) == 0) return dir;
        size_t slash = dir.find_last_of('/');
        if (slash == std::string::npos || dir.empty() || dir == "/") break;
        dir = slash == 0 ? "/" : dir.substr(0, slash);
    }
    return fallback;
}

int Helper::drive(std::string file) {
    // 如果文件已经处理过，就不再处理了。
    if(Helper::pkg[file]){
        return 0;
    }
    if (Helper::projectRoot.empty()) Helper::projectRoot = findProjectRoot(file);

    Lexer* l = new Lexer(file);
    Helper::pkg[file] = new Parser(l);

    return 0;
}

Parser* Helper::load(const std::string& file, const std::string& module, bool isStd, const std::string& root,
                     const std::string& packageName) {
    static std::set<std::string> loading;
    std::string key = canonical(file);
    auto found = Helper::pkg.find(key);
    if (found != Helper::pkg.end() && found->second) return found->second;
    if (!loading.insert(key).second) return nullptr;   // 循环导入
    Parser* parser = nullptr;
    try {
        parser = new Parser(new Lexer(key), module, isStd, root, packageName);
    } catch (...) {
        loading.erase(key);
        throw;
    }
    loading.erase(key);
    Helper::pkg[key] = parser;
    return parser;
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