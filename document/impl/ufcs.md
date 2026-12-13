# UFCS（实现说明）

`recv.f(args)` 按自由函数 `f(recv, args)` 解析的**语言规则**见 [函数与模块 · UFCS](../language/02-functions-modules.md)。

语义分析后将目标记入 `CallExpr.resolvedFunction`，并用 `ufcsReceiver` 标记接收者；`effectiveArguments()` 在首位放入接收者，原始语法仍保留。JSON 输出 `isUFCS` 与已解析函数名。纯语法阶段不能断定是否走 UFCS，须完成语义分析。