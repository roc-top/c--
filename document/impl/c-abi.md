# C ABI 与 TUN 接入提案

状态：分阶段设计。固定参数 extern、cptr、char[] copy-in/copy-out 和协程 errno 已实现，现行规则见 [C ABI 使用说明](../language/10-c-abi.md)。本文其余可变参数、目标绑定和异步等待仍为提案。用户已确定：cptr 不透明；string 不跨 ABI；输入输出文本均使用 char[]。本文其余语法及实现细节为建议。

## 目标与边界

让 c-- 通过 libc 访问 Linux TUN、macOS utun，形成可复用于其他 C 库的接口。第一目标是创建设备并正确收发 IP 包，不在同一次改造中实现 VPN 加密、登录、系统路由、DNS 或图形界面。

起草时的基线：词法已有 EXTERN，Parser::parsePackages 未处理它，函数声明要求函数体；标准库使用 registerBuiltins 注册的内部函数映射到运行时。不能以内部 C 调用已存在推断用户 extern 已实现。

## 1. 不透明 cptr

cptr 是目标平台指针宽度的原生地址值，不是 GC 对象引用，不附带类型参数。

允许：变量、字段、参数、返回值、赋值、同类型相等比较，以及与 null 比较；默认值 null。禁止下标、解引用、算术、排序、与整数/string/对象/数组转换。首版不增加隐式 bool 转换，使用 p != null。

C 分配对象的生命周期由对应 C 函数负责；GC 不跟踪或释放 cptr 指向的内存。不允许用 cptr 长期指向 c-- 对象或借用数组。无类型指针无法防止把 SSL_CTX 地址错传给 SSL 函数，调用者负责配对 API。

```cpp
// 提案语法，不是可编译示例。
extern cptr malloc(uint64 size);
extern void free(cptr address);
cptr memory = malloc(4096);
if (memory != null) { free(memory); }
```

示例 uint64 对应本提案首批 64 位 LP64 目标的 size_t，不是跨平台 typedef。

## 2. extern 函数

```cpp
extern int close(int fd);
extern int64 read(int fd, char buffer[], uint64 count);
extern int64 write(int fd, char buffer[], uint64 count);
public extern cptr some_library_create();
```

extern 是顶层函数修饰符，声明以分号结尾，无函数体。支持 public extern 导入；禁止 extern 类成员、构造函数、extern 变量和外部符号重载。相同 C 符号的所有声明必须一致，跨模块检查；不同模块通过导入别名区分语言名，不改变 C 符号。未被使用的声明不应强制引入链接依赖。

按目标 C ABI 生成调用，不能沿用 c-- 内部语言调用约定；目标符号前缀由对象格式处理，不由用户手写。C++ 对外使用 extern "C" 并在边界捕获异常。

首版允许固定宽度整数、float/double、bool、cptr、char[] 参数和 void 返回；char[] 不允许作为返回类型。拒绝 string、类、var、多维数组、其他元素类型数组、结构体按值传递、函数指针和回调。

char 标量的有符号性不自动等同平台 C char；跨平台单字节整数应使用显式位宽类型。bool 对应 C _Bool，不能替代 int 或 Win32 BOOL。

C 的 long、size_t、ssize_t、socklen_t 宽度必须来自目标绑定；固定宽度整数、float/double、bool、cptr、char[] 已在 Linux/macOS x86_64/arm64 与 Windows x64 上按各目标 C ABI 调用。不能把 LP64 的 `long` 套到 Windows LLP64。变参与结构体按值仍未做。

## 3. char[]：调用期间借用字节缓冲区

extern 形参 char[] 在 C ABI 上降为单个 void*/char* 指针，不传数组头、不自动附加长度。长度/容量由另一个整数参数显式传递。c-- 普通函数数组传递规则不变。

约定如下：

- 元素按原始 8 位字节交换，包含 0 和 128..255；不做编码、符号扩展或零终止转换。
- 整个有效范围 [0, length) 可读写，capacity 不代表允许写入的范围。调用者为输出数组建立所需 length。
- C 不得保存、释放、扩容缓冲区，也不得返回指向借用缓冲区的 cptr。需保留数据的 API 必须先由 C 分配独立缓冲区。
- 不提供从数组提取可逃逸 cptr 的接口；转换仅发生在 extern 调用点。
- count 等参数与数组长度的关系无法对任意 C 函数自动推断。包装函数负责校验，例如 read 的 count <= buffer.length；错误 C 声明或越界写会破坏进程，C ABI 不是内存安全隔离。
- 同一调用重复传同一数组/重叠存储，首版在运行时拒绝，避免别名转换语义不明确。不同任务不得同时使用正在借用的数组。
- 返回后保留数组长度、容量；C 写入的元素可见，即使函数返回错误码。实际有效字节数由 C 返回值决定。
- 空数组向 C 传 NULL；调用方只可将它用于接受 NULL/0 的接口。若 API 要求非 NULL 哨兵，应分配非空数组。

