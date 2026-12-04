# null：空值与空引用

`null` 是独立的空值字面量，拥有仅供类型检查使用的 null 类型，不是数字零、false、空字符串或空对象。不能用 null 作为变量声明类型。

## 赋值边界

| 目标类型 | 接受 null | 含义 |
| --- | --- | --- |
| var | 是 | 保存空值类型标记 |
| 类引用 | 是 | 空对象引用 |
| 数组引用 | 是 | 空数组引用，与已分配的空数组不同 |
| dynamic | 是 | 空动态对象引用 |
| string | 否 | 字符串是值类型，缺省值为空字符串 |
| 数字、bool、char、wchar | 否 | 不以零值代替 null |

赋值规则同样适用于初始化、字段写入、参数、返回值和数组元素。静态值类型不因其底层包含引用而自动接受 null。

```cpp
var value = null;
User user = null;
string text = "";
// string text = null; // 类型错误
// int number = null;  // 类型错误
```

## 默认值与内存

未初始化的 var 默认是 null：类型标记为零，标量载荷和引用槽都清零。类和数组变量缺省为空引用。字符串缺省为空字符串，不引入额外的可空字符串状态。

var 保存字符串空串时，类型标记仍为 string；即使内部缓冲指针为零，也不等于 null。对象、数组及 dynamic 的空引用通过指针零表示。

## 判断、比较与转换

- `value is null` 判断 var 是否保存空值；引用类型也可以使用 `is null`。
- `value == null`、`null == value` 和对应的 `!=` 支持 var、类、数组、dynamic 和 null 本身。
- string、数字和布尔不能与 null 比较；不会发生隐式转换。
- 普通 var 与 var 的任意相等比较不由本规则开放。
- `(var)null` 合法；转换为类引用合法；转换为 string 或标量非法。
- `null` 不能直接用作 if/while 的条件，也不参与算术运算。

读取空引用的字段或调用实例方法，沿用空引用运行时错误；数组访问沿用数组自身的边界和空引用检查规则。

## 动态对象中的缺失字段

字段缺失与字段存在但值为 null 是两种不同状态。存在性查询检查字段是否存在；缺失字段的普通读取报错，不自动返回 null。

```cpp
dynamic user = {name: null};
// user.has("name") 为 true，user.has("age") 为 false。
```

动态对象采用上述 null 规则，不要求为了 null 引入字符串可空性或弱类型转换。
