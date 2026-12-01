# 包
```d
project/
├── source/
│   ├── app.c--               # 主模块
│   └── utils/                # 包目录
│       ├── math.c--          # 模块: utils.math
│       └── strings.c--       # 模块: utils.strings
└── config.json               # 项目配置文件
```

包不再需要声明，路径+文件名本身就是唯一的，对于上面的例子：
```d
// 导入整个模块
import utils.math;

// 选择性导入符号
import utils.math {calculate, PI as π};

// ... 用于解决 符号冲突，除了as别名之外的其他成员，都用原名。
import utils.math {..., PI as π};

// 引入依赖包项目
import @std.io

```
包在导入的时候，会初始化包内变量，看下面的例子：
```c
// source/utils/math.c--
public const Singleton singleton = new Singleton();

public const int min  = 60;
public const int hour = 60 * min;
public const int day  = 24 * hour;

private class Singleton{
    
};
```
`import utils/math` 时，编译器会初始化`singleton` `hour` `day`变量。

还有一种情况就是a包的变量初始值是受到b包某个值影响的，因此， 不可以用`import utils`导入整个包。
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
- 精确版本从 `CMINUS_HUB_ROOT/<包名>/<版本>/` 加载；未设置环境变量时使用 `~/.cminus/hub/`。当前没有网络下载或版本范围求解。
- `path` 相对声明该依赖的配置目录解析，允许开发包随源码修改更新；同一闭包内同名包必须使用相同来源和版本。
- 包自身的 `config.json` 可继续声明依赖；循环、来源冲突及缺少包会给出中文错误。
- 源码快照保存在项目 `.cminus/packages/<包名>/<SHA-256>/`，只收录 `.c--` 和 `config.json`，跳过隐藏目录和构建目录，拒绝符号链接。
- `cminus.lock` 记录递归闭包的来源、精确版本及摘要。锁定的仓库版本内容变化时拒绝构建；路径依赖修改时重新生成快照和锁。仓库不可用时使用经过摘要校验的已有快照。
- `.cminus/native/modules/` 保存本地模块的机器码及目标文件。`build.json` 记录模块缓存键、接口摘要和命中情况。缓存键包含编译器内容、目标配置、模块源码与依赖接口，损坏时重新生成。
- 依赖模块可跨项目共享缓存，优先采用 `CMINUS_CACHE_DIR` 配置的目录。构建仍解析和检查源码，并使用当前运行时与链接资源生成最终产物。

建议提交 `config.json`、`cminus.lock`；忽略 `.cminus/`。锁中的本地绝对路径反映当前实现，跨机器使用路径依赖时会按配置重新解析。
