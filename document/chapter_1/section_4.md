### 第一章 导言

#### 1.4 常量

在结束讨论温度转化程序之前，我们再看看一下`常量`。在程序中使用`300`、`20`等类似的“`幻数`”并不是一个好习惯，他几乎无法向以后阅读代码的人提供什么有用的信息，而且使程序的修改变得更困难。

对于这种`幻数`的处理，通常做法是起个名字。

`c--`中提供了一个`const`修饰符作为解决方案，看下面的例子：

```c
import {printf} from @"c--/stdio";

const int LOWER = 0;
const int UPPER = 300;
const int STEP  = 20;

/* 打印华氏温度与摄氏温度对照表 */
int main(){
    int fahr;
    
    for(fahr=LOWER; fahr<=UPPER; fahr=fahr+STEP){
        printf("%3.0f %6.1f\n", fahr, (5/9.0)*(fahr - 32));
    }

    return 0;
}
```

我们会在后面讨论包管理的章节中详细介绍包内常量。