# 流程控制（实现说明）

条件、循环、范围遍历、`break` / `continue` / `return` 及作用域清理的**语言规则**见 [流程控制](../language/control-flow.md)。`switch` 见 [switch 分支匹配](../language/switch.md)。

## 编译器检查要点

非 `void` 函数须保守检查返回路径：`if` 两分支都结束返回路径才可认定该分支满足要求；`try` 与各 `catch` 亦须检查。不依赖“恒真循环”证明来补足返回值。

先计算 `return` 表达式，再执行退出清理。对象和数组返回的是共享引用，细节见 [object.md](object.md) 与 [array.md](array.md)。

离开任务组、退出 `atomic` 边界等须遵守协程与异常文档中的收束规则，不能用 `return` 或异常遗留仍在运行的受管理任务。见 [exception.md](exception.md)、[atomic.md](atomic.md)、[coroutine.md](coroutine.md)。