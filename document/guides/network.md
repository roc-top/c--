# TCP 与 UDP

`import @std.net;` 提供字节接口，数据以 `char[]` 传递。文本请用 `@std.string` 的 `toBytes()` 和 `@std.array` 的 `toUTF8()` 显式转换。

等待期间只挂起当前任务，不阻塞工作线程。失败抛出 `RuntimeError`；期限到达抛出 `TimeoutError`；任务被取消时在等待处展开。

## 期限的约定

所有期限参数都是 `@std.time` 的 `monotonicMilliseconds()` 返回的**绝对时间点**，不是相对时长：

```c--
import @std.time;
stream.setReadDeadline(monotonicMilliseconds() + 50);   // 50 毫秒后超时
stream.clearReadDeadline();                             // 清除期限
```

传入负数不是清除，而是抛出 `RuntimeError`；清除请用 `clearReadDeadline()` / `clearWriteDeadline()`。

## TCP 客户端

```c--
import @std.net;
import @std.string;
import @std.array;

TcpStream stream = TcpStream::connect("127.0.0.1", 9000);
defer stream.close();
stream.writeAll(toBytes("ping\n"));
char reply[] = stream.read(1024);
println(toUTF8(reply));
```

`connect(host, port)` 接受数字 IP 或域名，依次尝试解析结果。`connect` 本身**没有期限**，可以被任务组取消。`remoteAddress()` 返回 `"IP:端口"`，IPv6 为 `"[IP]:端口"`。

## TCP 服务端

```c--
TcpListener server = TcpListener::listen("127.0.0.1", 0);
defer server.close();
int64 port = server.localPort();    // 端口 0 由系统分配
TcpStream conn = server.accept();   // 每个连接是独立的 TcpStream
```

空地址表示绑定通配地址；建议显式指定地址以控制暴露范围。`TcpListener` 目前没有期限设置，`accept()` 只能通过任务取消中断。

## TCP 读写语义

TCP 没有消息边界：一次发送可能对应多次读取，多次发送也可能一起到达。

| 方法 | 行为 |
| --- | --- |
| `read(count)` | 最多读取 `count` 字节，允许短读。返回空数组表示对端已关闭写入（EOF）。`count` 为 0 时立即返回空数组。单次最多 1 MiB，更大的请求需要循环 |
| `readExactly(count)` | 读满 `count` 字节；对端提前关闭则抛出 `RuntimeError`，已读内容不回滚 |
| `writeAll(bytes)` | 写满为止，返回字节数。返回不代表对端应用已收到数据 |
| `closeWrite()` | 关闭发送方向，对端读到 EOF；本端仍可读取 |
| `close()` | 关闭连接，可重复调用 |
| `setReadDeadline(t)` / `setWriteDeadline(t)` / `setDeadline(t)` | 设置读、写或两者的绝对期限。到达后挂起的操作抛出 `TimeoutError`，连接仍可使用 |
| `clearReadDeadline()` / `clearWriteDeadline()` | 清除期限 |
| `localPort()` / `remoteAddress()` | 本端端口、对端 `"IP:端口"` |

示例中的回显服务（读满 5 字节后写回，再 `closeWrite()`）见 `test/e2e/net_tcp.c--`。

## 按分隔符读取：BufferedReader

`BufferedReader` 包装一个 `TcpStream`，保留多读出的字节，供后续调用使用：

```c--
BufferedReader reader = new BufferedReader(conn);
char line[] = reader.readUntil('\n', 1024);   // 不含分隔符，并消费分隔符
char head[] = reader.readExactly(4);
char rest[] = reader.read(100);
```

- `readUntil(delimiter, maxLength)`：未在 `maxLength` 字节内遇到分隔符，或分隔符出现前对端关闭，抛出 `RuntimeError`。
- `read` / `readExactly` 先消费缓冲，再读流。

`BufferedReader` 不是并发安全的：同一个 reader 不要让多个任务同时读取。

## UDP

```c--
UdpSocket socket = UdpSocket::listen("127.0.0.1", 0);
defer socket.close();
socket.sendTo("127.0.0.1", 9000, toBytes("你好"));
UdpPacket packet = socket.receiveFrom(65535);
println(toUTF8(packet.data) ~ " 来自 " ~ packet.host ~ ":" ~ packet.port);
```

