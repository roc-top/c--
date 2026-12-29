# 入门与基础语法

## 最小程序

每个可执行程序需要一个 `int main()`。内建函数 `print` / `println` 不需要导入；它们只接受 `string`。

```cpp
int main() {
    println("hello");
    return 0;
}
```

`main` 的返回值是进程退出码：`0` 表示成功，非 `0` 表示失败。

## 注释与标识符

```cpp
// 单行注释
int 年龄 = 18;          // 标识符可用中文、希腊字母等 Unicode 字母
int α = 1;
```

## 基本类型

| 类型 | 含义 |
| --- | --- |
| `bool` | `true` / `false` |
| `char` | 单字节（原始缓冲、ASCII）；不是 Unicode 码点 |
| `wchar` | Unicode 标量 U+0000～U+10FFFF（不含代理区） |
| `int8` / `uint8` | 8 位整数 |
| `int16` / `uint16` | 16 位整数 |
| `int` / `uint` | 32 位整数 |
| `int64` / `uint64` | 64 位整数 |
| `float` / `double` | 单/双精度浮点 |
| `string` | 不可变 UTF-8 字符串 |
| `var` | 带类型标签的动态值（见 [05-var](05-var.md)） |
| `void` | 仅用于无返回值的函数 |
| `(T, U) => R` | 函数类型，见 [函数与模块](02-functions-modules.md) |

整数字面量会按大小自动放进合适的类型：一般先是 `int`，装不下再升到 `int64` / `uint64`。

```cpp
int n = 18;
int64 big = 3000000000;
double pi = 3.14;
bool ok = true;
wchar ch = '中';
string name = "小明";
```

### char 与 wchar 字面量

- 词法上：解码后为**单字节**的字符字面量类型是 `char`；其余（含中文、`'😀'`、`'\u4E2D'`）是 `wchar`。`\xFF` 是单字节 `char`；`\u00FF` 是 `wchar`。
- 中文等文本用 `string`，不要赋给 `char`。
- `wchar` 默认零值是 U+0000。非法标量（代理区、超范围等）在编译或运行时报错。
- `char` 可显式转成 `wchar`（非 ASCII 字节转 wchar 得 U+0000）；`wchar` 不隐式参与整数算术。

相邻字符串字面量在编译期拼接：

```cpp
string s = "你好" "，世界";
```

