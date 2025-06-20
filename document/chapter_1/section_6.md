### 第一章 导言

#### 1.6 数组
传统意义上的数组可以看做是一整块连续的数据集合，我们看下面的一个例子：

```c
import {printf} from @"c--/stdio";

// 一个不太严谨的查询每月天数
int main(){
    int daysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
   
    printf("四月份有%s天\n", daysInMonth[3]); // 输出: 四月份有30天
    return 0;
}
```
该程序中的声明语句`int daysInMonth[12]`将变量`daysInMonth`声明为由`12`个整型数构成的数组。
在`c--`中，数组的第一项下标是`0`，因此该数组中的`12`个元素分别是`daysInMonth[0]` `daysInMonth[1]` `daysInMonth[2]` ... `daysInMonth[11]`。
紧接着，`=`单等号后面的`{}`构成了一个数组的初始值列表。

另外在`c--`中还提供了可变长度数组，其声明格式为`int daysInMonth[]`, 也就是在`[]`不写数组长度。
对于上面的不变长数组`daysInMonth`，也可以通过`daysInMonth.length`获取数组变量长度。
另外对于可变数组，`c--`还贴心的提供了`daysInMonth.size`获取其使用长度，请看下面的例子：
```c
import {getChar, putChar, EOF, printf} from @"c--/stdio";

// 简单的字符加密。
int main(){
    int chars[];
    
    while((c = getChar()) != EOF){
        chars[] = c;
    }
    printf("字符长度: %d\n", chars.size);
    
    for(int i=0; i < chars.size; ++i){
        chars[i] = chars[i] + 1;
    }
    
    printf("加密后的内容: \n");
    for(i, k : chars){
        putChar(i);
    }
    return 0;
}
```
上面的字符加密只是个玩具，但是他能说明几个问题：对于可变长度的数组，`chars.size`可以获得真实使用的长度，同时`c--`还贴心的提供了不同的`for`循环语句，读者可以对比上面`for`语句的差异。

```c
for(i, k : chars){
    
}
// 和下面的是等价的。
for(i : chars){ // 下标k可选
    
}
```
新提供的`for :`语法可以不声明变量和下标的类型，编译器可以自动推断。

这里还有一个新的问题，请看下面的代码：
```c
```c

int main(){
    int chars[]; // 声明可变数组
    chars[3] = 10;
    
    printf("%d\n", chars[4]);
}
```
