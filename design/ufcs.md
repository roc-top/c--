# UFCS（当前前端规则）

`a.f(b, c)` 可按自由函数 `f(a, b, c)` 解析。支持连续链式调用，每一步用返回类型检查下一步。

1. 实例成员（含继承成员）优先。成员存在但不可访问、非方法或签名不匹配时直接报错，不回退。
2. 没有同名成员时查找当前模块可见的自由函数，包括显式导入的函数。
3. 包别名调用和 `::` 静态访问不使用 UFCS。
4. 自由函数名被局部变量、形参或字段遮蔽时拒绝。
5. 接收者参与第一个形参的数量、类型和转换检查。
6. 接收者表达式只保留一份 AST 引用；执行方应只求值一次。

语义分析后 CallExpr.resolvedFunction 记录目标，ufcsReceiver 标记接收者；effectiveArguments() 返回接收者在首位的参数列表，原始语法仍保留。JSON 输出 isUFCS 和已解析函数名。

```cpp
int square(int x) {
    return x*x;
}
int add(int x, int y) {
    return x+y;
}
int f() {
    int x=2;
    return x.square().add(3).square();
}
```

目前没有函数重载或隐式引入外部函数。纯解析阶段不能确定是否 UFCS，须完成语义分析。数值字面量建议写 `(1).square()`，避免小数点的词法歧义。Hub 下载仍未实现。
