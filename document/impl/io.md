# IO 与标准库 (std)

本文记录 IO 如何经 C ABI 接入原生后端，以及 `std/` 与模块导入的实现范围。

## 分层

```
用户代码 ── import @std.io ──▶ std/io.c--  (Stream、IOError，普通 C-- 代码)
                                  │ 调用内部函数 __io_*（仅标准库可调用）
                                  ▼
                       Lower：按 C ABI 调用 cm_io_*
                                  ▼
                 runtime_cabi.cpp：Stream 表 + 非阻塞/阻塞系统调用
```

- `__io_*` 在每个 `Parser` 的函数表里登记为内建，带 `intrinsic`（运行时符号）与 `cancellable` 标记；只有 `Parser::isStd` 为真的模块能调用，用户代码调用得到编译错误。
- `cancellable` 的内建被当作“可能抛出”，调用后插入 `cm_exc_pending` 检查，这样任务取消能沿清理表展开。

## C ABI 约定 (`cm_io_*`)

- 句柄是整数：0/1/2 为 stdin/stdout/stderr，文件从 3 起。
- 返回值非负为成功；`-errno` 为失败；`-ECANCELED` 表示任务被取消，同时留下取消状态。
- 读操作把结果留在句柄里，用 `cm_io_take(CmStr*, h)` 取走，避免跨 ABI 分配字符串。
- 每个流串行占用：并发使用同一流时排队等待（等待经 `blockingCall` 交出 P），不再返回 `-EBUSY`。
- 文本接口严格校验 UTF-8，非法返回 `-EILSEQ`；读块不会切断多字节字符。
- 等待可读/可写的地方挂起任务（`waitFd`），阻塞的 `read`/`write`/`open` 在系统栈上经 `blockingCall` 交出执行资格。
- 普通文件走阻塞路径，管道、FIFO、终端走挂起路径。

函数列表见 `src/runtime/cabi/runtime_cabi.h`：`open close read_line read_all read take write flush seek eof exists remove sleep strerror`，另有 `cm_task_cancel`。

### 取消与小栈

语言栈初始预算 16 KiB，保护区 928 字节；运行时不在语言栈上抛 C++ 异常。所有会在语言栈上挂起的入口（`cm_io_sleep`、fd 等待、`cm_await`、`cm_safepoint`）都使用不抛异常的 `Scheduler::suspendQuiet` / `safepointQuiet`：取消在系统栈上被吞掉，以返回值报告，再转成语言级待处理状态。

## 标准库

| 模块 | 内容 |
| --- | --- |
| `@std.io` | `IOError`（`code` 为 errno）、`Stream`（`readLine readAll read eof write writeLine flush seek position size close`）、`stdin() stdout() stderr()`、`open(path, mode)`、`readLine readAll inputEnded eprint eprintln flush` |
| `@std.file` | `exists remove readFile writeFile appendFile`，失败抛 `IOError` |
| `@std.time` | `sleep(ms)` |

`print` / `println` 仍是编译器内建，不需要导入。

## 模块导入

- `import @std.x;` 加载 `<stdRoot>/x.c--`；`import a.b;` 加载 `<项目根>/a/b.c--`；`import m {a, b as c}` 选择性导入，`{...}` 导入全部公开符号。
- 只有 `public` 的函数、类、全局变量可被导入；类连同基类链与方法一起导入，类不能改名。
- 名字冲突、循环导入、缺失模块、导入私有符号都是编译错误。
- 模块内符号在目标文件里带模块前缀（`cm$<模块>$函数`、`cm$g$<模块>$变量`），不同模块的同名函数互不冲突；不同模块的同名类目前报错。
- 标准库目录查找顺序：环境变量 `CMINUS_STD`、可执行文件旁的 `std/`、编译时写入的源码树路径 `CMINUS_STD_DIR`。尚无 install 规则。

## 验证状态

