# 文件字节读写

[文档中心](../README.md)

```cpp
import @std.file;
import @std.string;
import @std.array;
File file=new File("report.txt","w+");
defer file.close();
file.write("你好".toBytes());
file.seek(0);
char bytes[]=file.read(1024);
string text=bytes.toUTF8();
```

构造 File(path,mode)，模式 r 只读、w 覆盖、a 追加，+ 允许双向操作。追加模式写入仍追加，不应靠 seek 期待覆盖旧数据。打开失败抛 RuntimeError。

read(count) 最多读 count 个字节，返回 char[]；EOF 可返回空数组，eof() 反映最近读取是否到达 EOF。零长度读取不改变 EOF。文本解码应在读取后显式进行，分块读可能截断 UTF-8 标量，不能无条件把每块独立严格解码。

write(bytes) 成功写入完整数组并返回字节数量，失败抛错误。seek(position) 使用绝对字节位置并清除 EOF，负位置非法。close() 可重复调用；关闭后读写非法。File 对象由 GC 管理不等于文件句柄会按预期自动关闭，使用 defer。

文件读写不经过网络轮询线程：普通文件直接在工作线程的系统栈上执行，阻塞期间交出 P；管道、终端等非普通文件在不可读或不可写时挂起当前任务，等待就绪后重试。仍需遵守任务取消和清理语义。不应把一次 write 的完整写入协议误解为多任务文件事务或失败副作用回滚。

[完整读写示例](../examples/file_roundtrip.c--) 在当前工作目录生成 report.txt，写入后定位回读，并由 defer 关闭。
