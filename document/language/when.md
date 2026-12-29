# 条件编译 when

`when` 按当前编译目标决定保留哪一段代码。它是语言语法，不是文本替换。条件在编译期求值，运行时不会再判断。

```cpp
when (os.windows) {
    println("windows");
} else when (os.linux || os.android) {
    println("linux");
} else {
    println("other");
}
```

大括号不能省略。`else when` 可以连写，最后可以跟一个 `else { ... }`。同一条链从上到下只保留第一个为真的分支；一个都不为真时必须写 `else`，否则编译失败。

## 条件

条件只能使用编译期谓词，可用 `!`、`&&`、`||` 和括号组合。普通变量、函数调用和运行时表达式都不能写在这里。

| 谓词 | 为真的时候 |
| --- | --- |
| `os.macos` `os.linux` `os.windows` `os.android` `os.ios` `os.ios_simulator` | 当前 `--platform`。未指定时是宿主系统 |
| `arch.x86_64` `arch.arm64` | 当前 `--arch`。未指定时是宿主架构 |
| `feature.名字` | 编译时写了 `--feature=名字` |

未知的 `os` 或 `arch` 名字直接报错。没有打开的 `feature.名字` 为假，不报错。

```sh
c-- app.c-- --feature=trace
c-- build
```

项目里把 `--feature=trace` 写进目标的 `args`。

## 可以写在哪里

| 位置 | `when` 里可以写 |
| --- | --- |
| 模块顶层 | `import`、全局变量、函数、类、`extern` |
| 类体 | 字段、方法、构造函数 |
| 函数体 | 普通语句 |

函数体和类体里不能 `import`。

```cpp
when (os.windows) {
    import sys.win_fs as fs;
} else {
    import sys.posix_fs as fs;
}

public int extra;

when (os.windows) {
    extra = 2;
} else {
    extra = 1;
}

int main() {
    when (arch.arm64) {
        println("arm64");
    } else {
        println("x86_64");
    }
    return extra == 1 || extra == 2 ? 0 : 1;
}
```

## 检查规则

- 每个分支都做语法检查。少了大括号、关键字写错，在任意目标上都会报错。
- 只有当前目标选中的分支做语义检查，并在选中时才加载其中的 `import`。
- 没选中的分支不登记名字，不初始化全局变量，也不计入源文件数量。
- 函数体里，选中的分支是独立作用域。分支里声明的局部变量离开 `when` 后不可见。
- 同一组互斥分支可以声明同名的函数或全局变量。当前目标只保留选中的那一份。

`if` 的两支都要在当前目标上类型正确。平台之间名字或 `extern` 不同时，用 `when`，不要用 `if`。