| 内容 | 验证 |
| --- | --- |
| 文件读写、seek、`r+`、大文件与长行、UTF-8 边界 | e2e：`io_file`、`io_stream`、`io_bad_utf8` |
| stdin 读取 | e2e：`io_stdin`（输入文件 `.stdin`） |
| 3 个任务 sleep 并发重叠、await 失败任务 | e2e：`io_tasks` |
| 取消正在 sleep / 读 FIFO 的任务，取消后流仍可用 | `cabi_test`（C ABI 层，经 `cm_task_cancel`） |
| C ABI 层的读写、seek、错误码 | `cabi_test` |
| I/O 性能基准 | `runtime_io_bench`：文件 readLine/read/readAll 与 UDP receiveFrom；不注册为 CTest |
| 导入错误、内建限制 | `types_err_intrinsic`、`types_err_import_*` |
| 其他目标 | `objfmt_io_*`：只验证能生成 Mach-O/ELF/COFF 目标文件，未运行 |

## 已知限制

- 只有文本接口；没有字节数组读写（前端暂不支持数组参数/返回值）。
- 语言层面还没有取消语法，取消路径只在 C ABI 层测试，没有从 C-- 源码触发过。
- 运行时 IO 仅 POSIX（macOS/Linux），Windows 目标只生成目标文件。
- arm64 的运行验证用的 Unicorn 桩不含 `cm_io_*`，IO 程序在 arm64 上未执行。
- 网络见下文“TCP 网络”和“UDP 网络”。

## TCP 网络

### 目标

提供字节级的 TCP 原语，接口形状参照 Go 的 `net` 包：底层只做读、写、关闭、期限，组包与缓冲交给独立的组件。`@std.net` 包含 TCP 与 UDP；UDP 见下文“UDP 网络”。

### 公开接口

```c--
import @std.net;
import @std.time;

TcpListener server = TcpListener::listen("127.0.0.1", 0);
defer server.close();
int64 port = server.localPort();

TcpStream conn = server.accept();
defer conn.close();
conn.setReadDeadline(monotonicMilliseconds() + 1000);
char chunk[] = conn.read(4096);
conn.clearReadDeadline();
conn.writeAll(chunk);
conn.closeWrite();
```

| 类型 | 方法 | 说明 |
| --- | --- | --- |
| `TcpStream` | `connect(host, port)` | 主动连接，支持 IPv4、IPv6 和域名解析 |
| | `read(count)` | 最多读取 count 字节，允许短读；返回空数组表示对端已关闭 |
| | `readExactly(count)` | 读满 count 字节；提前 EOF 抛出 `RuntimeError`，已读内容不回滚 |
| | `writeAll(bytes)` | 写满为止，返回写入字节数；不代表对端应用已收到 |
| | `closeWrite()` | 半关闭发送方向，仍可读取；对应 `shutdown(SHUT_WR)` |
| | `close()` | 关闭连接，可重复调用 |
| | `setReadDeadline(ms)` / `setWriteDeadline(ms)` | 绝对期限，单位为 `monotonicMilliseconds()` 的值 |
| | `clearReadDeadline()` / `clearWriteDeadline()` | 取消期限，避免用哨兵值表示“无期限” |
| | `localPort()`、`remoteAddress()` | 查询本端端口和对端地址 |
| `TcpListener` | `listen(address, port)` | 绑定并监听；端口 0 由系统分配，`localPort()` 查询结果 |
| | `accept()` | 返回新的 `TcpStream` |
| | `localPort()`、`close()` | 同上 |
| `BufferedReader` | `new BufferedReader(stream)` | 包装一个 `TcpStream`，保留多读出的字节 |
| | `readUntil(delimiter, maxLength)` | 返回分隔符之前的内容，不含分隔符；超过 maxLength 或分隔符前 EOF 抛出异常 |
| | `read(count)`、`readExactly(count)` | 先消费缓冲，缓冲为空时再读流 |

