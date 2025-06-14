### 第一章 导言

#### 1.2 变量与算数表达式

我们来看下面的例子，温度的表述有**华氏温度**和**摄氏温度**两种，他们遵循一个转换规则：`°C = (5/9)*(°F - 32)`，所以就有了下面的对照表：

| 华氏温度 | 摄氏温度 |
|------|------|
| 0    | -17  |
| 20   | -6   |
| 40   | 4    |
| 60   | 15   |
| 80   | 26   |
| 100  | 37   |
| 120  | 48   |

```c
import {printf} from @"c--/stdio";

/* 当fahr=0, 20, 40 ...300时，
   分别打印华氏温度与摄氏温度对照表 */
int main(){
    int fahr, celsius;
    int lower, upper, setop;
    
    lower = 0;   // 华氏温度表的开始
    upper = 300; // 华氏温度表的结束
    step  = 20;  // 每一次华氏温度增加的长度
    
    fahr = lower;
    while (fahr <= upper) {
        celsius = (5/9)*(fahr - 32);
        printf("%d\t%d\n", fahr, celsius);
        fahr = fahr + step;
    }
    
    return 0;
}
```
