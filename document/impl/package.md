# 包与依赖（实现说明）

`import` 语法、选择性导入与别名见 [函数与模块](../language/02-functions-modules.md)。项目配置与 `c-- build` 见 [项目指南](../guides/projects.md)、[project-build.md](project-build.md)。

## 当前项目与本地 Hub

项目根目录为最近一层包含 `config.json` 的祖先目录；无配置时为入口文件所在目录。不强制增加 `source/`。本地 `import utils.math;` 从项目根查找 `utils/math.c--`，依赖包内部的普通 import 则从该包根查找。

```json
{
  "targets": {
    "app": {
      "entry": "app.c--",
      "args": "--arch=x86_64 --platform=linux",
      "dependencies": {
        "math": {
          "version": "1.2.3"
        },
        "workspace": {
          "path": "../workspace"
        }
      }
    }
  }
}
```

- `import @math.numbers;` 加载依赖包内的 `numbers.c--`；保留选择导入、别名和 UFCS 规则。必须指定模块，不支持导入整个包。
- 精确版本从 `CMINUS_HUB_ROOT/<包名>/<版本>/` 加载；未设置环境变量时使用 `~/.cminus/hub/`。目录不存在时，`c-- build` 会按远端注册表的 `packages/<包名>/<版本>.json` 清单下载归档，校验 SHA-256 后原子安装到该目录。默认远端为 `http://cminus.roc.top/`，可用 `CMINUS_HUB_URL` 覆盖；锁文件快照可用时优先离线构建。仍不支持版本范围求解。
- `path` 相对声明该依赖的配置目录解析，允许开发包随源码修改更新；同一闭包内同名包必须使用相同来源和版本。
- 包自身的 `config.json` 可继续声明依赖；循环、来源冲突及缺少包会给出中文错误。
- 源码快照保存在项目 `.cminus/packages/<包名>/<SHA-256>/`，只收录 `.c--` 和 `config.json`，跳过隐藏目录和构建目录，拒绝符号链接。
- `cminus.lock` 记录递归闭包的来源、精确版本及摘要。锁定的仓库版本内容变化时拒绝构建；路径依赖修改时重新生成快照和锁。仓库不可用时使用经过摘要校验的已有快照。
- `.cminus/native/modules/` 保存本地模块的机器码及目标文件。`build.json` 记录模块缓存键、接口摘要和命中情况。缓存键包含编译器内容、目标配置、模块源码与依赖接口，损坏时重新生成。
- 依赖模块可跨项目共享缓存，优先采用 `CMINUS_CACHE_DIR` 配置的目录。构建仍解析和检查源码，并使用当前运行时与链接资源生成最终产物。

## 模块初始化

`import` 某模块时，编译器按依赖顺序初始化该模块内具有静态存储的 `public` / `private` 顶层变量（含 `const`）。例如 `import utils.math` 会执行 `math.c--` 里 `singleton`、`hour` 等变量的初始化器。因此不可用 `import utils` 导入“整个目录”来一次性拉取未声明子模块：必须逐模块 `import utils.math`，且跨模块初始化顺序须无环。

建议提交 `config.json`、`cminus.lock`；忽略 `.cminus/`。锁中的本地绝对路径反映当前实现，跨机器使用路径依赖时会按配置重新解析。