- 绝对期限与 Go 的 `SetReadDeadline` 一致。期限到达后，挂起的读写抛出 `TimeoutError`，连接仍可使用。
- 期限在操作开始前已经过去时，立即抛出 `TimeoutError`，不发起系统调用。
- `close()` 会清掉读写期限、唤醒该 fd 上挂起的协程，并从各 P 的 poll 期限堆中摘掉对应条目，避免短连接在对端已断开后仍按原 idle deadline 占着存活内存。
- 挂起前用一次 0 超时 `poll` 做水平确认，弥补边沿触发在“事件早于等待登记”时的丢失，使对端关闭能尽快结束读等待。
- 挂起中的读写响应 `Canceller`，取消时抛出 `CancelledError`，与语言的 await 取消语义一致。
- 组包（长度前缀、固定记录）不在运行时或 `TcpStream` 里实现。需要时在 `BufferedReader` 之上用 `readExactly` 写，或由后续模块提供。
- 地址族不保证双栈：`listen` 与 `connect` 按解析结果依次尝试，不同时监听 IPv4 与 IPv6。
- `@std.time` 需要新增 `monotonicMilliseconds()`，返回单调时钟的毫秒数。

### 运行时：netpoll 模型

参照 Go 运行时的网络轮询器，不为每个连接分配线程，也不依赖专用轮询线程：

1. 每个调度器持有一个内核事件队列：macOS/BSD 用 kqueue，Linux 用 epoll。
2. 套接字在创建或接受时注册一次，读写都打开，边沿触发（kqueue 使用 `EV_CLEAR`，epoll 使用 `EPOLLET`）。之后不再对该 fd 调用 `kevent`/`epoll_ctl` 修改注册。
3. 每个套接字有一个轮询描述符，包含读、写两个原子槽，状态为“空”、“就绪”或“等待中的协程”。
4. 读写遇到 `EAGAIN` 时，协程 CAS 进对应槽并挂起。事件到达时，取出等待的协程放入其所属调度器的就绪队列；若槽里是“就绪”，则直接重试系统调用。
5. 调度器空闲时，只允许一个工作线程阻塞在内核等待上，超时取最近的期限（来自休眠、期限堆等）。其余线程正常休眠。忙碌的线程按固定节奏做一次非阻塞检查。
6. 有新期限或新就绪源时，用 eventfd（Linux）或 `EVFILT_USER`（kqueue）唤醒阻塞者。唤醒信号要合并，不能因为检查与阻塞之间的竞争而丢失。
7. 关闭套接字时，依靠 `SocketState` 的引用计数推迟释放，直到所有挂起操作和轮询记录都已退出，防止 fd 被复用后唤醒错误的协程。

这个模型保留协程的跨线程迁移：挂起的网络协程可以在任意工作线程上恢复，不绑定到某个线程。

### 与其它文件描述符的关系

- 套接字、管道、FIFO 和终端共用同一套 `EventPoller` + `PollDesc` 轮询模型；读写在 `EAGAIN` 时登记 `PollDesc` 并挂起任务。
- 所有路径遵守同一套取消、期限与唤醒规则。

### C ABI

新增 `cm_net_*`，沿用 `cm_io_*` 的约定：成功返回非负值，失败返回 `-errno`，取消返回 `-ECANCELED`。句柄是整数，由运行时表管理。地址与数据通过指针和长度传递，不跨 ABI 分配字符串。具体函数列表在实现时补入 `src/runtime/cabi/runtime_cabi.h`。

### 验证要求

- 唤醒不丢失：边沿到达早于等待登记、期限与事件同时到达、取消与事件同时到达。
- 套接字关闭与 fd 复用：关闭后新连接复用同一数值 fd，旧协程不能被误唤醒。
- 协程迁移：挂起后在另一线程恢复，任务身份、栈与 GC 根保持正确。
- 期限：短期限、零期限、已过期期限、长期限与休眠混合；超时后连接仍可用。
- 回环端到端：回显服务、大数据量传输、半关闭后读到 EOF、对端异常断开。
- 平台：kqueue 路径在 macOS 上运行；epoll 路径必须在 Linux 上编译并运行，不能只靠 macOS 结果推断。

### 与旧文档的关系

`document/guides/network.md` 原描述的是旧版接口（含 `readMessage`/`writeMessage` 等组包方法与 `UdpSocket::bind`）。该指南已按当前实现重写；组包方法已按本节决定移除。UDP 见下文“UDP 网络”。

