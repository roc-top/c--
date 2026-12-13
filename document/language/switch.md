# switch 分支匹配

`switch` 按表达式的值选择唯一一个分支执行。它是语言里处理多路分支、字符分类（含 Unicode）的主要手段。本章写全语法规则与 **Unicode 集合的完整名单**。

## 支持的表达式类型

`switch (expr)` 的 `expr` 只能是下面几类之一：

| 类型 | 说明 |
| --- | --- |
| 整数族 | `int8`/`uint8`/`int16`/`uint16`/`int`/`uint`/`int64`/`uint64`（以及语义上视为整数的同类） |
| `char` | 字节 |
| `wchar` | Unicode 标量；**只有**这类才能用 `Unicode.Script.*` / `Unicode.Category.*` |
| `bool` | `true` / `false`；**不支持**范围 `a..b` |
| `string` | 按字符串内容精确匹配；**不支持**范围 |

表达式**只求值一次**。

## 分支写法

每个 `case` / `default` 后面是**花括号块**，不是 C 那种冒号贯穿：

```cpp
switch (score) {
    case 90..100 {
        println("优秀");
        break;
    }
    case 60..89 {
        println("及格");
        break;
    }
    default {
        println("继续加油");
        break;
    }
}
```

### 分支必须显式结束

每个分支离开时必须用下面之一，**不能**执行到块末尾再“掉进”下一个 case（语言没有 fall-through）：

- `break`：离开最近的 `switch` 或循环（含义与所在结构一致；内层循环的 `break` **不会**结束外层 `switch`）
- `return`
- `throw` / `throw;`
- 指向**外层循环**的 `continue`

`default` 可省略；若有，必须写在所有 `case` 之后。

## case 匹配项

一个 `case` 可以写多个匹配项，用逗号分隔；匹配到任一项即进入该分支：

```cpp
case 1, 2, 3 { ... break; }
case 'a'..'z', 'A'..'Z' { ... break; }
```

### 常量从哪里来

匹配项必须是**编译期常量**：

- 字面量：`42`、`'中'`、`"hello"`、`true`
- 可求值的 `const` 名字
- 整数常量算术（仍须在编译期算死）

**不能**用运行时变量或函数调用。

### 范围 `a..b`

- 含义是闭区间：含 `a` 与 `b`。
- 整数之间可以写任意常量范围（只要 `a <= b`，且落在 switch 类型可表示范围内）。
- `bool` 禁止范围。
- `string` 禁止范围，只能整串相等。
- `char` / `wchar` 的范围有额外限制：两端必须同属下面**同一组** ASCII：
  - 数字：`'0'`…`'9'`（码点 48–57）
  - 大写字母：`'A'`…`'Z'`（65–90）
  - 小写字母：`'a'`…`'z'`（97–122）
- 两端不能一边是字符、一边是整数。
- 中文、标点、emoji 等**不要**写字符范围，改用字面量列表，或（仅 `wchar`）用下面的 Unicode 集合。

```cpp
case -10..10 { break; }          // 整数 OK
case '0'..'9' { break; }         // 同组 ASCII 数字 OK
case 'a'..'z', 'A'..'Z' { break; } // 两组分写，逗号并列 OK
// case 'A'..'z' { }             // 错误：跨越了大小写两组
// case '中'..'国' { }           // 错误：不是同组 ASCII
```

## 重叠检查（编译期）

所有匹配项（含同一 `case` 内部、不同 `case` 之间）的取值集合**不得相交**。范围、常量、Unicode 集合展开后的码点区间都会参与检查；冲突直接报错，**不会**按书写顺序“先写的优先”。

`default` 不参与重叠检查。

典型冲突：

```cpp
// 错误：'0'..'9' 与 DecimalNumber 都覆盖 ASCII 数字
switch (ch) {
    case '0'..'9' { break; }
    case Unicode.Category.DecimalNumber { break; }
}
```

## Unicode 集合（仅 wchar）

写法固定为：

```text
Unicode.Category.<名称>
Unicode.Script.<名称>
```

数据来自 **Unicode 16.0.0** 静态表（与平台 libc 的 Unicode 版本无关）。未知名称会报错：`未知 Unicode 集合: …`。

### 明确不支持