### 首版采用临时原生缓冲区

当前数组既可能来自共享堆，也可能经优化放入可增长语言栈，扩容还会替换存储。因此不能仅保根后直接泄露 data 地址。

建议 v1：每个 char[] 参数复制到按目标 max_align_t 对齐的、地址稳定的原生缓冲区，调用返回后将全部 length 字节复制回原数组。长度为零不分配。避免直接暴露会移动的语言栈地址，原生缓冲区不能使用可搬迁的语言栈。此为调用期间借用的实现策略，不保证零拷贝。

调用前完成所有实参求值和检查；锁定数组对象及实际存储的借用状态，阻止其他协程通过别名读写/扩容；保根并记录长度，再复制。锁的顺序和取消展开必须与现有 atomic/数组协议统一。等待借用锁可挂起；真正进入 C 后不得因取消提前释放缓冲区。C 返回后快照 errno、复制回、释放缓冲区与借用锁，再递送取消/异常。

无回调的首版不允许 C 重入语言运行时。异常路径必须释放已准备的部分参数，不能因第二个参数准备失败泄漏第一个。

后续只有在能证明地址稳定、借用排他和 GC/栈搬迁安全时，才增加直接借用优化，外部可观察语义保持一致。内核要求特别对齐或持久注册的缓冲区不属于 v1。

## 4. 文本双向都使用 char[]

```cpp
char path[] = toBytes("/dev/net/tun");
path[] = '\0'; // 仅 C 字符串接口需要；不改变 string。
```

string 作为 extern 参数和返回值均报编译错误。C 输出写入调用者提供的 char[]，返回实际字节数，由 c-- 在验证范围后解码。是否包含末尾零由具体接口约定，C ABI 不自动扫描 strlen，也不自动解码。

API 只返回 const char* 时，可接为 cptr，再用 C 的有界复制函数/适配函数写入 char[]；不得引入隐式 string 返回转换。

## 5. 错误、errno 与调度

保留 C 原始返回值，不自动将 -1、NULL 转换成异常。提议 @std.cabi.lastErrno() 返回当前协程最近一次 extern 调用的 errno 快照。

errno 必须在 C 返回后、任何分配/缓冲区复制/清理或调度切换前，在同一个宿主线程中读取。不能返回后另调 __errno_location()/__error() 再期望读取同一线程的 errno；成功时 errno 可能陈旧，仅在 API 指明失败时解释。

普通 extern 同步执行，会占用工作线程；go/await 不自动把它变成异步。首个 TUN 探针可使用专用进程和非阻塞 FD，生产收发必须增加运行时 FD 可读/可写等待，不能忙轮询，也不能把任意 FD 假装为 std.net 的内部 handle。

需定义 FD 的注册/注销、关闭与等待竞争、任务取消、句柄复用防护。EAGAIN 等待就绪后重试，EINTR 按接口规则重试。close 在不同系统上处理 EINTR 的行为不同，不能通用地盲目重复关闭。

## 6. 直接 TUN 所需的第二阶段能力

仅实现固定参数 extern 不足以直接访问全部系统接口。

### 受限制的可变参数

```cpp
extern int open(char path[], int flags, ...);
extern int ioctl(int fd, uint64 request, ...);
```

以上签名仅示意首批 LP64 目标；实际绑定来自目标头文件。不能将 libc ioctl 偷换成固定三参数声明，即使某台机器碰巧能运行。

可变实参只允许 C 标量、cptr 和同步 char[] 借用；执行 C 默认提升（float→double，窄整数及 bool 按 C 整数提升），并实现目标 ABI 的变参规则。尤其验收 SysV x86_64 的寄存器信息和 Apple arm64 的栈变参规则。禁止仅完成 x86_64 后宣称跨平台支持。

### 结构体指针参数

TUN 使用的 ifreq、macOS 的 ctl_info/sockaddr_ctl 可作为按目标布局编码的 char[] 传入，首版不需要新增结构体值类型。但 sizeof、字段偏移、字段宽度、字节序、对齐和宏常量必须来自目标 SDK/头文件。

