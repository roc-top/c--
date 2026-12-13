# 原生后端与运行时

[文档中心](../README.md) · [命令行用法](command-line.md) · [设计总览](../design.md) · [实现分篇](../impl/native-backend.md)

本页汇总**当前可用能力与工程行为**（面向使用者）。管线与 ABI 细则见 [design.md](../design.md) / [impl/native-backend.md](../impl/native-backend.md)。涉及 System V / SSE 的描述针对 x86-64；其他平台的调用约定由目标配置决定。构建步骤见 [源码构建指南](build-from-source.md)。

## 代码生成

原生后端直接生成目标架构机器指令，不经过 C 代码、汇编文本或 LLVM。默认自动调用系统工具链完成链接，直接输出可执行文件；中间目标文件自动清理。

```sh
cmake -S . -B build
cmake --build build -j 4
./build/c-- app.c--
./app
```

例如 `app.c--`：

```cpp
int sum(int n) {
    int total;
    for (int i=1; i<=n; i++) {
        total+=i;
    }
    return total;
}
int main() {
    return sum(10)==55 ? 0 : 1;
}
```

## 类型与表达式

当前支持有符号和无符号整数、`bool`、`char`、`wchar`、局部变量、默认零值、转换、算术与位运算、短路逻辑、三元表达式、分支、普通循环、`break`/`continue`、自由函数、递归、UFCS 和本地模块函数调用；已接入 `go`、`await 调用`、`await { ... }`、协作式 GC、类实例和实例字段。入口必须是 `int main()`，依赖模块与入口一次性编译。

x86-64 macOS/Linux 的外部调用采用 System V ABI，前六个整数参数使用寄存器，其余使用栈；调用点保持 16 字节栈对齐。操作数及实参从左到右求值。除法、取模的除数为零时返回零；运行时无效的 `wchar` 转换报告中文错误和语言调用栈，并以状态 1 退出。运行时维护语言调用栈；源码调试支持范围见 [调试指南](debugging.md)。

默认输出路径为第一个源文件去掉扩展名，例如 `app.c--` 生成同目录下的 `app`；无扩展名时追加 `.out`。可以使用 `-o 路径` 指定名称。成功时静默，链接失败不覆盖旧产物。macOS 默认使用 Mach-O，Linux 默认使用 ELF，Windows 默认使用 COFF/PE 并追加 `.exe`。

需要保留目标文件时使用 `--type=obj`，例如 `./build/c-- --type=obj app.c-- -o app.o`。此模式支持 x86_64/arm64 与 macOS/Linux/Windows 的组合；跨平台输出目标文件不等于具备对应平台的链接器、SDK 或运行环境，完整链接需要与宿主匹配的目标平台资源；Linux 发行包可附带 Windows 交叉链接资源。默认架构跟随宿主；Apple Silicon 可原生构建 ARM64，运行 x86-64 产物时需要 Rosetta，并须使用匹配架构的运行时库。

## 对象与运行时

已支持全局变量和类静态字段、动态数组及数组遍历、实例和静态方法、继承字段初始化、安全向下转换，以及 `float`/`double` 的 SSE 运算与类型转换。全局存储先统一置零，再按依赖优先、模块内源码顺序初始化；引用全局值始终参与 GC 保根。对象初始化先置零，再从基类到派生类按字段声明顺序执行初始化器。向下转换不匹配时报告中文运行时错误，空引用保持为空；`a is Dog` 走同一条类描述链但只返回真假，空引用与不匹配都为假。浮点条件中正负零均为假，NaN 为真，比较遵循 IEEE 无序规则；浮点除数为正负零时返回零。动态数组的 `capacity` 是容量、`length` 是有效元素数量；追加自动扩容，越界读取零值，普通越界写入报告运行时错误，遍历使用进入循环时的有效长度快照。已支持固定参数的 C ABI 外部函数声明。程序入口对接系统 ABI，模块调用及初始化使用稳定的语言链接符号。默认直接生成可执行文件，成功时不输出调试树；使用 `--check` 时只执行前端检查，不生成目标文件。

## 运行时链接

原生程序统一链接发行目录中的 `libcminus_rt.a`、C++ 标准库和线程库，以提供语言调用栈和栈空间检查；使用者无需额外命令：

```sh
./build/c-- app.c--
./app
```

