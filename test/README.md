# C-- 测试

独立于正式发布构建：

```sh
cmake -B build-test -S test
cmake --build build-test -j
ctest --test-dir build-test --output-on-failure
```

常用过滤：

```sh
ctest --test-dir build-test -L e2e --output-on-failure
ctest --test-dir build-test -L frontend
ctest --test-dir build-test -L cli
ctest --test-dir build-test -L build
```

## 当前套件（约 350 项）

| 标签 | 内容 |
| --- | --- |
| `e2e` | `e2e/*.c--`：`--type=cli` 编译、运行、比对 `.expect`（各用例默认工人数 + `*_1proc`） |
| `deep` | `--deep-optimize` 惯用法（如 `deep_bit_idiom_ror_rol`：汇编含 rorl/roll） |
| `frontend` | 仓库根下 `test/*.c--`：`--check`；文件名含 `_err_` 期望失败 |
| `cli` | 命令行诊断（`cli_expect.cmake`）与 UTF-8 列号 |
| `build` | `c-- build` / 直接编译夹具（非 Windows） |

## e2e 约定

- `.expect`：**第一行是退出码**，其余为 stdout 的精确字节（UTF-8）。
- 可选：`.diag`（stderr 子串）、`.stdin`、`.data`、`.expect.<HostOS>`。
- 运行器以 `--type=cli` 编译（也可省略；未指定时默认即为 cli）。
- 原生产物闸门当前为 **macOS x86-64**。

## 目录

| 路径 | 说明 |
| --- | --- |
| `e2e/` | 语言与标准库端到端 |
| `e2e/modules/` | import 辅助，不单独注册 |
| `project_build/` 等 | 项目构建夹具 |
| `CMakeLists.txt` | 测试工程入口（含 `CMINUS_RUN_E2E` / `CMINUS_RUN_ONE` 脚本模式） |

仓库里若仍留有未接入本 `CMakeLists.txt` 的 `*_test.cpp`，属于历史/可选单元测试，不以本文件为准。
