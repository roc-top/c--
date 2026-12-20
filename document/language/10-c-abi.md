# C ABI：extern、cptr 与字节缓冲区

[语言指南](README.md) · [设计提案与后续阶段](../impl/c-abi.md)

本页描述当前实现的固定参数 C FFI。Linux/macOS 的 x86_64、arm64，以及 Windows x64/arm64 都会生成目标文件。Windows x64 上，thunk 入口仍走语言侧 SysV，对用户 C 符号的那次调用走 Win64（四个寄存器槽、32 字节 shadow、之后的栈参数）。Windows arm64 的标量与指针沿用 AAPCS64，没有 x64 那块 shadow。macOS x86_64 与 Windows x64 已跑过真实 C 函数。`long` / `size_t` 仍不在这批类型里，Windows 是 LLP64，不能把 Linux 的 64 位 `long` 套过去。

## 声明和链接

```cpp
extern int abs(int value);
extern cptr malloc(uint64 size);
extern void free(cptr pointer);

int main() {
    cptr memory = malloc(64);
    if (memory == null) { return 1; }
    defer free(memory);
    return abs(-42) == 42 ? 0 : 2;
}
```

extern 只能声明顶层函数，以分号结束，不能带函数体。无参数使用 `f()`。支持 `public extern` 及正常模块导入。同一个模块不允许重复声明或重载 extern；跨模块相同 C 符号必须具有一致签名。未调用的声明不引入符号依赖。

入口 main 和 cm_/__ 前缀的运行时符号保留，禁止通过 extern 覆盖。

参数支持固定宽度整数、bool、wchar、float、double、cptr 和一维 char[]，最多 32 个；返回类型支持这些标量和 void，不支持数组返回。禁止 string、var、对象、其他数组、可变参数、结构体值、回调。C typedef 需按目标准确映射，不能假设所有平台 C long 都是 int64；bool 对应 C _Bool。

编译器按目标 C ABI 传参。C++ 提供的接口需导出 extern "C"，异常必须在 C++ 内部处理。自定义对象/静态库使用 `--link=文件`，例如：

```sh
cc -c helper.c -o helper.o
build/c-- app.c-- --link=helper.o -o app
```

外部库、运行库及其依赖仍需由系统链接器正确找到；不提供运行时 dlopen 插件接口。

## 不透明 cptr

cptr 是目标指针宽度的原生地址，不是托管引用。支持默认 null、赋值、参数、返回值、字段、数组及相等/不等比较。禁止解引用、下标访问、算术、排序、隐式条件判断、整数转换及 var 装箱。使用 `pointer != null` 判断。

GC 不访问或释放 cptr 指向的内存；由调用者使用配对 C API 管理生命周期。编译器无法发现错用 SSL 对象类型、重复 free 等错误。

## char[] 同步传递

extern 中的 char[] 在 C 侧是单个缓冲区指针，不是数组对象，不隐含长度。调用方用额外参数显式传长度；输出数据也由 C 写入调用方提供的数组。

```cpp
import @std.string;
extern int puts(char message[]);
extern uint64 fread(char buffer[], uint64 size, uint64 count, cptr stream);

void show() {
    char message[] = toBytes("hello");
    message[] = '\0';
    puts(message);
}
```

文本输入输出都不自动编码、解码或添加零。数组可以包含所有字节值，包括内嵌零。C API 要求零结尾时由调用方追加。C 输出后，调用方验证返回长度，再显式解码对应范围。

当前实现对整个有效 length 复制到原生 malloc 缓冲区，调用结束后完整写回。capacity 不是可写长度。临时缓冲区保证地址稳定和原生基础对齐，避免暴露 GC 对象及可增长语言栈。空数组传 NULL；null 数组引用会抛 RuntimeError。

C 不得保留、释放或返回借用缓冲区的地址，不得越过 length 写入。实际 count 与数组长度的关系由调用者/包装函数检查，编译器不能推断任意 C API 的参数语义。错误 C 声明和越界写仍会破坏进程。

同一调用重复或重叠传入数组会抛 RuntimeError。借用使用运行时独占协调，其他任务对同一数组的受协调访问等待借用结束。含 extern 的程序启用共享访问路径并关闭相关栈数组优化。atomic 内本来禁止调用；运行时也拒绝在已进入 atomic 时借用数组。

## 宿主栈、错误和阻塞

C 函数经生成的原生 thunk 在运行时宿主栈同步执行，不能回调进入 c--。支持普通调用及 go/await 调用路径；C 调用会占用执行它的工作线程，go/await 不自动将其变为非阻塞 I/O。不要通过阻塞 read 接管生产 TUN 收发；可取消的非阻塞 FD 等待尚未增加。

保留 C 返回值，不自动将 -1 或 NULL 转为异常。`import @std.cabi;` 后使用 `lastErrno()` 读取当前协程最近一次实际 extern 调用的 errno 快照。快照在 C 返回后、写回和清理前获取，不受任务迁移或其他任务调用影响。成功返回的 C 函数可能不设置 errno，只在该 API 规定失败时解释。

## 尚未实现的 TUN 前置能力

Linux open/ioctl 的真实声明包含变参；ifreq 和 macOS 的控制 socket 结构体依赖目标头文件布局。当前不能通过伪造固定参数 ioctl 声明绕过这些 ABI 要求。下一阶段需受限变参和目标绑定，再增加非阻塞 FD 等待。当前实现不是已完成的 TUN VPN。
