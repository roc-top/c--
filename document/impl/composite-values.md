# 复合值表示

本文规定复合值的设计。数组与字符串的**语言规则**见 [language/04-arrays-strings.md](../language/04-arrays-strings.md)；实现见 [array.md](array.md)、[string.md](string.md)。`atomic` 见 [atomic.md](atomic.md)。

字符串在栈上是`Data*` 和字节长度两个机器字；回收根是 `Data*`。数组采用共享对象。对象是 `Object*`。堆不移动，对象引用仅在对象存活期间有效。`atomic` 支持标量槽和数组对象。

编译器何时把数组、对象、字符串缓冲或 `var` 载荷放进当前帧或只读段，见 [frame-layout.md](frame-layout.md)「复合值何时可放进当前帧」。默认档：未内联传参即逃逸，靠内联与小拷贝；深度档：Go 式过程间逃逸，并在扩栈时改写参数区。不确定则留在堆上。语言语义（`T a[]` 可增长、`T a[N]` 定长、对象按引用共享）不变。

## 字符串

字符串采用 UTF-8 只读缓冲。栈上是`Data*` 和字节长度两个机器字，回收根是 `Data*`。语言层索引、切片与拼接见 [language/04-arrays-strings.md](../language/04-arrays-strings.md)；表示与 GC 见 [string.md](string.md)。

## 数组

语法与共享语义见 [language/04-arrays-strings.md](../language/04-arrays-strings.md)；对象表示与扩容见 [array.md](array.md)。不再采用复制三字段数组头、扩容后别名分离的目标方案。`T a[N]` 的长度固定为 `N`，不能追加；`T a[]` 可以增长。长度已知且不逃逸时，优化可将定长数组进帧/rodata。

## 对象

对象的创建、共享、参数与返回值、布局、栈上分配和 GC 规则统一见 [object.md](object.md)。

## atomic

`atomic` 支持数组对象，也支持标量槽，例如局部 `int`、`char`，以及 `obj.count` 这种对象上的标量字段。括号里可以列出多格，作为同一次访问：任一格被写，这一组就等待；进入前读到的值有任何一格变化，这次进入就重试。

`atomic(obj)`、`atomic(s)` 不接受；`atomic(a)` 隔离数组，完整规则见 [array.md](array.md)。对象、字符串和数组都不是一格标量；数组作为独立的对象级目标处理。字符串字节和数组元素不跟着对象字段一起锁。替换对象里的字符串头或数组头，锁的是调用方另行列出的标量槽；仅列出对象本身并不覆盖这些头指向的缓冲。