- 缩写别名（例如不能把 `Hani` 当成 `Han`）
- `Unicode.Script.Unknown`
- `Script_Extensions`（按扩展文字属性匹配）
- 在 `char` / `int` / `string` / `bool` 的 switch 里使用 Unicode 集合

### Category（通用类别）——完整名单（共 3 个）

语言**只**开放下面三个 Category，没有第四个：

| 写法 | 含义 | 注意 |
| --- | --- | --- |
| `Unicode.Category.Letter` | 字母类码点（Unicode 通用类别中的 Letter） | 远宽于 ASCII `'a'..'z'` |
| `Unicode.Category.DecimalNumber` | 十进制数字类码点 | **包含**全角数字等；匹配成功**不会**自动把字符变成整数 |
| `Unicode.Category.Punctuation` | 标点类码点 | 与 ASCII 标点列表不是同一概念 |

```cpp
void classifyDigit(wchar ch) {
    switch (ch) {
        case Unicode.Category.DecimalNumber {
            println("是十进制数字字符（不一定是 ASCII 0-9）");
            break;
        }
        default {
            println("不是 DecimalNumber");
            break;
        }
    }
}
```

### Script（文字系统）——完整名单（共 170 个）

`Unicode.Script.<名>` 使用 Unicode 官方 **Script 规范名称**（Scripts.txt 里显式列出的名字，下划线形式）。这是文字系统分类，**不是**自然语言：例如 `Han` 表示汉字文字系统，不等于“现代汉语”。

下面是当前编译器接受的**全部** Script 名称（写 case 时前面加 `Unicode.Script.`）：

| 名称 | 名称 | 名称 |
| --- | --- | --- |
| `Adlam` | `Ahom` | `Anatolian_Hieroglyphs` |
| `Arabic` | `Armenian` | `Avestan` |
| `Balinese` | `Bamum` | `Bassa_Vah` |
| `Batak` | `Bengali` | `Bhaiksuki` |
| `Bopomofo` | `Brahmi` | `Braille` |
| `Buginese` | `Buhid` | `Canadian_Aboriginal` |
| `Carian` | `Caucasian_Albanian` | `Chakma` |
| `Cham` | `Cherokee` | `Chorasmian` |
| `Common` | `Coptic` | `Cuneiform` |
| `Cypriot` | `Cypro_Minoan` | `Cyrillic` |
| `Deseret` | `Devanagari` | `Dives_Akuru` |
| `Dogra` | `Duployan` | `Egyptian_Hieroglyphs` |
| `Elbasan` | `Elymaic` | `Ethiopic` |
| `Garay` | `Georgian` | `Glagolitic` |
| `Gothic` | `Grantha` | `Greek` |
| `Gujarati` | `Gunjala_Gondi` | `Gurmukhi` |
| `Gurung_Khema` | `Han` | `Hangul` |
| `Hanifi_Rohingya` | `Hanunoo` | `Hatran` |
| `Hebrew` | `Hiragana` | `Imperial_Aramaic` |
| `Inherited` | `Inscriptional_Pahlavi` | `Inscriptional_Parthian` |
| `Javanese` | `Kaithi` | `Kannada` |
| `Katakana` | `Kawi` | `Kayah_Li` |
| `Kharoshthi` | `Khitan_Small_Script` | `Khmer` |
| `Khojki` | `Khudawadi` | `Kirat_Rai` |
| `Lao` | `Latin` | `Lepcha` |
| `Limbu` | `Linear_A` | `Linear_B` |
| `Lisu` | `Lycian` | `Lydian` |
| `Mahajani` | `Makasar` | `Malayalam` |
| `Mandaic` | `Manichaean` | `Marchen` |
| `Masaram_Gondi` | `Medefaidrin` | `Meetei_Mayek` |
| `Mende_Kikakui` | `Meroitic_Cursive` | `Meroitic_Hieroglyphs` |
| `Miao` | `Modi` | `Mongolian` |
| `Mro` | `Multani` | `Myanmar` |
| `Nabataean` | `Nag_Mundari` | `Nandinagari` |
| `New_Tai_Lue` | `Newa` | `Nko` |
| `Nushu` | `Nyiakeng_Puachue_Hmong` | `Ogham` |
| `Ol_Chiki` | `Ol_Onal` | `Old_Hungarian` |
| `Old_Italic` | `Old_North_Arabian` | `Old_Permic` |
| `Old_Persian` | `Old_Sogdian` | `Old_South_Arabian` |
| `Old_Turkic` | `Old_Uyghur` | `Oriya` |
| `Osage` | `Osmanya` | `Pahawh_Hmong` |
| `Palmyrene` | `Pau_Cin_Hau` | `Phags_Pa` |
| `Phoenician` | `Psalter_Pahlavi` | `Rejang` |
| `Runic` | `Samaritan` | `Saurashtra` |
| `Sharada` | `Shavian` | `Siddham` |
| `SignWriting` | `Sinhala` | `Sogdian` |
| `Sora_Sompeng` | `Soyombo` | `Sundanese` |
| `Sunuwar` | `Syloti_Nagri` | `Syriac` |
| `Tagalog` | `Tagbanwa` | `Tai_Le` |
| `Tai_Tham` | `Tai_Viet` | `Takri` |
| `Tamil` | `Tangsa` | `Tangut` |
| `Telugu` | `Thaana` | `Thai` |
| `Tibetan` | `Tifinagh` | `Tirhuta` |
| `Todhri` | `Toto` | `Tulu_Tigalari` |
| `Ugaritic` | `Vai` | `Vithkuqi` |
| `Wancho` | `Warang_Citi` | `Yezidi` |
| `Yi` | `Zanabazar_Square` |  |

