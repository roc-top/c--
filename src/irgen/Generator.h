// Generator.h：把前端语法树降级成 src/ir 的新中间表示。
//
// 这是新 IR 接入主流程的第一版（v0）：覆盖数值、字符串、一维数组、
// 函数与控制流；类、var、异常、协程暂不支持，遇到时给出来源位置并报错。
// 旧后端（backend::lowerProgram）保留源码作对照，但不再参与编译流程。
#ifndef irgen_Generator_h
#define irgen_Generator_h

#include <stdexcept>
#include <ostream>
#include <functional>
#include <string>

namespace cminus {
namespace ir { class Module; }
}

namespace irgen {

class Error : public std::runtime_error {
public:
    Error(const std::string& file, int row, int col, const std::string& message)
        : std::runtime_error(message), file(file), row(row), col(col) {}
    std::string file;
    int row;
    int col;
};

// 调试信息开关：-1 按默认（输出，CM_NO_DEBUG_INFO 可关闭），0 关闭，1 强制开启。
enum class DebugInfo : int { Default = -1, Off = 0, On = 1 };

// 循环安全点：默认不插（只靠函数入口）；poll/always 为对照构建。
struct LoopSafepoints {
    bool enabled = false; // true = --safepoints=poll|always
    bool poll = true;     // true = poll（当前仍走完整 cm_safepoint；快路径待接）
};

// 把 Helper::pkg 里已解析并完成语义分析的全部模块降级成一份 LLVM IR 文本。
// 失败时抛出 Error（带源码位置）。
std::string generate(DebugInfo debug = DebugInfo::Default,
                     LoopSafepoints loops = {});
void generate(std::ostream& os, DebugInfo debug = DebugInfo::Default,
              LoopSafepoints loops = {});
void generateModule(const std::function<void(cminus::ir::Module&)>& visitor,
                    DebugInfo debug = DebugInfo::Default,
                    LoopSafepoints loops = {});

} // 结束命名空间 irgen

#endif // 结束条件编译：irgen_Generator_h。
