# 函数与模块

## 函数

写出返回类型、名字、参数列表和函数体。`void` 表示没有返回值。

```cpp
int add(int a, int b) {
    return a + b;
}

void greet(string name) {
    println("你好，" ~ name);
}

int main() {
    greet("C--");
    return add(2, 3) == 5 ? 0 : 1;
}
```

### 重载

同名函数只要参数个数或类型不同即可重载。返回类型不同、参数相同则不行。

```cpp
int max(int a, int b) {
    return a > b ? a : b;
}

double max(double a, double b) {
    return a > b ? a : b;
}
```

### 命名参数

调用时可以用形参名指定实参：`connect("roc.top", timeout: 5000)`。位置参数必须写在命名参数前面。每个形参只能传一次；未知名字、重复名字、缺少参数都是编译错误。

```cpp
void connect(string host, int port, int timeout) {
    println(host ~ ":" ~ port ~ " timeout=" ~ timeout);
}

int main() {
    connect("roc.top", timeout: 5000, port: 443);
    connect(host: "roc.top", port: 80, timeout: 1000);
    return 0;
}
```

- 方法、构造函数、基类初始化和 UFCS 使用同一套规则。UFCS 的接收者仍占第一个形参，不能再用名字指定它。
- 重载仍按参数个数和类型选择，不靠形参名区分。名字只用来把实参对上已选定函数的形参。
- 实参按源码从左到右求值，每个表达式只执行一次；传入函数时再按形参顺序排列。
- 公开函数的形参名属于调用约定。改名后，使用该名字的调用需要一起改。

### 尾随逗号

函数声明、调用、构造和数组字面量允许在最后一项后面再写一个逗号。单项、多项都可以。连续逗号、只有逗号的列表仍然报错。

```cpp
void Button(
    string text,
    int width,
    int height,
    bool enabled,
) {
}

int main() {
    Button(
        "保存",
        width: 120,
        height: 40,
        enabled: true,
    );
    int xs[] = [1, 2, 3,];
    return xs.length > 0 ? 0 : 1;
}
```

### Lambda 与函数类型

函数类型写成 `(T, U) => R`。没有参数时写 `() => R`。`void` 表示没有返回值。

```cpp
int apply((int)=>int f, int x) {
    return f(x);
}

int main() {
    (int)=>int add1 = (int x) => x + 1;
    println(apply(add1, 3) ~ "");
    return 0;
}
```

Lambda 写成 `(参数) => 表达式` 或 `(参数) => { 语句 }`。参数可以带类型；如果上下文已经给出函数类型，参数类型可以省略：

```cpp
(int, int)=>int add = (a, b) => a + b;
```

Lambda 按引用捕获外层局部变量、形参和 `this`。捕获发生在堆上的单元里，所以 lambda 返回之后，只要这个函数值还在，被捕获的变量就还活着。外层后来改这个变量，lambda 再读到的是新值。

```cpp
int n = 10;
(int)=>int addn = (int x) => x + n;
n = 20;
println(addn(5) ~ "");   // 25
```

当前限制：

- 没有期望函数类型时，lambda 参数必须写出类型。
- 函数值可以和 `null` 比较，也可以赋 `null`；调用空函数值会在运行时报错。
- 函数值暂不能装进 `var`，也不能做成数组。
- 通过函数值调用时暂不支持命名参数。
- `go` / `await` 仍只接受具名函数或方法，不能直接启动 lambda。

### 调用约定上的小限制

普通函数调用没有特别的参数个数硬上限；但通过 `go` / `await` 启动的调用（含实例方法的隐藏 `this`）最多 **32** 个参数。实例方法若要 `go`，显式参数最多 31 个。详见 [并发](07-concurrency.md)。

## UFCS：像方法一样调用自由函数

若 `recv.f(a)` 在类型上找不到方法 `f`，编译器会改写为自由函数调用 `f(recv, a)`（若存在匹配重载）。标准库大量使用这种写法：

