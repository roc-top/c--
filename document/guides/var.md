# var 动态值

var 是保存带类型内容的容器，不是类型推导：

```cpp
int main() {
    var value = 18;
    if (value is int) {
        int age = (int)value;
        println("age: " ~ age);
    }
    value = "小明";
    println((string)value);
    return 0;
}
```

支持 bool、char、wchar、int8/uint8、int16/uint16、int/uint、int64/uint64、float、double、string 和空值。类型判断保留原类型：`var a = 'A'` 是 char；`var b = (int8)65` 是 int8；`var c = 65` 是 int。

- `value is T`：检查保存的类型，返回 bool，不按值域猜测类型。
- `(T)value`：严格取出对应类型；不匹配抛 RuntimeError，可用 try/catch 捕获。
- 静态值可自动包装为 var；var 不隐式解包到静态类型。
- 未初始化的 var 为 null；可写 `value = null` 和 `value is null`。
- 除与 null 的相等比较外，算术、比较、拼接及条件判断前，先显式断言为静态类型。

```cpp
var values[8] = [18, "hello", true]; // 初始容量 8，长度 3
for (var value : values) {
    if (value is string) {
        println((string)value);
    }
}
```

var 数组的容量、长度、下标和扩容规则与其他数组一致：`var values[8]` 创建初始容量为 8 的空数组，容量不是固定长度；`values[] = value` 追加并在需要时扩容。

var 可用作普通字段、静态字段、全局变量、函数参数和返回值，并支持 go/await。数组元素直接内联存储，每个值在当前 64 位目标上占 16 字节，标量无需单独分配包装对象。

支持 `atomic(value)` 对单个 var 隔离访问，也支持 `atomic(values)` 对整个 var 数组隔离访问。共享 var 的两个槽作为一个目标保护，可在块内改变保存的类型；读取和写入遵循同一套隔离规则。16 字节读写不是天然硬件原子操作。

```cpp
var count = 0;
atomic(count) {
    count = (int)count + 1;
}
```

当前未包含 dynamic 对象语法、普通对象或数组整体的包装、自动类型推导、动态方法调用及隐式数值转换。

可运行示例和回归见 [var.c--](../../test/e2e/var.c--)；布局及调用约定见 [var 设计](../../design/var.md)。