## UDP 网络

### 目标

提供报文级的 UDP 原语，接口形状与 TCP 保持一致，参照 Go 的 `net` 包中 `ListenPacket` 与 `UDPConn`。UDP 保留报文边界，不组包、不重传、不保证送达与顺序。

### 公开接口

```c--
import @std.net;
import @std.time;

UdpSocket server = UdpSocket::listen("127.0.0.1", 0);
defer server.close();
int64 port = server.localPort();

UdpSocket client = UdpSocket::listen("127.0.0.1", 0);
defer client.close();
client.sendTo("127.0.0.1", port, toBytes("你好"));

server.setReadDeadline(monotonicMilliseconds() + 1000);
UdpPacket packet = server.receiveFrom(65507);
server.clearReadDeadline();
server.sendTo(packet.host, packet.port, packet.data);
```

| 类型 | 方法 | 说明 |
| --- | --- | --- |
| `UdpSocket` | `listen(address, port)` | 绑定本地地址；端口 0 由系统分配，`localPort()` 查询结果；与 TCP 的 `listen` 同名，语义对应 Go 的 `ListenPacket` |
| | `connect(host, port)` | 绑定临时本地端口并关联对端；内核只交付来自该对端的报文，之后可用 `send` 与 `receive` |
| | `sendTo(host, port, bytes)` | 发送一个报文，返回字节数；仅未关联的套接字可用，关联套接字调用抛异常 |
| | `send(bytes)` | 发送给关联的对端；仅关联套接字可用 |
| | `receiveFrom(maxBytes)` | 接收一个报文，返回 `UdpPacket`；关联与未关联套接字都可用 |
| | `receive(maxBytes)` | 接收一个报文，只返回数据；仅关联套接字可用 |
| | `setReadDeadline(ms)` / `setWriteDeadline(ms)` | 绝对期限，单位为 `monotonicMilliseconds()` 的值，与 TCP 一致 |
| | `clearReadDeadline()` / `clearWriteDeadline()` | 取消期限 |
| | `localPort()`、`close()` | 查询本端端口；关闭可重复调用 |
| `UdpPacket` | `data`、`host`、`port` | `data` 为 `char[]`；`host` 为来源的数值 IP 字符串；`port` 为来源端口 |

### 语义

- 报文边界：一次 `receiveFrom` 或 `receive` 返回且只返回一个完整报文。空报文合法，返回空数组，不代表 EOF。UDP 没有 EOF。
- 无送达、顺序、去重保证，也不重传。
- 发送上限统一为 65507 字节（IPv4 的 UDP 载荷上限）。IPv6 也采用同一上限，避免按地址族分叉。超过上限抛异常，且不发出任何字节。
- 接收缓冲：运行时用 65535 字节的内部缓冲接收整个报文。报文长于 `maxBytes` 时，系统已经消费该报文，因此丢弃它并抛出 `RuntimeError`，说明截断；不返回部分数据。`maxBytes` 超过 65535 时抛异常。
- 来源地址：`receiveFrom` 的 `host` 只返回数值 IP，不做反向解析。`sendTo` 的目标可以是域名，解析后取第一个与套接字地址族一致的地址；没有匹配地址则抛异常。域名解析沿用独立后台通道，不占用文件 I/O 通道。
- 地址族：套接字在 `listen` 或 `connect` 时确定地址族，不保证双栈。
- 关联套接字：内核过滤其他来源的报文。对端没有监听时，系统返回 `ECONNREFUSED`，下一次调用抛出异常；套接字之后仍可继续使用。
- 并发：同一套接字的接收串行化，同一时间只有一个协程在内核接收，其他协程在接收队列中等待。发送同样串行化。这与 TCP 的“每个方向一个等待槽”约束一致；每个报文由一次系统调用完整发出，串行化不是为了报文完整性。
- 期限：与 TCP 相同，使用绝对期限。排队等待接收权的时间同样计入期限（**设计目标；当前实现未做到，见“实现状况与偏差”**）。期限到达时，挂起或排队的操作抛出 `TimeoutError`，套接字可继续使用。期限在操作开始前已经过去时，立即抛出 `TimeoutError`，不发起系统调用。
- 取消：挂起的接收、发送，以及排队等待的接收，都响应 `Canceller`，取消时抛出 `CancelledError`。
- 关闭：`close()` 唤醒所有挂起和排队的操作，它们以异常结束。尚未取走的报文随套接字一起丢弃。

