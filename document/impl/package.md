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
- 精确版本从 `CMINUS_HUB_ROOT/<包名>/<版本>/` 加载；未设置环境变量时使用 `~/.cminus/hub/`。目录不存在时，`c-- build` 会按远端注册表的 `packages/<包名>/<版本>.json` 清单下载归档，校验清单签名和归档 SHA-256 后原子安装到该目录。默认远端为 `https://cminus.roc.top/`，可用 `CMINUS_HUB_URL` 覆盖；锁文件快照可用时优先离线构建。仍不支持版本范围求解。
- 远端下载的传输与信任边界：默认只允许 HTTPS（本地测试/镜像可用 `file://`）；明文 HTTP 必须显式设置 `CMINUS_HUB_INSECURE_HTTP=1`，且不得用于公网依赖。版本清单旁必须有 `packages/<包名>/<版本>.json.sig`（detached RSA/ECDSA 签名，`openssl dgst -sha256` 验证）；编译器在接受清单里的名称、版本和 archive 摘要之前先验证签名。受信任公钥来自 `CMINUS_HUB_PUBKEY_FILE` 或发行包标准库目录下的 `hub-public.pem`；两者都没有时远端拉取失败而不是跳过校验。签名验证需要系统 `openssl` 命令。
- `path` 相对声明该依赖的配置目录解析，允许开发包随源码修改更新；同一闭包内同名包必须使用相同来源和版本。
- 包自身的 `config.json` 可继续声明依赖；循环、来源冲突及缺少包会给出中文错误。
- 源码快照保存在项目 `.cminus/packages/<包名>/<SHA-256>/`，只收录 `.c--` 和 `config.json`，跳过隐藏目录和构建目录，拒绝符号链接。
- `cminus.lock` 记录递归闭包的来源、精确版本及摘要。锁定的仓库版本内容变化时拒绝构建；路径依赖修改时重新生成快照和锁。仓库不可用时使用经过摘要校验的已有快照。
- `.cminus/native/modules/` 保存本地模块的机器码及目标文件。`build.json` 记录模块缓存键、接口摘要和命中情况。缓存键包含编译器内容、目标配置、模块源码与依赖接口，损坏时重新生成。
- 依赖模块可跨项目共享缓存，优先采用 `CMINUS_CACHE_DIR` 配置的目录。构建仍解析和检查源码，并使用当前运行时与链接资源生成最终产物。

## 模块初始化

`import` 某模块时，编译器按依赖顺序初始化该模块内具有静态存储的 `public` / `private` 顶层变量（含 `const`）。例如 `import utils.math` 会执行 `math.c--` 里 `singleton`、`hour` 等变量的初始化器。因此不可用 `import utils` 导入“整个目录”来一次性拉取未声明子模块：必须逐模块 `import utils.math`，且跨模块初始化顺序须无环。

建议提交 `config.json`、`cminus.lock`；忽略 `.cminus/`。锁中的本地绝对路径反映当前实现，跨机器使用路径依赖时会按配置重新解析。

## 远端注册表签名

官方或内网注册表的发布者应离线保存私钥，并在发布每个版本时生成清单签名：

```sh
# 第一次创建密钥对；私钥不要进入仓库或构建镜像
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out hub-private.pem
openssl pkey -in hub-private.pem -pubout -out hub-public.pem

# 清单保持服务器上实际发布的原始字节，签名文件与它放在同一目录
openssl dgst -sha256 -sign hub-private.pem \
  -out packages/name/1.2.3.json.sig packages/name/1.2.3.json
```

客户端信任 `hub-public.pem`（建议安装在发行包的 `std/hub-public.pem`，或让构建环境设置 `CMINUS_HUB_PUBKEY_FILE`）。`CMINUS_HUB_URL` 可以指向 HTTPS 镜像或测试用 `file://` 目录；改动它只改变来源，不改变受信任公钥。测试脚本 `test/package_hub_signature.py` 覆盖合法签名、被篡改的清单/归档、缺少公钥和明文 HTTP 拒绝路径。