双引号是普通字符串。需要把表达式嵌进文本时，用反引号插值，见 [数组与字符串](04-arrays-strings.md#插值)。

## 变量

声明时写类型。未显式初始化时：数值为 `0`，`bool` 为 `false`，`string` 为**空串 `""`**，类与数组引用为 `null`，`var` 为 `null`。

```cpp
int total;          // 0
string msg;         // ""
Dog dog;            // null（类引用）
int rows[];         // null（数组引用，与已分配的空数组不同）
```

可用 `const` 修饰变量（表示初始化后不可再赋值），函数本身没有 `const` 修饰符。函数内**不支持** `static` 局部变量；全局变量和类的 `static` 字段可以。

局部变量必须在声明之后才能使用：

```cpp
int main() {
    // println(x);   // 错误：此时还看不见 x
    int x = 1;
    println(x ~ ""); // 需要拼成 string 才能 println；或用字符串字面量
    return 0;
}
```

更自然的写法是直接打印字符串：

```cpp
int main() {
    int x = 1;
    println("x = " ~ x);   // 数值会转成十进制文本再拼接
    return 0;
}
```

## null

`null` 是独立的空值字面量，**不是**数字 `0`、`false`、空字符串或“空对象占位”。不能写成 `null` 类型的变量。

| 目标类型 | 能否赋 `null` | 含义 |
| --- | --- | --- |
| `var` | 是 | 带空值类型标记 |
| 类引用 | 是 | 无对象 |
| 数组引用 | 是 | 无数组（≠ `int a[]` 已分配的空槽） |
| `string` | **否** | 只能用 `""` |
| 数字、`bool`、`char`、`wchar` | 否 | 用各自零值，不用 null |

```cpp
var value = null;
User user = null;
string text = "";
// string text = null;  // 类型错误
// int n = null;        // 类型错误
```

- `x is null`、`x == null` / `!= null` 适用于 `var`、类、数组；`string` 与标量不能与 `null` 比较。
- `null` 不能直接当 `if`/`while` 条件，也不参与算术。
- 动态对象里“字段缺失”和“字段存在且值为 null”是两种状态（见 [var](05-var.md)）。

类对象的 `==` / `!=` 比较**引用是否同一**（类型须相同或可继承），不比较字段内容。`null` 引用在条件中为 false；非空对象为 true。

## 运算符

常见算术、比较、逻辑都支持。`&&` / `||` 短路；三元运算 `?:` 可用。

```cpp
int a = 3 + 4 * 2;     // 11
bool b = a > 10 && a < 20;
int c = b ? 1 : 0;
```

位运算：`&` `|` `^` `~` `<<` `>>`。较小整数类型在运算前会按 C 风格提升。有符号和无符号运算都按结果位宽取模（回绕）：`2147483647 + 1` 得到 `-2147483648`。

**除零（语言约定）**：整数或浮点**除法**、整数**取模**（及对应的 `/=`、`%=`）在除数为 0 时结果为 `0`，不抛异常。浮点 `0.0/0.0` 仍得 `0`（正零），不是 NaN。

类型转换写成 `(T)expr`：

```cpp
int x = (int)3.9;      // 截断为 3
double y = (double)x;
```

`is` 用来做类型/空值判断（对 `var`、类继承、`null` 很常用）：

```cpp
if (dog is null) { ... }
if (animal is Dog) { ... }
if (value is string) { ... }
```

### 浮点与条件

`float` / `double` 使用硬件 IEEE 语义（NaN、±0、无穷、次正规数）。在条件里：**NaN 为真**，**正零与负零为假**。NaN 不等于自身；NaN 参与有序比较为假。

字符串条件：空串为 false，非空为 true（与 [数组与字符串](04-arrays-strings.md) 一致）。

`var` 作条件时按它当时装的值判断，规则与上面相同。`(bool)value` 也是这套真假，不是只看最低位。`var` 里装的是数组时，运行时抛 `RuntimeError`，空数组引用也一样：`int a[] = null; var v = a` 之后 `v is null` 为真，`if (v)` 仍抛错。`if (a)` 在编译期就被拒绝。空对象引用装进 `var` 后 `is null` 为真，当条件为假。

## 控制流

`if` / `while` / `do` / `for` / 范围 `for` / `break` / `continue` 的完整规则（大括号必填、多种 `for` 形式、`string` / `lo..hi` / `keys()` 遍历、`continue` 落点表）见 [流程控制](control-flow.md)。下面只保留常见写法：

```cpp
int abs(int n) {
    if (n < 0) {
        return 0 - n;
    } else {
        return n;
    }
}

int sumTo(int n) {
    int total = 0;
    for (int i = 1; i <= n; i++) {
        total += i;
    }
    return total;
}
```

### switch

`switch` 支持 `int` 族、`char`、`wchar`、`bool`、`string`。每个分支是**花括号块**，**没有贯穿（fall-through）**；每个分支必须以 `break` / `return` / `throw`（或指向外层循环的 `continue`）显式结束。

```cpp
void describe(int score) {
    switch (score) {
        case 90..100 {
            println("优秀");
            break;
        }
        case 60..89 {
            println("及格");
            break;
        }
        default {
            println("继续加油");
            break;
        }
    }
}
```

要点：

- 表达式只求值一次。
- 整数可用闭区间 `a..b`；多个常量可用逗号并列。
- `char` / `wchar` 的字符范围只能落在同组 ASCII：`'0'..'9'`、`'A'..'Z'`、`'a'..'z'`。
- 所有 case **不得重叠**，编译期检查（含 Unicode 集合展开后的码点）。
- `default` 可省略；若有，必须放在最后。

`wchar` 还可以按 Unicode 属性匹配。Category **只有**三个：

- `Unicode.Category.Letter`
- `Unicode.Category.DecimalNumber`
- `Unicode.Category.Punctuation`

Script 使用 `Unicode.Script.<规范名>`，编译器接受 Unicode 16.0.0 的全部 **170** 个 Script 规范名（例如 `Unicode.Script.Han`、`Unicode.Script.Latin`、`Unicode.Script.Hiragana`）；完整名单、重叠规则、不支持项见专章 [switch 分支匹配](switch.md)。

```cpp
void kind(wchar ch) {
    switch (ch) {
        case Unicode.Script.Latin {
            println("拉丁文字系统");
            break;
        }
        case Unicode.Script.Han {
            println("汉字文字系统");
            break;
        }
        case Unicode.Category.DecimalNumber {
            println("十进制数字字符");
            break;
        }
        default {
            println("其他");
            break;
        }
    }
}
```

## 下一步

把多路分支与 Unicode 集合用全：[switch 分支匹配](switch.md)。然后学习如何拆成函数和模块：[函数与模块](02-functions-modules.md)。