常用示例：

```cpp
void kind(wchar ch) {
    switch (ch) {
        case 'a'..'z', 'A'..'Z' {
            println("ASCII 拉丁字母");
            break;
        }
        case Unicode.Script.Latin {
            // 注意：与上一支可能重叠的码点不能同时出现在同一 switch 里。
            // 若既要 ASCII 又要其它拉丁扩展，应只保留 Script.Latin，或把 ASCII 并进同一 case。
            println("拉丁文字系统");
            break;
        }
        case Unicode.Script.Han {
            println("汉字文字系统");
            break;
        }
        case Unicode.Script.Hiragana {
            println("平假名");
            break;
        }
        case Unicode.Script.Katakana {
            println("片假名");
            break;
        }
        case Unicode.Script.Hangul {
            println("谚文");
            break;
        }
        case Unicode.Category.DecimalNumber {
            println("十进制数字字符");
            break;
        }
        default {
            println("其他");
            break;
        }
    }
}
```

上面示例里若同时写 `'a'..'z'` 与 `Unicode.Script.Latin`，会因重叠编译失败；请按互斥原则拆分 switch 或合并到同一 `case`。

更稳妥的互斥写法：

```cpp
void kindSafe(wchar ch) {
    switch (ch) {
        case Unicode.Script.Latin {
            println("拉丁文字系统（含基本拉丁字母及该 Script 表中的全部码点）");
            break;
        }
        case Unicode.Script.Han {
            println("汉字文字系统");
            break;
        }
        case Unicode.Category.DecimalNumber {
            println("十进制数字字符");
            break;
        }
        default {
            println("其他");
            break;
        }
    }
}
```

## 完整小例子

```cpp
int main() {
    wchar ch = '中';
    switch (ch) {
        case Unicode.Script.Han {
            println("汉字文字系统");
            break;
        }
        case Unicode.Script.Hiragana, Unicode.Script.Katakana {
            println("假名");
            break;
        }
        case Unicode.Category.DecimalNumber {
            println("十进制数字字符");
            break;
        }
        case Unicode.Category.Punctuation {
            println("标点");
            break;
        }
        default {
            println("其他");
            break;
        }
    }
    return 0;
}
```

注意：`Unicode.Script.Han` 与 `Unicode.Category.Letter` 在码点上大量相交，**不能**写在同一个 `switch` 里；需要“先认汉字再认其它字母”时，请拆成两个 `switch` 或改用 `if`。

## 与其它章节

- 控制流总览：[入门与基础语法](01-basics.md)
- `wchar` / 字符串：[数组与字符串](04-arrays-strings.md)
- 速查与测试入口：[switch 指南](../guides/switch.md)
- 设计细则索引：[switch（impl）](../impl/switch.md)

离开 `case` / `default` 块时，`defer` 等清理与其它控制流一致。
