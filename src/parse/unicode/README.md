# switch Unicode 数据

SwitchUnicode.h 为 Unicode 16.0.0 的静态生成表，不依赖目标平台的 Unicode 库。

官方源文件：

- https://www.unicode.org/Public/16.0.0/ucd/Scripts.txt
- https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt

重新生成：

```sh
python3 src/parse/unicode/generate.py /path/to/Scripts.txt /path/to/UnicodeData.txt
```

脚本验证源文件 SHA-256，按相同顺序合并区间；生成结果用于语义重叠检查和原生后端的平衡区间判断树。构建本身不访问网络。

支持所有 Scripts.txt 中显式列出的 Script 规范名称（无缩写别名），以及 Category.Letter、Category.DecimalNumber、Category.Punctuation。未公开 Script.Unknown 和 Script_Extensions。

数据许可见 LICENSE.txt。
