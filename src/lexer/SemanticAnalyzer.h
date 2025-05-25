#pragma once
#include "SymbolTable.h"
#include "Parse.h"

/**
 * 语义分析，这部分代码其实相对来说读起来比较容易，比如int a = 1.0 抛出异常就可以了。
 *
 */
class SemanticAnalyzer {
public:
    void analyze(Packages* p);
private:

};