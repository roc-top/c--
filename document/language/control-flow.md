# 流程控制

`if` / 循环 / `break` / `continue` / `return` 的用法。`switch` 见专章 [switch 分支匹配](switch.md)。

## 块与分支

分支和循环体**必须**写 `{ ... }`，不能省略大括号。`else if` 连接多个条件。

块内声明的变量只在对应作用域可见；离开块时执行该块登记的 `defer`（见 [异常与 defer](06-exceptions.md)）。

## if / while / do while

`if` 从上到下只执行第一个为真的分支。条件不能是 `void`；数值零为假、非零为真；对象空引用为假；默认空字符串为假。

`while` 先判断再执行；`do { } while (cond);` 至少执行一次，末尾分号不能省。

## for 的形式

**三段式** `for (init; cond; update)`：初始化一次 → 判条件 → 循环体 → 更新 → 再判条件。初始化可声明多个同类型变量或用逗号分隔的多个表达式；更新同样可多表达式。三段均可省略；省略条件表示一直循环，须用 `break` / `return` 等结束。`for ()` 不合法，应写 `for {}` 或 `for (;;) {}`。

**条件式** `for (cond) { }`：每轮开始前检查条件，同 `while`。

**无条件** `for { }`：一直循环。

所有 `for` 形式都建立循环作用域，可嵌套。

## 范围 for

```cpp
for (int v : values) { }           // 一维或多维数组（只扫最外维）
for (wchar ch : text) { }            // string：按码点
for (int i : 1..10) { }              // 整数闭区间，与 switch 的 .. 相同
for (string key : table.keys()) { }  // 动态对象：先 keys()，不能直接遍历对象
```

必须显式写绑定变量类型。进入循环时右侧只求值一次并固定本轮次数；数组中途 `append` 不增加本轮次数。每轮把元素**复制**给绑定变量；改整数绑定不会写回数组。对象元素复制的是引用，通过绑定变量改成员仍影响同一对象；改数组槽请用下标。不支持引用绑定写回。

## break / continue / return

`break` 退出最近一层循环或 `switch`。`continue` 跳过本轮剩余语句，作用于最近的外层循环（在 `switch` 内仍指向外层循环）。不支持带标签的跳转。

按编译目标保留代码用 [`when`](when.md)，不要用运行时的 `if` 代替。

| 循环 | `continue` 之后 |
| --- | --- |
| 三段式 `for` | 先执行更新，再检查条件 |
| `while`、条件式 `for` | 重新检查条件 |
| `do while` | 检查末尾条件 |
| 无条件 `for` | 开始下一轮 |
| 范围 `for` | 下一个元素；没有则结束 |

`return` 结束当前函数，不只是当前循环。条件式循环里若更新写在 `continue` 之后，可能造成死循环，需自行保证进度。

## 跳转与清理

`return`、`break`、`continue`、异常和取消都会清理**实际离开**的作用域；未离开的外层块不提前执行其 `defer`。多个 `defer` 后登记的先执行。

## 下一步

入门总览：[01-basics](01-basics.md)。拆成函数与模块：[02-functions-modules](02-functions-modules.md)。