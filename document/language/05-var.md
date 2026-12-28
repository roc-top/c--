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

- `value is T`：按保存时的具体类型判断。`var x = (int8)65` 时 `x is int8` 成立，`x is int` 不成立。
- `value is integer`：`int8`、`uint8`、`int16`、`uint16`、`int`、`uint`、`int64`、`uint64` 都成立。
- `value is floating`：`float` 和 `double` 都成立。
- `value is numeric`：整数或浮点。`bool`、`char`、`wchar`、`string`、`null` 只匹配自己的 `is`。
- 这三个名字出现在 `var` 左边时是分类。同名类仍用在对象引用上，例如有 `class integer` 时写 `obj is integer`。
- 转到整数时接受任意整数标签，再按目标宽度截断或扩展。
- 算术、按位、移位和一元 `+` `-` `~` 按 C 的整数提升做。比 `int` 窄的先提升成 `int`：两个 `int8` 相加得到 `int`，`100 + 100` 是 `200`。`int` 与 `uint` 得到 `uint`，`int64` 与 `uint` 得到 `int64`，`int64` 与 `uint64` 得到 `uint64`。`float` 与 `float` 得到 `float`，有 `double` 则得到 `double`。有符号溢出按补码回绕。
- `(float)` 和 `(double)` 接受这两种浮点标签，再转换成目标精度。
- 其他 `(T)value` 要求标签一致，否则抛 `RuntimeError`（可用 `try/catch`）。
- 静态值可以隐式装进 `var`；`var` **不会**隐式拆成静态类型。
- 未初始化的 `var` 是 `null`；也可写 `value = null`。
- 比较的结果是 `bool`，可以直接写进 `if`：`if (a < b)`、`if (a == b)`、`if (a == 1)`、`if (a == null)`。
- 数值按值比较，整数和浮点互通：`1`、`(int64)1` 和 `1.0` 相等。字符串按内容比较，顺序与字符串本身的 `<` 相同。对象和数组按引用比较。种类对不上时 `==` 为假，例如数和字符串。对象、数组没有大小顺序，`a < b` 会抛 `RuntimeError`。
- 只要有一侧是 `var`，算术、按位和一元运算的静态类型仍是 `var`，运行时再按双方的实际类型做上面的转换。移位结果只看提升后的左边：左边是 `var` 时结果是 `var`，左边是 `int8` 时结果是 `int`。
- 写回看左边的静态类型。`int8 a += 100` 先算出 `int` 的 `200`，再写回 `int8`，值是 `-56`。`var a += 100` 留下这个 `int`，`a` 变成 `int`，值是 `200`。`++`、`--` 同样。
- `var` 可以直接当 `if` / `while` / `for` 的条件，也可以参加 `&&`、`||`、`!`。真假和里面的值相同：整数非零为真，`±0.0` 为假，`NaN` 为真，空字符串为假，对象非空为真，`null` 为假。`(bool)value` 用同一套规则。里面是数组时，运行时抛 `RuntimeError`。`int a[] = null; var v = a` 里的 `v` 仍是空数组引用：`v is null` 和 `v == null` 为真，`if (v)` 抛 `RuntimeError`。`if (a)` 编译失败。空对象引用同样 `is null`，但当条件为假。

## var 数组：`var a[]` 与 `var a = [...]`

```cpp
var items[];                           // 静态元素类型为 var 的数组；未初始化长度为 0
var values[8] = [18, "hello", true];   // 定长，长度 8，其余元素为 null
var boxed = [1, "x"];                  // 单个 var 保存数组引用，之后也可赋成标量
```

- **`var name[N]` / `var name[]`**：声明**var 元素数组**；`[]` 单独出现是数组声明，不是“空 var”。
- **`var name = [ ... ]`**：把**数组引用**装进一个 `var` 槽里，和 `var name = 18` 一样是“一个 var 容器”，只是当前内容是数组。
- 定长与可增长规则同 [数组与字符串](04-arrays-strings.md)。`var name[N]` 不能追加，长度保持为 `N`。

```cpp
int main() {
    var values[] = [18, "hello", true];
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