- `UdpSocket::listen(address, port)`：绑定本地地址，端口 0 由系统分配。
- `UdpSocket::connect(host, port)`：绑定临时端口并关联对端；之后用 `send(bytes)` 与 `receive(maxBytes)`，内核只交付来自该对端的报文。未关联的套接字调用 `send` 会抛出 `RuntimeError`。
- `sendTo(host, port, bytes)`：发送到指定地址，返回字节数。
- `receiveFrom(maxBytes)`：返回 `UdpPacket`，其中 `data`、`host`（数字 IP）、`port` 取自同一次系统接收。
- `receive(maxBytes)`：只返回数据。

UDP 保留报文边界，不保证送达或顺序，也不重传。没有 EOF：空报文合法，不代表连接结束。

报文上限：发送最多 65507 字节；`maxBytes` 必须在 0 到 65535 之间。报文超过 `maxBytes` 时，该报文被**丢弃**并抛出 `RuntimeError`，不会返回不完整的数据。

## 协程与资源

- 每个套接字的读取与写入分别串行化，允许全双工；多个任务可以共用一个 UDP 套接字调用 `receive()`。
- 一个完整的组包或多段读取（如 `readExactly`）持有读取方向，避免多个任务交错读取。
- `close()` 会唤醒正在等待的任务，它们以异常或取消的方式退出。
- 使用 `defer` 关闭资源。
- POSIX（macOS/Linux）的网络等待由调度器的轮询分片承担：macOS/BSD 用 kqueue，Linux 用 epoll，套接字按边沿触发登记；当前只有 1 个分片，空闲工作线程竞选该分片的阻塞等待资格，没有独立的轮询线程。Windows 默认仍是 `poll(0)+Sleep(1ms)` 的协作轮询，设置 `CMINUS_WIN_POLLER=park` 可启用与 POSIX 相同的挂起-唤醒路径。

## 取消与超时组合

```c--
import @std.net;
import @std.task;
import @std.exception { TimeoutError };

int readCount(TcpStream s) {
    char d[] = s.read(10);
    return d.length;
}

// stream 是已连接的 TcpStream；对端不写数据时，read 会一直挂起。
void readWithBudget(TcpStream stream) {
    Canceller c = Canceller::withTimeout(50);
    int n = 0;
    try {
        await (c) {
            n = go readCount(stream);
        }
        println("read " ~ n);
    } catch (TimeoutError e) {
        println("read cancelled");
    }
}
```

`await (c)` 中的任务被取消时，正在等待的读取在等待点展开。`Canceller::withTimeout` 的期限与套接字期限相互独立，先到者生效。完整示例见 `test/e2e/net_cancel.c--`。

## HTTP 示例

[http_server.c--](../examples/http_server.c--) 是一个 HTTP/1.1 吞吐测试服务器，每个连接一个协程，演示 `TcpListener`、`BufferedReader`、超时与 `go` 的组合。

```sh
c-- document/examples/http_server.c-- -o http_server
./http_server        # 监听 127.0.0.1:18080
```

| 路由 | 行为 |
| --- | --- |
| `GET /health` | 固定的小 JSON，测每请求的固定开销 |
| `GET /plain` | 一行纯文本 |
| `GET /large` | 16 KiB 响应体，测写吞吐 |
| `POST /echo` | 读取 `Content-Length` 指定的请求体并原样返回，测读路径 |
| 其他路径 | 404 |

协议行为：

- 解析请求行与全部请求头，支持 keep-alive 与流水线。
- 请求体必须带 `Content-Length`，上限 1 MiB；超过返回 413 并关闭连接。不支持 `Transfer-Encoding: chunked`。
- 客户端发送 `Connection: close` 时，响应后关闭连接。
- 空闲 30 秒无请求自动关闭。
- 任务内的异常只关闭该连接，不影响服务器。

压测需要另行安装 `wrk` 或 `ab`，在另一个终端运行：

```sh
wrk -t4 -c100 -d30s --latency http://127.0.0.1:18080/health
ab -n 100000 -c 100 -k -p body.txt http://127.0.0.1:18080/echo
```

## 当前限制

以下是已知的边界，尚未满足的部分会在 [io 设计](../impl/io.md) 中跟踪：

- `connect` 没有期限，只能通过任务取消中断。
- `TcpListener` 没有期限设置。
- 等待套接字方向锁的任务不受期限约束（期限只作用于已经开始的等待）。修改期限不影响已在等待中的操作。
- 域名解析通过后台通道执行，系统 DNS 调用本身无法中途终止，退出时可能需要等待它返回。
- 尚未与 Go 的 `net` 包做行为对照测试。

TLS、HTTP、WebSocket 等由上层包实现。