提议构建期用小型 C 探针生成 c-- 绑定模块及布局元数据。探针不承担运行期 TUN 业务；跨编译时不能在宿主执行目标探针，需预生成并按目标验证的绑定。禁止硬编码一个 ifreq 大小通用于所有平台，禁止仅通过 memset 风格全零数组就认为字段布局正确。超出 max_align_t 对齐及含需解引用的嵌套指针结构体暂不支持。

## 7. Linux TUN 验收路线

1. 根据目标头文件生成 O_RDWR/O_NONBLOCK/O_CLOEXEC、TUNSETIFF、IFF_TUN/IFF_NO_PI 和 ifreq 布局。
2. 编码零结尾路径，open /dev/net/tun。
3. 构造 ifreq 字节缓冲区，填写接口名和标志，ioctl(TUNSETIFF)。
4. read/write 读写完整 IP 包；明确 MTU 和最大包大小，缓冲区过小可能丢失包内容，不能当作 TCP 短读拼接。一次包写入不能盲目分拆重试。
5. 检查 errno、关闭 FD，验证设备和资源清理。persistent TUN 的生命周期另行配置。

创建/接入设备需要对应权限，不由语言自动提权。地址和路由配置独立验收。

参考：[Linux 内核 TUN/TAP 文档](https://www.kernel.org/doc/html/latest/networking/tuntap.html)。

## 8. macOS utun 验收路线

通过目标 SDK 的系统控制 socket 接口创建 utun，涉及 socket、ioctl 查询控制 ID、connect 和 getsockopt。常量、结构体和 socklen_t 来自 SDK 绑定，不能复用 Linux TUNSETIFF。

utun 帧含 4 字节网络序地址族头；读取时拆头，写入时补头，不能将整帧当纯 IP 包。检查实际系统返回的接口名，不假设名为 utun0。管理员权限、路由/DNS 设置和退出恢复独立处理。

该路线是直接系统接口实验，不等价于已完成 Apple Network Extension、签名或可发布 App。不得因此更改用户默认路由。

## 9. 实施顺序与验收

| 阶段 | 内容 | 通过条件 |
| --- | --- | --- |
| A | cptr、固定参数 extern、目标 ABI | C 测试库标量/指针往返，混合寄存器及栈参数 |
| B | char[] 同步借用、errno 快照 | 二进制无损、输出写回、GC/增长栈压力及错误展开 |
| C | 受限制变参、目标布局绑定 | 与原生 C 对照，两个 OS × 两个架构分别验证 |
| D | TUN/utun 系统探针 | 创建、包收发、错误和资源释放，显式标注权限要求 |
| E | 可取消的异步 FD 等待 | 多协程不被阻塞、关闭竞争和 FD 复用测试 |

具体回归：拒绝 extern string、数组返回及非法 cptr 操作；一致/冲突的跨模块声明；0/255/内嵌零；零长度缓冲；C 错误返回后部分写入；重叠借用拒绝；GC 与任务迁移后 errno 仍正确；不会泄漏临时缓冲；变参整数提升；空指针；取消中资源释放。缺少系统权限的集成测试必须报告 skip，不能报告成功。

当前 A/B 已有真实 C ABI 回归：macOS x86_64 与 Windows x64 实机通过，Linux/macOS/Windows 的 x86_64 与 arm64 目标文件可以生成。Windows arm64 标量调用与 AAPCS64 相同，尚未在 arm64 硬件上跑过。A/B 可先临时用 C 包装函数验证设备能力；只有 C/D 通过后，才宣称直接通过 libc 打通 TUN。动态库运行时加载、任意 C 回调、结构体按值、C++ ABI、零拷贝均不属于本轮。

## 10. 实现落点

- lexer / Type / AST：增加 cptr，extern 与变参标记。
- Parser / Sem：声明解析、符号一致性、禁止类型、借用检查及变参提升。
- IR generator / backend：区分语言 ABI 与 C ABI，目标参数/返回值、符号及变参 lowering。
- runtime：原生缓冲区、借用状态、GC 根、errno 快照、宿主栈调用与后续 FD 等待。
- driver / build：确认 --link 输入有效，原生对象/C++库链接依赖、目标 SDK 绑定生成。
- docs / test：不把提案示例放入可编译示例清单；每阶段验收后再更新语言权威文档。

## 待评审选择

建议采纳：extern char[] 隐式执行作用域受限的缓冲区转换；v1 copy-in/copy-out；空数组为 NULL；不透明 cptr 保持无类型；受限变参为独立阶段。

需要在实现前最终确定：借用状态如何与 atomic 协调、是否增加只读/只写借用标记、目标 C typedef 的语言表示。TUN 第一版不依赖这些扩展标记，但不能绕过借用与并发约束。