### 运行时

与 TCP 共用 netpoll 模型：

1. 套接字非阻塞，在创建时以边沿触发注册一次读与写。
2. 接收先尝试 `recvfrom`；返回 `EAGAIN` 时把协程登记到读槽并挂起。每次接收都先做系统调用，不依赖事件次数：一次边沿可能对应多个报文，过早地只读一个之后停下，会导致后续报文停滞。
3. 发送遇到 `EAGAIN`（发送缓冲已满）时挂起写槽，其余同 TCP。
4. 错误（例如 ICMP 端口不可达产生的 `ECONNREFUSED`）只用于唤醒，错误值由下一次系统调用的返回值报告，不解析事件标志。
5. 接收缓冲按套接字复用：首次接收时分配 65536 字节（未初始化）和来源地址存储，读方向锁保护它并使其跨挂起和换线程保留；报文复制到 `PacketRec` 后才释放方向锁。每个接收过的 UDP 套接字保留这块缓冲，关闭时释放。没有采用每线程 TLS 缓冲，因为协程可在等待中迁移，多个套接字也可能共享一个工作线程。

### C ABI

新增 `cm_net_udp_*` 系列，约定与 TCP 相同：成功返回非负值，失败返回 `-errno`，取消返回 `-ECANCELED`。具体函数在实现时补入 `src/runtime/cabi/runtime_cabi.h`。

### 与 TCP 的差异

| 项 | TCP | UDP |
| --- | --- | --- |
| 读到结束 | 空数组表示 EOF | 空数组是合法报文，没有 EOF |
| 接收期限 | 绝对期限 | 绝对期限，排队时间计入期限（目标，当前未实现） |
| 超长报文 | 不适用 | 抛 `RuntimeError`，报文被丢弃 |
| 半关闭 | `closeWrite()` | 不适用 |

### 与旧指南的差异

`document/guides/network.md` 的 UDP 一节原有 `UdpSocket::bind`、`receive`、`sendTo` 和 `receiveWithTimeout`。本节做了以下调整，指南已同步修改：

- 构造方法改为 `UdpSocket::listen`，与 TCP 一致。
- 去掉 `receiveWithTimeout`，统一用 `setReadDeadline`，与 TCP 的期限接口一致。
- 期限改为绝对期限，不再是“从取得接收权开始计时”。
- 新增 `connect` 与关联模式的 `send` / `receive`。

### 不在首版范围内

- 组播与广播（包括加入组、`SO_BROADCAST`）。
- 辅助数据（TTL、ECN、目标地址等 `recvmsg` 控制消息）。
- 批量收发（`recvmmsg`、`sendmmsg`）与 GSO/GRO。
- 套接字选项：`SetReadBuffer`、`SetWriteBuffer` 与 TCP 的选项一起设计，待定。

### 验证要求

- 报文边界：长度为 0、1、65507 的报文各自完整到达，不合并、不拆分。
- 超长发送：65508 字节的发送抛异常，且对端没有收到任何字节。
- 截断：超过 `maxBytes` 的报文抛异常并被丢弃，之后的报文正常接收。
- 突发：接收方晚于发送方启动，报文数量足够多（如 10000 个）。验证没有因边沿合并或唤醒丢失而停滞。
- 多接收者：多个协程共用一个套接字，每个报文只交付一次，全部报文都被取走。
- 关联模式：其他来源的报文被过滤；对端无监听时抛出 `ECONNREFUSED` 异常，之后仍可收发。
- 期限：已过期的期限立即超时且不发起系统调用；排队中超期；超时后套接字仍可用。
- 取消：接收中、排队中、发送中分别取消，均抛出 `CancelledError`。
- 关闭与 fd 复用：关闭后新套接字复用同一数值 fd，旧协程不能被误唤醒（同 TCP）。
- 域名与地址族：域名解析失败、地址族不匹配时抛异常，且不发送任何字节。
- 平台：kqueue 路径在 macOS 上运行；epoll 路径必须在 Linux 上编译并运行。

