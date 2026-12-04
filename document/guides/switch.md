# switch 分支匹配

switch 支持整数、char、wchar、bool 和 string，表达式只求值一次。每个分支都有独立的花括号作用域，不使用冒号。

```cpp
int main() {
    wchar ch = '中';
    switch (ch) {
        case 'a'..'z', 'A'..'Z' {
            println("ASCII 字母");
            break;
        }
        case Unicode.Script.Han {
            println("汉字");
            break;
        }
        case Unicode.Category.DecimalNumber {
            println("十进制数字");
            break;
        }
        default {
            println("其他字符");
            break;
        }
    }
    return 0;
}
```

分支必须显式终止：break 退出最近的 switch 或循环；return、throw、指向外层循环的 continue 也可以终止分支。不能直接落到分支末尾，不会贯穿到下个 case。内层循环的 break 不会退出外层 switch。default 可省略，若存在必须最后。

整数支持闭区间，例如 `case -10..10`；字符范围只能位于同组 ASCII 数字、大写字母或小写字母内。标点和中文字符使用列表或 Unicode 集合。两端必须是常量，不能混用整数与字符。

case 支持常量字面量、可求值的 const 名称和整数常量算术；不能使用运行时变量或函数调用。字符串支持常量字面量及对应 const 名称，不支持范围。

Unicode 集合仅用于 wchar，固定采用 Unicode 16.0.0：Script 支持官方规范名称，如 Han、Hangul、Hiragana、Katakana、Latin；Category 支持 Letter、DecimalNumber、Punctuation。DecimalNumber 包括全角数字等，不表示自动转换为整数。Han 是文字系统分类，不等于中文语言。

所有 case 匹配项必须互不重叠，包括同一分支内部。范围端点、转换后的常量、Unicode 集合的交集均在编译期检查，冲突直接报错，不按分支顺序选择。例如 `'0'..'9'` 与 `Unicode.Category.DecimalNumber` 不能出现在同一 switch 中。default 不参与重叠检查。

完整示例见 [switch.c--](../../test/e2e/switch.c--)；设计规则见 [switch 设计](../../design/switch.md)。
