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

// 循环安全点：默认不插完整检查；写过根槽的循环回边 poll。poll/always 为对照构建。
struct LoopSafepoints {
    bool enabled = false;     // true = --safepoints=poll|always
    bool poll = true;         // true = poll（循环头比较请求代号，变化才进入完整检查）
    bool backedgePoll = true; // 默认：写过根槽的循环回边 poll；--safepoints=off 关闭
    // 目标运行时有异步信号抢占：栈根写不再生成置脏调用，回收由监控强制交帧。
    bool asyncPreempt = false;
    // Windows/AArch64 没有信号抢占：默认每个循环回边都 poll，保证纯计算循环
    // 仍能在有界时间内让出/被取消，避免只有写过根槽的循环才检查。
    bool allLoopPolls = false;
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