## 实现状况与偏差

本节记录截至当前代码的真实状态。上文是目标设计，与实现不一致之处以本节为准。

### 已实现

- `@std.net` 的 TCP（`TcpStream`、`TcpListener`、`BufferedReader`）与 UDP（`UdpSocket`、`UdpPacket`）接口，见 `std/net.c--`。
- 运行时位于 `src/runtime/cabi/runtime_cabi.cpp` 的 `cm_net_*` 与 `cm_time_monotonic_ms`。
- 端到端测试：`test/e2e/net_tcp.c--`、`net_udp.c--`、`net_cancel.c--`，各有单进程与 `1proc` 变体。
- 验证：默认测试配置（-O0，`build-test`）与 Release 配置下 net 程序输出一致。
- UDP 接收缓冲按套接字复用；文件 `readAll` 在 UTF-8 校验成功后直接移交读缓冲，避免整文件复制。
- 性能基准：`test/runtime_io_bench.cpp`（独立可执行目标，不在 CTest 计数内）。

### 与设计的偏差

1. **轮询模型**：实现采用调度器内的 `PollShard` + `EventPoller`（当前 1 个分片；代码按每 4 个 P 映射一个分片）。macOS/BSD 用 kqueue，Linux 用 epoll，Windows 用 WSAPoll；套接字以边沿触发一次性登记，事件 token 指向 `PollDesc`。空闲 M 竞选分片的阻塞等待资格，没有专用轮询线程；任务挂起后可在任意工作线程恢复。Windows 的网络等待默认仍走 `poll(0)+Sleep(1ms)` 兼容路径，`CMINUS_WIN_POLLER=park` 时改用上述挂起-唤醒路径。
2. **期限不覆盖的部分**：
   - `connect` 没有期限，只能通过任务取消中断。
   - `TcpListener` 没有期限设置，`accept` 只能通过取消中断。
   - 等待套接字方向锁的任务（例如第二个读者）不受期限约束；UDP 的“排队时间计入期限”因此未实现。
   - 修改期限不影响已经开始的等待；新期限在下一次等待时生效。
3. **类型**：端口与期限使用 `int64`，不是 `uint64`。`remoteAddress()` 返回 `"IP:端口"`，IPv6 为 `"[IP]:端口"`。
4. **域名解析**：数字 IP 直接解析；域名通过 `blocking()` 在系统栈上调用 `getaddrinfo`，无法中途终止。
5. **截断**：超过 `maxBytes` 的报文抛出 `RuntimeError` 并丢弃，与上文一致。
6. **UFCS / 方法式字符串转换**：示例改为函数形式 `toBytes("...")`，因为方法式调用依赖尚未完成的 UFCS 规则。

### 语言栈预算

网络 C ABI 入口与等待路径运行在语言栈上。语言栈初始预算 16 KiB，带 928 字节软件保护区，先原地扩窗到 256 KiB，之后整块搬迁（上限 4 MiB）；运行时不在语言栈上抛 C++ 异常，挂起使用不抛异常的 `suspendQuiet` / `safepointQuiet`，以返回值报告取消。`waitNet` 的语言栈帧只保留标量寄存器参数，不做堆分配。

需要在等待中释放的析构不能留在语言栈上执行：`NetSocket` 由侵入式引用计数和 `Lease` 管理，最后一次释放通过 `onSystem` 把对象移交系统栈销毁，避免 `~NetSocket` 在语言栈上阻塞等待。新增调用层或较大局部对象时仍应测量栈用量并运行 `e2e_net` 测试。

### 未验证

- 与 Go `net` 包的行为对照尚未做（本机没有 Go 环境）。