```cpp
class Counter {
    public int value;
}
void add(Counter counter,int amount) {
    counter.value+=amount;

    counter.value+=amount;
}
int main() {
    Counter counter=new Counter();
    await {
        go add(counter,2);
        go add(counter,3);
    }
    return counter.value==10 ? 0 : 1;
}
```

协程使用 M:N 多工作线程、有栈、协作式调度；挂起任务的对象根继续受到 GC 保护。支持受限 await 并发清单、结果统一提交、try/catch/throw、defer 和一次性 Canceller；失败或取消先收束后代并完成清理。macOS、Linux、Windows 的 x86-64 构建都使用 16 KiB 预算起步、256 KiB 原地扩窗、之后整块搬迁（上限 4 MiB）的可增长语言栈，普通原生调用使用每工作线程的 g0 栈，外部 C 调用保留独立的地址稳定宿主栈；已支持标准流、文件和 TCP/UDP 异步等待；没有信号式异步抢占，循环检查默认开启，`--safepoints=off` 可关闭；任务可在不同工作线程上恢复，Windows 只把正在执行语言栈或宿主栈的任务固定在其 M 上。用法见 [await 指南](await.md)。详见 [协程设计](../impl/coroutine.md) 和 [GC 协议](../impl/gc.md)。

后端阅读顺序：`src/irgen/Generator.cpp`（AST 到 LLVM 兼容 IR）→ `src/backend/SelectionDAG/`（SelectionDAG 构建）→ `src/backend/IRTranslator/`（DAG 到 MachineFunction）→ `src/backend/X86/`（x86/x86-64 目标下沉）→ `src/backend/MC/`（机器码与目标文件输出）。所有模块先通过语义检查，后端不修改 AST。

标准输入输出支持 `import @std.io;`：

```cpp
import @std.io;
int main() {
    int value;
    scanf("%d", value);
    printf("结果：%d\n", value + 1);
    "中文链式输出\n".printf();
    return 0;
}
```

`scanf` 的输出参数可以是变量、字段或有下标的数组元素，目标仅求值一次；只写回成功转换的参数，返回转换数量，首次读取即 EOF 时返回 -1。字符串结果受 GC 保护。`printf` 返回输出字节数。格式与类型通过描述符传给运行时，不直接套用系统可变参数 ABI。

当前格式支持整数 `d/i/u/o/x/X`、浮点 `f/F/e/E/g/G/a/A`、字符 `c`、字符串 `s` 和 `%%`；支持固定宽度、输出精度和扫描抑制 `*`，不支持动态宽度、扫描集合及 `%n`。`wchar` 的 `%c` 使用一个 UTF-8 标量。格式错误或类型不匹配报告中文运行时错误。标准输入输出等待时挂起当前协程，其他任务仍可运行。

本地 Hub 依赖支持 `dependencies` 的 `path` 或精确 `version`，自动生成 `cminus.lock` 和源码快照，并按模块缓存机器码和目标文件。网络 Hub 下载仍待实现。详见 [包与缓存规则](../impl/package.md)。

数组现在可以作为函数参数和返回值：

```cpp
int[] append(int values[], int value) {
    values[] = value;
    return values;
}
```

形参也可写 `int[] values`，返回数组保持引用语义，支持方法、UFCS 和协程调用；签名只写空维度 `[]`。

构造函数使用类名，不声明返回类型；`this` 表示当前实例，不能被赋值或用于静态语境：

```cpp
class Point {
    public int x;
    public int y;
    public Point(int x, int y) {
        this.x = x;
        this.y = y;
    }
}
// Point point = new Point(2, 3);
```

构造函数支持按参数类型、维数和数量重载，访问级别默认私有；未声明任何构造函数时保留隐式无参构造。重载按逐参数比较选择：精确类型优先，整数/浮点提升其次，其他允许的隐式转换再次；对象上转型优先匹配较近的基类。没有唯一最优匹配时必须显式转换实参，权限在选中重载后检查。重复签名报错，数组保持元素类型与维数匹配。构造函数只能由 `new` 调用，不继承基类构造函数，也不提供同类构造委托。

派生构造函数可写 `Child(int n) : Base(n) { ... }`，限定名称如 `lib.Base(n)` 也可以。仅允许初始化直接基类；省略时选择可访问的无参基类构造。基类实参可以读取本构造的参数、全局及静态成员，不能读取 `this`、实例字段或隐式调用实例方法。

