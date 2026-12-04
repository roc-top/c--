# switch：常量、范围与 Unicode 集合匹配

## 结构

```cpp
switch (ch) {
    case 'A' {
        println("大写 A");
        break;
    }
    case 'a'..'z' {
        println("ASCII 小写字母");
        break;
    }
    case '.', ',', '!' {
        println("指定标点");
        break;
    }
    case Unicode.Script.Han {
        println("汉字");
        break;
    }
    case Unicode.Script.Hiragana, Unicode.Script.Katakana {
        println("日文假名");
        break;
    }
    case Unicode.Category.DecimalNumber {
        println("Unicode 十进制数字");
        break;
    }
    default {
        println("其他字符");
        break;
    }
}
```

表达式只求值一次。每个分支必须使用大括号，拥有独立作用域。多个匹配项以逗号分隔，不使用冒号。default 可省略，最多一个且必须位于最后；没有匹配且没有 default 时，继续执行 switch 后面的语句。

## 显式终止

禁止隐式贯穿，也禁止分支末尾自动退出。每条可达执行路径必须显式终止：通常使用 break；已通过 return、throw 或指向外层循环的合法 continue 离开的路径无需追加 break。存在可达路径直接落到分支末尾时，编译报错。

break 退出最近的循环或 switch。分支内部循环中的 break 只退出该循环，不能充当分支的终止。continue 跳过 switch，作用于最近的外层循环；没有外层循环时编译报错。不支持带标签跳转。

离开作用域时执行相应清理，规则与其他控制流一致。

## 匹配类型

| 表达式类型 | 匹配项 |
| --- | --- |
| 整数 | 编译期常量、列表、整数闭区间 |
| char | 字符常量、列表、受限 ASCII 字符范围 |
| wchar | 字符常量、列表、受限 ASCII 字符范围、Unicode 具名集合 |
| bool | true、false |
| string | 字符串常量、列表，按内容精确比较 |

不支持浮点、对象或 dynamic 匹配。普通匹配项必须是编译期常量，按目标类型检查转换，禁止静默截断或越界。字符转换沿用语言既有规则；ASCII char 常量可转换为 wchar。

'A' 的字面量类型为 char，转换成 wchar 后仍表示 U+0041。比较的是类型检查及转换后的值，不是自然语言意义上的相似字符。

## 范围

```cpp
switch (code) {
    case 1..10 {
        break;
    }
}
```

范围包含两个端点；端点必须是编译期常量，下限不得大于上限。字符和整数不能混合作为范围端点。

字符范围的两个端点必须同属以下一组，允许组内子区间：

- '0'..'9'
- 'a'..'z'
- 'A'..'Z'

禁止标点范围、跨组字符范围和中文字符范围。字符是否采用 Unicode 转义拼写不改变此限制。离散符号使用列表，不通过编码区间猜测语义分类。字符串和 bool 不支持范围。

## Unicode 具名集合

仅 wchar 支持 Unicode 集合匹配。集合由编译器提供，不依赖操作系统区域设置。

- Unicode.Script.* 表示 Unicode Script 属性，例如 Han、Latin、Greek、Cyrillic、Hangul、Hiragana、Katakana。
- Unicode.Category.* 表示字符类别，例如 Letter、DecimalNumber、Punctuation。

Script 使用单值 Script 属性，不混用 Script_Extensions。Hangul、Hiragana、Katakana 互不包含；Han 表示汉字书写系统，不等于中文语言使用的全部字符。

DecimalNumber 包含 ASCII 数字、全角数字、阿拉伯印度数字等十进制数字字符，不包含中文“一二三”或罗马数字“ⅠⅡⅢ”。分类匹配不执行数字转换。

具名集合可以由多个不连续区间组成，不是普通枚举常量。编译器必须固定并公开使用的 Unicode 数据版本；数据版本为 Unicode 16.0.0。Script 名称使用该版本 Scripts.txt 中的规范属性值（例如 Old_Italic），不接受缩写别名；Category 公开 Letter、DecimalNumber、Punctuation。升级时重新检查分支重叠。

## 严格重叠检查

同一 switch 内，所有匹配项在目标类型下的集合必须两两不相交，包括同一 case 内部。单值、列表、范围及 Unicode 集合统一参与编译期检查，不采用按源码顺序优先匹配。

以下情况均编译报错：

```cpp
case 1..10 { break; }
case 10..20 { break; } // 重叠于 10
```

```cpp
case '0'..'9' { break; }
case Unicode.Category.DecimalNumber { break; } // 重叠于 '0' 等
```

```cpp
case Unicode.Script.Latin { break; }
case Unicode.Category.Letter { break; } // 存在交集
```

转换后相同的常量也视为重复，例如允许整数匹配时的 'A' 与 65。诊断应指出冲突的两个位置，并尽可能给出重叠值或字符。default 表示所有未被显式分支覆盖的值，不参与冲突检查。
