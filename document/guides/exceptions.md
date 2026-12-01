# 异常与 defer 清理

[文档中心](../README.md)

## 抛出和捕获

导入 @std.exception，使用 throw new Exception("说明");。catch 必须声明异常类型和变量，至少有一个 catch。匹配按源码顺序，选择第一个兼容分支；派生类放基类前，重复或被前面基类完全覆盖的分支会被拒绝。

```cpp
try {
    throw new RuntimeError("失败");
} catch (RuntimeError error) {
    println(error.message);
} catch (Exception error) {
    println(error.message);
}
```

catch 正常结束后执行整个 try/catch 后的代码。catch 内抛出新异常或 throw; 向外层传播，不交给同一 try 后续 catch。throw; 重新抛原异常，即使修改了 catch 变量也不改变原异常身份。

抛空异常引用转为 RuntimeError。未捕获异常执行受支持的退出清理后报告错误并以非零状态退出。内存耗尽和硬件故障不因此获得可恢复保证。

## defer 的时机

```cpp
int x=1;
defer printlnInt(x);
x=2;
```

离开所属块时读取 x，输出 2，并非登记时按值捕获 x。多个 defer 后登记先执行；普通结束、return、break、continue 及异常退出都会执行实际离开的块的清理。循环体 defer 每轮退出执行。

return 表达式先求值再清理，因此 defer 修改局部变量不改变已经取得的标量返回结果。返回引用仍可能指向被清理代码修改的对象。

defer 可写单条语句或大括号块。不能显式 return、throw 或跳出原外层循环；清理块内部自己的循环可正常 break/continue。允许调用可能失败的函数，也可在清理内部用 try/catch。

## 清理失败

已有主异常时，清理失败不覆盖原异常，其余已登记清理继续执行，并保留附加诊断。正常退出时若清理失败，该错误可向外层 catch 传播。应使 close 等清理尽量可重复调用，避免把核心业务操作放进清理。

模块初始化失败会释放初始化权；函数内不支持 static 变量。

## 示例

[exceptions.c--](../examples/exceptions.c--) 展示 LIFO 清理与 catch 顺序。没有 finally 语法，资源清理使用 defer。
