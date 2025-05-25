#include "SymbolTable.h"

std::map<std::string, ObjectDeclaration*> SymbolTable::Objects;
std::map<std::string, FunctionDeclaration*> SymbolTable::methods;
std::map<std::string, VarDeclarator*> SymbolTable::variables;