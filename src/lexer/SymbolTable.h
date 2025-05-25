#ifndef lexer__SymbolTable_h
#define lexer__SymbolTable_h
#include "Token.h"
#include "Lexer.h"
#include "StatementNode.h"
#include <string>
#include "../exception/ParseException.h"
#include <vector>
#include <fstream>
#include <string>

/**
 * 包管理。
 */
class Packages{
public:
    Lexer* l;
    std::string name; // 包名称
    std::vector<StatementNode*> body;

    Packages(Lexer* l, std::string name){
        this->l = l;
        this->name = name;
    }
};

/**
 * 全局符号表。
 */
class SymbolTable {
public:
    static std::map<std::string, ObjectDeclaration*> Objects;
    static std::map<std::string, FunctionDeclaration*> methods;
    static std::map<std::string, VarDeclarator*> variables;

    static FunctionDeclaration* getObject(std::string name){
        return 0;
    }
    static FunctionDeclaration* getMethod(std::string name){
        return 0;
    }
    static FunctionDeclaration* getVariable(std::string name){
        return 0;
    }
    // 注册方法和变量声明。
    static int pushObject(Token* name, ObjectDeclaration* o, Packages* pkg){
        std::string oName = pkg->name + " " + name->value;
        if(SymbolTable::Objects[oName]){
            throw ParseException(pkg->l, name, "Repeatedly declaring class " + oName);
        }
        SymbolTable::Objects[oName] = o;
        return 0;
    }
    static int pushMethods(Token* name, FunctionDeclaration* f, Packages* pkg, ObjectDeclaration* o = 0){
        std::string fName = pkg->name + " ";
        if(o){
            fName += o->name->value + "::";
        }
        fName += name->value;
        if(SymbolTable::methods[fName]){
            throw ParseException(pkg->l, name, "Repeatedly declaring functions " + fName);
        }
        SymbolTable::methods[fName] = f;
        return 0;
    }
    static int pushVariable(Token* name, VarDeclarator* v, Packages* pkg, ObjectDeclaration* o = 0){
        std::string vName = pkg->name + " ";
        if(o){
            vName += o->name->value + "::";
        }
        vName += name->value;
        if(SymbolTable::variables[vName]){
            throw ParseException(pkg->l, name, "Repeatedly declaring variables " + vName);
        }
        SymbolTable::variables[vName] = v;
        return 0;
    }
};

#endif // lexer__Lexer_h



