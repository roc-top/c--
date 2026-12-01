// Lower.h：AST 到 IR 降低的声明
// 把带标注的 AST(Helper::pkg)降级为后端 IR。
#ifndef backend_Lower_h
#define backend_Lower_h

#include <stdexcept>
#include <string>

#include "ir/IR.h"

namespace backend {

// 降级阶段遇到当前后端尚不支持的构造时抛出，带源码位置。
class LowerError : public std::runtime_error {
public:
    LowerError(const std::string& file, int row, int col, const std::string& message)
        : std::runtime_error(message), file(file), row(row), col(col) {}
    std::string file;
    int row;
    int col;
};

// 前置条件：Helper::semanticAnalysis() 与 Helper::annotate() 已完成。
ir::Module lowerProgram();

} // 结束 backend 命名空间

#endif // backend_Lower_h
