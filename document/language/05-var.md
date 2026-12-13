# 动态值 var

`var` 是**带类型标签的容器**，不是“自动推导的静态类型”。你可以先后往同一个 `var` 里放 `int`、`string` 等，但取出来时要自己判断或断言。

## 基本用法

```cpp
int main() {
    var value = 18;                 // 保存的是 int，不是“未定类型”
    if (value is int) {
        int age = (int)value;       // 严格取出；类型不对抛 RuntimeError
        println("age: " ~ age);
    }

    value = "小明";
    println((string)value);

    value = null;
    if (value is null) {
        println("空");
    }
    return 0;
}
```

规则：

- `value is T`：按**保存时的真实类型**判断，不按数值范围猜（`var x = (int8)65` 是 `int8`，不是 `int`）。
- `(T)value`：类型必须精确匹配，否则抛 `RuntimeError`（可用 `try/catch`）。
- 静态值可以隐式装进 `var`；`var` **不会**隐式拆成静态类型。
- 未初始化的 `var` 是 `null`；也可写 `value = null`。
- 除了与 `null` 比较外，两个 `var` 不能直接 `==`；算术、比较、当条件用之前，先断言成静态类型。数值运算场景下，与静态数混合时按实现支持的规则处理——拿不准就先 `(int)value`。

## var 数组：`var a[]` 与 `var a = [...]`

```cpp
var items[];                           // 静态元素类型为 var 的数组；未初始化长度为 0
var values[8] = [18, "hello", true];   // 容量 8，长度 3
var boxed = [1, "x"];                  // 单个 var 保存数组引用，之后也可赋成标量
```

- **`var name[N]` / `var name[]`**：声明**var 元素数组**；`[]` 单独出现是数组声明，不是“空 var”。
- **`var name = [ ... ]`**：把**数组引用**装进一个 `var` 槽里，和 `var name = 18` 一样是“一个 var 容器”，只是当前内容是数组。
- 容量、长度、`[]` 追加、下标与扩容规则同 [数组与字符串](04-arrays-strings.md)；长度已知时仍应优先定长使用，避免无谓扩容。

```cpp
int main() {
    var values[8] = [18, "hello", true];
    values[] = null;                   // 追加元素
    for (var item : values) {
        if (item is string) {
            println((string)item);
        }
    }
    return 0;
}
```

元素在 64 位目标上各占 16 字节，标量直接内联，不必为每个整数再分配堆对象。

## 动态对象字面量

花括号对象字面量产生装在 `var` 里的动态对象：

```cpp
int main() {
    var person = {name: "小明", age: 20};
    println((string)person.name);
    person["age"] = 21;
    person.remove("age");
    string keys[] = person.keys();
    return 0;
}
```

支持：

- 字段读写：`obj.field` / `obj["key"]`
- `keys()`：返回**独立键快照**（`string[]`），不是挂在内层容器上的 live 视图
- `remove("key")`：删除字段；`obj["k"] = null` **只把值设为 null，不删除键**
- **读缺失字段**报错；**写缺失字段**创建条目
- 直接 `for (var v : obj)` 按**插入顺序**遍历**浅值快照**；嵌套容器仍共享引用
- 也可以把数组引用或类实例装进 `var`（运行时标签区分）

**不支持**：根据 `var` 做动态方法分派。`keys()`、`remove` 等是语言规定的操作，不是“在对象里找一个叫这个名字的可调用字段”。

## 与并发

`var` 可用在参数、返回值、字段、`go` / `await` 结果上。共享的 `var` 槽位可用 `atomic(value)` 隔离；整张 `var` 数组用 `atomic(values)`。注意 16 字节读写本身不是硬件保证的单指令原子操作，隔离靠语言的 `atomic` 协议。

## 下一步

错误处理：[异常与 defer](06-exceptions.md)。
