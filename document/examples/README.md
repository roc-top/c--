# 示例

可直接用本机编译器编译运行（先按 [源码构建](../guides/build-from-source.md) 准备 `./build/c--`）。

| 示例 | 内容 |
| --- | --- |
| [chapter_features.c--](chapter_features.c--) | 语法特性合集 |
| [exceptions.c--](exceptions.c--) | try / catch / defer |
| [await_results.c--](await_results.c--) | await 清单结果提交 |
| [timeout_cleanup.c--](timeout_cleanup.c--) | 超时取消与清理 |
| [atomic_counter.c--](atomic_counter.c--) | atomic 计数 |
| [file_roundtrip.c--](file_roundtrip.c--) | 文件读写 |
| [http_server.c--](http_server.c--) | 简易 HTTP 服务 |

```sh
./build/c-- document/examples/exceptions.c-- -o /tmp/exceptions
/tmp/exceptions
```