`new` 的实参从左到右求值并保根，然后创建零值对象。各构造入口依次执行基类实参求值和基类构造，再执行本类字段初始化器，最后执行本类构造函数体。字段初始化器始终在类作用域解析，不会被同名构造参数遮蔽。隐式构造同样生成独立入口，统一支持 GC 保根、调用栈和栈保护。

函数内不支持 `static` 变量，嵌套块及 `for` 初始化段同样禁止。普通局部变量每次调用重新初始化；需要跨调用保存状态时使用全局变量或类静态字段。类静态字段中的引用持续参与 GC 保根。

运行时错误现在附带当前函数、源码文件、行列和语言调用链；子协程还会记录创建位置。错误报告完整输出语言调用链及协程创建链。该诊断元数据随普通构建生成，不依赖调试器符号。

生成函数在分配完整栈帧之前检查剩余栈空间，大型实参区也先检查；x86-64 与 arm64 的语言栈都先原地扩窗至 256 KiB、之后整块搬迁到更大的栈，运行时在独立于语言栈的 g0 栈执行。递归或大栈帧耗尽预算时报告中文错误并退出，不依赖事后处理非法内存访问。此检查针对生成代码的栈使用，不等同于捕获任意外部库内部的栈溢出。

固定参数的 C ABI 外部函数现在可这样声明：

```cpp
extern int puts(string text);
extern uint64 strlen(string text);
extern double sqrt(double value);
extern string strchr(string text, int character);

int main() {
    puts("C ABI 中文");
    double result = sqrt(6.25);
    return result == 2.5 ? 0 : 1;
}
```

支持 `public extern` 导出声明供其他模块导入，保留别名、UFCS 和协程调用。无参声明可写 `f()` 或 `f(void)`。同一个 C 符号跨模块必须使用一致的类型；未使用的外部声明不会产生链接依赖。

整数类型按其固定位宽映射到相应 C 整数，`int`/`uint` 固定 32 位；`bool` 对应 C `_Bool`/C++ `bool`，`float`/`double` 保留实际精度，`wchar` 对应 `uint32_t` Unicode 标量，不能用来替代平台自己的 `wchar_t`。原生后端支持 float/double 与有符号及无符号整数之间的转换，以及 float/double 的四则、比较和 XMM 传参/返回。浮点转无符号整数会先检查 NaN、负数和目标上界，超范围进入可捕获的 RuntimeError；无符号整数转浮点使用分段换算，保留高位语义。

原生后端按 System V 规则把整数参数放进 `rdi rsi rdx rcx r8 r9`、浮点参数放进 `xmm0-xmm7`，两套序列分别计数；浮点返回值放在 `xmm0`。`xmm14`/`xmm15` 与 `r10`/`r11` 保留给溢出重载和指令展开，不参与分配。`xmm14`/`xmm15` 不参与分配是为了让两个同时溢出的浮点操作数各有独立的中转寄存器，也让浮点常量提升、`float`/`double` 精度转换和与无符号整数之间的分段换算有稳定的临时寄存器。

`string` 参数转换为调用期间有效的只读、零结尾 `const char*`；外部函数不能保存这个临时指针供返回后使用，内嵌零字节遵循 C 字符串终止规则。返回 `string` 时复制借用的零结尾指针，空指针形成空串；不会释放外部内存。返回指针可以指向当前调用的输入缓冲区，复制完成后才释放临时缓冲区。每个协程独立持有缓冲区，挂起不会与其他协程混用。

当前只支持固定参数及上述标量类型，拒绝对象、数组、可变参数、裸指针、结构体和回调；外部函数声明必须匹配实际 C ABI，C++ 异常不能穿过生成代码。外部调用同步执行，`go`/`await` 不会自动将阻塞 C 调用转移到其他线程。系统已有链接资源中的符号可直接调用；自定义目标文件或静态库可以通过可重复的 `--link=文件` 参数传入，例如 `c-- app.c-- --link=libhelper.a`。项目及目标 `args` 中也支持该参数，配置路径相对项目根解析，命令行路径相对当前目录解析；各层链接输入按顺序累加。该参数只能用于可执行文件，输出不能覆盖链接输入。动态库的部署和搜索路径仍需另行配置。