解析顺序与边界：

1. **实例成员优先**（含继承来的成员）。成员存在但不可访问、不是方法或签名不匹配时**直接报错**，不会回退到自由函数。
2. 没有同名成员时，再在当前模块可见的自由函数中查找（含 `import { ... }` 进来的函数）。
3. `包别名.调用` 与 `Type::静态成员` **不走** UFCS。
4. 自由函数名被局部变量、形参或字段遮蔽时拒绝 UFCS。
5. 接收者参与第一个形参的个数、类型与转换检查；接收者表达式在语义上**只求值一次**（链式 `x.f().g()` 逐步以返回类型检查下一步）。
6. 纯语法阶段不能断定是否 UFCS。小数点词法歧义时，数值字面量建议写 `(1).square()` 而不是 `1.square()`。

```cpp
import @std.string;

int main() {
    string s = "你好";
    char bytes[] = s.toBytes();   // 实际是 toBytes(s)
    return bytes.length > 0 ? 0 : 1;
}
```

自己的工具函数也可以：

```cpp
string twice(string s) {
    return s ~ s;
}

int main() {
    println("哈".twice());
    return 0;
}
```

## 模块与 import

C-- **没有**单独的 `module` 声明语法；模块就是源文件路径。

| 写法 | 含义 |
| --- | --- |
| `import a.b;` | 加载项目根下的 `a/b.c--` |
| `import @std.io;` | 标准库模块 |
| `import @pkg.mod;` | 依赖包（见 `config.json`） |
| `import util as u;` | 整个模块起别名 |
| `import util { Foo, bar as baz };` | 只导入列出的公开名字 |
| `import util.math { PI, add as plus, ..., hour };` | 列出若干符号；`...` 表示其余 `public` 成员仍用原名导入 |

```cpp
import @std.io;
import @std.exception { Exception, RuntimeError };
import common.math as math;

int main() {
    println(math.add(1, 2) ~ "");
    return 0;
}
```

规则要点：

- 路径 + 文件名即模块名（例如 `utils/math.c--` → `utils.math`）；不要求单独的 `package` 声明。
- `import` 可以写在顶层的 [`when`](when.md) 里。只有该分支被当前目标选中时才加载模块。
- 只有标记为 `public` 的顶层声明才能被其他模块导入。
- 不能通过 `import` 再导出别人的名字。
- **不能** `import utils` 导入整个目录；普通依赖写 `import @pkg.concrete_mod;`。如果 `dependencies` 声明了完整包名 `cminus.json`，则 `import @cminus.json;` 优先加载这个包根目录的 `index.c--`。入口文件可以继续导入包内模块。
- 首次 `import` 某模块时会执行该模块顶层变量（含 `const`）的初始化，顺序按依赖图；跨模块初始化须无环。
- 模块依赖不能成环，成环会在语义分析时报错。
- 单次编译单元最多 **255** 个源文件。
- 编译递归也有上限：解析期（表达式、一元运算符、块语句合计）最多 **1000** 层；
  语义期表达式树深度最多 **2000** 层（例如很长的 `a + b + ...` 链）。
  超限会报“嵌套层数超过上限”或“表达式嵌套过深”，请拆分代码。

### public 示例

`math.c--`：

```cpp
public int add(int a, int b) {
    return a + b;
}

int helper(int x) {   // 模块私有，外部 import 不到
    return x * x;
}
```

多文件项目更推荐使用 `c-- build` 与 `config.json`，见 [项目指南](../guides/projects.md)。macOS、Linux 和 Windows 都可以使用该子命令。

## 内建名字

下列名字由编译器注入，不必导入即可使用（若语义上需要也可再 `import @std.exception` 明示）：

- `print` / `println`
- `Exception`、`RuntimeError`、`TimeoutError`、`CancelledError`

## 下一步

组织状态与行为：[类与对象](03-classes.md)。
