# 类与对象

类定义引用类型：变量保存的是对象引用，多个变量可以指向同一个对象。对象由垃圾回收器管理，**不需要**手动释放。

## 声明与构造

```cpp
class Point {
    public int x;
    public int y;

    public Point() {}

    public Point(int x, int y) {
        this.x = x;
        this.y = y;
    }

    public int manhattan() {
        int ax = this.x < 0 ? 0 - this.x : this.x;
        int ay = this.y < 0 ? 0 - this.y : this.y;
        return ax + ay;
    }
}

int main() {
    Point p = new Point(3, 4);
    Point named = new Point(y: 4, x: 3);
    println(p.manhattan() ~ "");
    return 0;
}
```

要点：

- `Point p;` 只得到空引用，不会自动 `new`；需要对象时显式 `new`。
- 用 `new` 创建实例；构造函数与类同名，**没有返回类型**，可按参数个数、类型和数组维数重载。
- 选构造函数时：先精确匹配，再考虑类型提升等隐式转换；对象形参优先匹配更近的基类。无法唯一选定时要写显式转换。**先选定再检查访问权限**，不能因不可访问就改选另一个。
- 未声明任何构造函数时，提供隐式无参构造。基类构造只写直接基类；省略时选可访问的无参基类构造。**不支持**同一类内构造函数的委托重载（`this(...)` 链）。
- 计算 `: Base(...)` 实参时不能用尚未完成构造的 `this`。
- 构造函数不会被继承；子类要显式写自己的构造，并可用 `: Base(args)` 调基类。
- `this` 在实例方法 / 构造函数中可用，但不能给 `this` 赋值。字段初始化器在类作用域解析，同名构造参数**不会**遮住字段名。
- 访问修饰：`public` / `private`（默认）/ `protected`。
- 可以有 `static` 字段与方法，用 `ClassName::member` 访问；不要用 `ClassName.member` 访问静态成员。

**初始化顺序**：数值字段为 0、布尔为 `false`、引用为 `null`、字符串为默认空值 → 基类部分（先基类字段初始化器，再基类构造体）→ 派生类字段初始化器（按声明顺序）→ 派生类构造体。

## 继承与方法覆写

```cpp
class Animal {
    public string name;

    public Animal(string name) {
        this.name = name;
    }

    public string speak() {
        return "...";
    }
}

class Dog : Animal {
    public Dog(string name) : Animal(name) {}

    public string speak() {
        return "汪";
    }
}

int main() {
    Animal a = new Dog("旺财");
    println(a.speak());          // 动态分派 → "汪"
    Dog d = (Dog)a;              // 安全向下转换
    if (a is Dog) {
        println(d.name);
    }
    return 0;
}
```

注意：

- **没有** `virtual` / `override` 关键字。子类里同名同签名的方法就是覆写；调用走类描述符上的分派表。
- 派生引用可赋给基类引用，仍指向同一对象，不截断派生字段。
- 向下转换 `(Dog)a` 在运行时沿类描述链核对：匹配则仍是同一对象；空引用保持为空；否则抛 `RuntimeError`。`a is Dog` 走同一条链，只返回真假（空引用与不匹配均为假）。两类型无继承关系时 `is` 恒假，编译期直接报错。
- 类引用可以是 `null`：`Dog d = null;`，用 `d is null` 判断。对空引用取字段或调方法会失败。

## 静态成员

```cpp
class Counter {
    public static int total;

    public static void bump() {
        Counter::total++;
    }
}

int main() {
    Counter::bump();
    Counter::bump();
    return Counter::total == 2 ? 0 : 1;
}
```

写 `Counter.total`（点号）通常不对；静态成员用 `::`。

## 对象比较与共享

类实例按**引用**比较相等：两个变量指向同一对象才是 `==`；比较双方须为同一类型或存在继承关系。没有用户自定义的值相等运算符。对象用于条件时：空引用为假，非空为真（字段是否为零不影响真假）。

传参、赋值、返回值、装进数组或 `var` 时，都只复制引用，不复制对象内容；形参里改字段会影响同一对象，让形参指向别的对象不会改变调用方变量。

## 终结器

类（或它继承的基类）可以提供一个零参数、返回 `void` 的 `finalize()` 方法。对这种类构造对象时，编译器会自动登记终结器；对象不可达后在 GC 的标记结束阶段被保留，并以一个独立任务执行 `finalize()`。终结器只执行一次。

```cpp
class Temp {
    public int id;
    public void finalize() {
        // 轻量收尾；此时任务已从 GC 线程派发
    }
}

int main() {
    Temp t = new Temp();
    t = null;
    gcCollect();          // 之后 finalize 会在异步任务中运行
    return 0;
}
```

注意事项：

- 只有零参数、返回 `void` 的 `finalize()` 会被自动识别；静态方法、带参数或返回非 `void` 的方法不会登记。
- 终结器异步执行，运行时间不确定；进程退出前不保证所有终结器都已运行。
- 强引用（包括局部变量、调用参数装箱临时值、内联帧中的临时值）会推迟终结；验证回收时应在独立函数中创建并丢弃目标。
- 终结器任务和其他任务一样可能并发执行；共享状态需要自行同步。不要在终结器中阻塞或做长操作。
- 终结器可以在任务中把对象重新存入全局引用，使其再存活；自动登记只执行一次，不会因复活而再次运行。
- `finalize()` 仍然是普通方法，用户也可以显式调用。

## 并发与 atomic

多协程共享同一对象引用时，普通读改写**不**保证整体一致性。须对**标量字段**分别写 `atomic(p.x) { ... }`；**不支持** `atomic(p)` 锁住整个对象，也不会递归保护其他字段或字段里的引用对象/数组（数组字段见 [数组与字符串](04-arrays-strings.md)，块内限制见 [atomic](08-atomic.md)）。

## 资源句柄不是 GC 的责任

像文件、套接字这类操作系统资源，即使对象被 GC 掉，也不保证自动关闭。应使用 `defer` 显式 `close()`（见 [异常与 defer](06-exceptions.md) 与 [标准库](09-stdlib.md)）。

## 下一步

处理批量数据：[数组与字符串](04-arrays-strings.md)。
