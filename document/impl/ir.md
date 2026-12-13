# IR 设计（src/ir）

C-- 的中间表示。目标是**产出合法的 LLVM IR**，从而直接复用 LLVM 工具链做校验与对照；
优化与机器码生成仍由本项目自己实现，不调用 `llc`。

## 为什么用 LLVM IR 作为中间形态

| 收益 | 说明 |
| --- | --- |
| 校验免费 | `opt -passes=verify` / `llvm-as` 直接检查类型、支配关系、SSA 单定义、φ 完备、对齐 |
| 对照免费 | LLVM 各优化 pass 可当参照实现，逐条比对我们的输出 |
| 测试免费 | `.ll` 文本是回归夹具、bug 复现材料、fuzz 输入 |
| 语义明确 | 数值、溢出、浮点行为都有精确定义，不用自己发明 |

代价：语言语义必须与 LLVM 一致（见下节）。

## 与 LLVM 语义对齐（语言变更）

以下四条原本是 C-- 的自定义语义，现已改为 LLVM 语义：

| 项 | 原语义 | 现语义 |
| --- | --- | --- |
| 整数除零 / 取模除零 | 结果为 0 | `poison`（未定义行为） |
| 浮点除 ±0 | 强制 +0 | IEEE 默认（±inf / NaN） |
| 浮点转整数遇 NaN / 超范围 | 可捕获的运行时错误 | `poison` |
| 有符号溢出 | C 的未定义行为 | `add nsw` 等标记（一致，无需改） |

对应改动：[numeric-semantics.md](numeric-semantics.md) 的「零除数例外」整节、`:32` 的浮点除零例外、
`:31` 的浮点转整数错误，随 IR 落地一并删除。

直接结果是 IR 里**不需要任何运行时守卫**：`sdiv` / `fdiv` / `fptosi` 全部裸用。

一条重要原则：**比语言语义更定义的 IR 是安全的，更少定义就是错的**。例如「负数左移报错」
可以用 `shl nsw` 表达 —— 它没有完全刻画 UB，但绝不会让合法程序算错。

## 三个地址空间

这是 IR 层唯一必须偏离普通 LLVM IR 的地方，但仍是合法 IR。

| 地址空间 | 含义 | 搬栈时改写 | GC 扫描 |
| --- | --- | --- | --- |
| `0`（默认） | 只读数据段、全局、运行时内部 | 否 | 否 |
| `1`（Heap） | GC 托管堆 | 是 | 是 |
| `2`（Frame） | 语言栈帧 | 是（栈增长） | 否 |

依据 `frame-layout.md:106`：搬栈时只改写被标记的、值恰好落在旧栈范围内的字。

由此得到一条 C-- 专有的校验规则（LLVM 自己不会查）：

> `addrspace(2)` 的值不得跨越可能触发栈增长或 GC 的指令存活。

## 类型映射

| C-- | IR |
| --- | --- |
| `char` / `int8` / `uint8` | `i8` |
| `int16` / `uint16` | `i16` |
| `int` / `uint` | `i32` |
| `int64` / `uint64` | `i64` |
| `bool` | `i1` |
| `wchar` | `i32` |
| `float` / `double` | `float` / `double` |
| `string` | `{ ptr, i64 }` |
| `var` | `{ i64, i64 }`，整体作为一个值 |
| `T[]` | `ptr addrspace(1)` → `{ ptr, i64, i64 }` |
| 类实例 | `ptr addrspace(1)` → `%class.Foo` |

`var` 保持整体（不拆成两个独立值）：静态帧位图需要按 `{meta, payload}` 两处标记，
拆开就没法正确标记引用（见 [growable-stack.md](growable-stack.md) 的编译器要求）。

## 强制的实现选择

**1. 显式命名，绕开 LLVM 的未命名值编号。**

LLVM 的未命名值编号同时消耗基本块和指令的槽位，规则繁琐且容易出错。
本实现统一给每个有结果的值分配 `%tN`、每个块分配 `bbN`、每个形参分配 `%aN`。
产物更可读，且不会出现「instruction expected to be numbered」这类错误。

**2. opaque pointer（LLVM 15+）。**

`alloca` 与 `getelementptr` 的源元素类型不在指针类型里，必须用
`Instruction::setSourceElementType()` 显式记录，打印时才会输出。

**3. 扁平 opcode + 定长操作数区。**

不为每条指令建子类。指令属性用表驱动（`isTerminator` / `hasSideEffects` / …），
新增指令只需在 `Opcode` 里加一项、在属性表里加一行。

**4. Value / Use 侵入式双向链表。**

`replaceAllUsesWith` 必须在 O(1) 内把自己从旧值的使用链里摘除，否则所有基于它的
优化都会退化成全函数扫描。操作数区在构造时定长分配，之后不再扩容，保证 `Use` 地址稳定。

## 目录

```
src/ir/
├── Type.h/.cpp        类型与唯一化（Context）、DataLayout
├── Value.h/.cpp       Value / Use / User / RAUW、常量
├── Instruction.h/.cpp 操作码表、属性查询、指令打印
└── Module.h/.cpp      基本块 / 函数 / 全局变量 / Module / .ll 输出、CFG 与校验

src/irgen/
└── Generator.cpp      从 parse/ 的 AST 降级出上述 IR
```

`Context` 同时负责类型与常量的唯一化（对应 LLVM 的 `LLVMContext`），
不使用任何全局状态 —— 一次编译结束、`Context` 析构时全部回收。

## 调试信息

默认输出 LLVM 调试元数据（`CM_NO_DEBUG_INFO=1` 可关闭，用于对照产物）：

| 元数据 | 说明 |
| --- | --- |
| `!DICompileUnit` | 每个模块一个，`producer: "c--"`，`DW_LANG_C99` |
| `!DIFile` | 源文件路径（目录 + 文件名），按路径唯一化 |
| `!DISubprogram` | 每个函数定义一个，挂到 `define` 行上 |
| `!DILocation` | 行、列、scope；同一 `(行, 列, scope)` 只生成一条 |

`!llvm.dbg.cu` 与 `!llvm.module.flags`（Dwarf Version 4 / Debug Info Version 3）一并输出。

两条实现约束：

1. **行号用 32 位，列号必须钳到 65535**。生成代码里超过 65535 行的文件是常态，
   行号压成 16 位会静默回绕、产出错误的 `!dbg`。反过来，列号在 DWARF 里只有
   16 位：`DILocation` 的 `column` 超过 65535 时 LLVM 直接报
   `value for 'column' too large, limit is 65535` 并拒绝整份 IR。
   压缩成一行的大文件很容易超（12 万条语句的单行文件列号到 6 万以上），
   所以 `Instruction::setDebugLoc`（写入 IR 的唯一入口）把列号钳到
   `kMaxDebugColumn`。回归用例见 `test/ir/sem/w2.c--`。
2. **带调试信息的函数里每条指令都要有位置**。LLVM 要求可内联调用必须有 `!dbg`，
   缺一条会让整份调试信息被判为无效并丢弃。合成指令（入口 alloca、panic 块、
   `cm_main` 包装调用）没有对应源码节点，统一退回函数起始行。

位置解析走 `Lexer::position`（行首表 + 二分查找），不再是按字节线性扫描；
同一处源码连续生成的指令共用一次解析结果（`Generator::applyDebugLoc` 里按
「文本指针 + 长度」缓存）。

**列号按 UTF-8 码点计**，不是字节数：中文一行里一个字符占 3 字节，按字节算
插入符会偏出去两三倍。列号的扫描是**双向增量**的 —— 生成调试信息时位置并不
严格单调（赋值表达式先降级右操作数再降级左操作数），所以前进按字节加、回退
按字节减，两个方向都是 O(移动距离)。只在前进时增量、回退时从行首重扫，会让
压缩成一行的大文件退化成 O(行长的平方)（3 万条语句的单行文件实测 8.4 s，
改后 0.5 s 且随规模线性）。

分阶段计时用 `CM_IR_TIME=1`（输出 build / print 各自耗时、进程峰值内存与产物大小），
与 `CM_IR_STATS`、`CM_NO_DEBUG_INFO` 同类。峰值内存是单调的，相邻两行之差
就是该阶段新增的内存，定位「谁吃掉了几个 G」时直接看差值。

打印前默认自动校验；调用方已校验过时可以按模块 `setVerifyOnPrint(false)` 关掉
（`irgen` 在生成结束时校验一次，之后打印不再重复）。位置查找与 DISubprogram
生成都在这个开关之外，不受影响。

`DILocation` 去重只在同一个 scope（= 同一个函数）内做：不同函数的相同行列是
不同的位置。打印时同一函数的指令连续出现，所以只维护一张「当前 scope 的局部表」
即可 —— 每函数一条指令的输入完全不建表，单函数数万条也只占一张小表。

这张表用线性探测，**扩容重哈希必须与查询用完全相同的键函数**。槽里不存
scope（表本来就是单 scope 的），重哈希时若少喂一个字段（曾经写成 `scope = 0`），
条目会全部落在查询探不到的桶上，去重静默失效、`!DILocation` 数量翻倍。
现在两端统一走 `locHash(line, col, scope)`，重哈希传 `curScope_`。

## 打印性能

打印大模块时有三处成本，都在实现里做了处理：

| 成本 | 处理 |
| --- | --- |
| 每条指令多次 `std::string::append` 的容量检查 | 目标串有预留容量时直写；否则先写栈缓冲（512 B）再一次搬入 |
| `to_string` 的临时分配 | 操作数名、常量、`%tN` 全部用栈缓冲的无分配整数转换 |
| 输出字符串反复翻倍扩容 | 按 `指令数 × 120 + 函数数 × 320` 预留；不够会整块 memmove，比多占几十 MB 贵得多 |

打印器不直接和 `std::string&` 打交道，而是面向 `Sink`（只要「追加一段字节」）。

输出格式只有一份定义：`Value::appendTo(Sink&)` 是唯一的纯虚函数，`print()` 与
`appendTo(std::string&)` 都由它派生（后者通过 `StringSink` 适配）。以前每个值类型
要维护三份等价实现，既容易漂移（浮点常量一度退回 `snprintf`），也没有任何收益。

`%tN` 在指令**进入基本块时**分配（`BasicBlock::nameIfNeeded`），因此打印是纯只读操作：
同一模块可以重复打印、可以并发打印，也不会因为「打印过一次」而改变 IR 状态。
以前是打印前跑一遍 `assignTemps` 扫全函数补编号，30 万个小函数就是 60 万次遍历。

名字**属于函数**。`BasicBlock::detach` 会把名字一并归还（`nameId = 0`），
指令重新插入任何块时都从目标函数的计数器拿新编号。不清掉的话，把指令从一个
函数搬到另一个函数会与目标函数已有的 `%tN` 撞车，产出 LLVM 拒绝的
`multiple definition of local value`。verifier 另有一道 `checkNames` 兜底：
用位图检查编号唯一且不超过函数计数器，编号空间异常大时退化为只查上界。

## 内存占用

大模块的内存几乎全部花在「把整份 IR 留在内存里」上，所以每条指令的对象大小
直接乘以千万级。当前单个 SSA 值的成本：

| 对象 | 大小 | 说明 |
| --- | --- | --- |
| `Instruction` | 104 B | 字段按大小排序消掉对齐空洞；`align_` 用 16 位、`ipred_`/`fpred_` 用 8 位 |
| `Use` | 32 B | 与 LLVM 一致：值指针、所属者、使用链前后指针 |
| `Value` + `User` | 40 B | 操作数区所有权用 `operandCount_` 的最高位标记，不再额外占一个 `unique_ptr` |

一条二元指令（2 个操作数）合计 168 B，50 MiB 语句型源文件（1310 万条指令）
约 2.2 GB。这部分没有更省的表示方式，除非改成流式「生成一个函数就打印并释放」，
但那样必须放弃整模块校验与跨函数重排。

真正的浪费在打印路径上，都已修掉：

| 问题 | 影响 | 处理 |
| --- | --- | --- |
| `printModule()` 返回整份文本，Driver 再拷成 `vector<uint8_t>` 写文件 | 1.6 GB 文本 → 峰值 3.2 GB | Driver 直接用 `irgen::generate(std::ostream&)` 流式写临时文件再改名 |
| 函数体打印绕过 1 MB 分段 flush，直接往 `Writer::buf()` 里追加 | 整个函数体（1.4 GB）驻留，且一路翻倍 memmove | 内层循环每写一条指令检查一次 `kFlushBytes` |
| 调试元数据整段追加到缓冲 | 748 MB 元数据全在内存 | `DebugInfo::appendTo` 改写成 `Sink&`，与指令文本走同一套分段 flush |
| `DILocation` 去重表每槽 20 B、装载上限 0.5 | 单函数 1300 万位置 → 671 MB | 槽里不再重复存 scope，降至 12 B；装载上限放到 0.8 → 201 MB |

实测（50 MiB 源文件，Release，默认带调试信息）：

| 输入 | 改造前峰值 | 改造后峰值 |
| --- | --- | --- |
| 语句型（1310 万条指令，1.6 GB IR） | 7.02 GB | 3.74 GB |
| 函数型（30 万个小函数） | — | 1.84 GB |

另外两处与内存相关的不变量：

- **指令 Arena 不存指针表**。块内每条指令的大小可以由它自己的操作数个数反推
  （指令头 + n 个 `Use`，按 `Instruction` 对齐），所以结束时可顺序回放并逐条析构。
  原来维护一张「所有指令指针」的 vector，8 B/条、1300 万条就是 104 MB。
- **支配关系用迭代支配树 + 欧拉区间**，空间 O(块数)。早先给每个块存一个 B 位位图，
  空间是 O(B²/64)：单函数 1 万块要 12.5 MB、10 万块要 1.25 GB，而校验本不该吃内存。

前端本身（源码 + 记号 + AST）在这份输入上占 848 MB，同一份文件 clang
`-fsyntax-only` 需要 947 MB；作为对照，`clang -x c -O0 -c` 生成机器码需要 10.5 GB。

## 函数属性

打印时统一输出属性组 `#0 = { nounwind }`，函数定义与调用点都引用它：

| 属性 | 理由 |
| --- | --- |
| `nounwind` | C-- 的异常通过运行时 pending 值表达，不经过 LLVM unwinding |
| `noundef`（参数与返回值） | 生成的实参与返回值永远是已定义值；只用于整数/浮点/指针，`void` 与聚合类型不加 |

不加 `willreturn`：语言允许无限循环的函数，声称一定返回不成立。

## 校验

```sh
# 语法 + 语义
llvm-as ours.ll -o /dev/null
# 或（本仓库当前环境没有 llvm-as 时的替代）
clang -x ir -c -o /dev/null ours.ll

# 语义（支配、类型、SSA、φ 完备）
opt -passes=verify -disable-output ours.ll

# 让 LLVM 的优化真正跑一遍，确认语义正确而不只是语法合法
clang -x ir -c -O2 -o /dev/null ours.ll
```

最后一条最有价值：`mem2reg` / `SROA` / `instcombine` / `GVN` 能无警告跑过，
说明降级出来的 IR 语义是对的。

项目内另有一套轻量 verifier（`src/ir/Module.cpp` 的 `verifyModule`），在打印前自动运行，
覆盖 LLVM verifier 之外最容易出错、定位也最困难的几类问题。是否在打印前校验由
`Module::verifyOnPrint()` 决定（默认开）：代码生成器在 `build()` 结束时就校验过一次，
随后调用 `setVerifyOnPrint(false)`，避免同一模块查两遍——大模块上校验约占打印时间的一半。
手写模块（测试、工具）保持默认开启即可。

| 检查 | 说明 |
| --- | --- |
| 基本块形状 | 恰好一条终结指令、终结指令必须在块尾、后继非空 |
| 类型一致 | 二元运算/比较/`select`/`phi` 操作数同型、`ret` 与函数返回类型一致、`call` 参数与签名匹配 |
| CFG | 前驱按边重建并去重；支配关系用迭代支配树 + 欧拉区间求解（空间 O(块数)，带收敛上限） |
| SSA | 同块内不得「使用先于定义」，跨块的定义必须支配使用 |
| `phi` | 必须集中在块首；按**边**校验（同一前驱的多条边允许重复，但值必须相同），入边数量与前驱边数一致 |
| 符号 | 函数最多一条定义；同一函数内块标签不得重复；跳转目标必须属于当前函数 |
| 形参 | 形参个数必须与函数签名一致（否则打印器会伪造缺的形参名，产出非法 IR） |
| 归属 | 同一指令不得出现在两个块里；指令类操作数必须属于本函数 |
| 结果名 | `%tN` 在函数内唯一且不超过该函数的编号计数器（跨函数搬移 / 手工改名的兜底） |
| 控制流绑定 | 指令的 side 表（后继 / switch case / phi 入边）必须属于本函数（跨函数搬移的兜底） |
| 间接调用 | 被调用者必须是函数指针；实参必须有类型；结果不能是数组/函数类型 |

**已知缺口**：opaque pointer 不携带签名，所以间接调用（callee 不是 `Function`
常量）时无法校验参数个数、参数类型与返回类型。要补上需要给 `Call` 显式记录
被调用者的函数类型（与 `Alloca` 的 `srcElementType` 同理），这会改变 IR 的
存储结构与部分校验路径。目前 `irgen` 全部走直接调用，所以没有实际影响。

实现上按关注点拆成 `FunctionCheck` 的几个方法（`checkHeader` / `collectEdges` /
`collectOwnership` / `checkOperands` / `checkShapeAndType` / `checkPhiEdges` / `checkBlocks`），
支配与 SSA 单独走 `verifyDominance`。单块函数走一条零分配的快速路径：
归属用地址区间、顺序检查用栈上小数组，只有多块函数才建集合。
| 指令归属 | 同一指令不得出现在多个块；每个操作数引用的指令必须属于本函数 |
| 单块 SSA | 单块函数内操作数必须先于使用点定义（小函数用栈数组，大函数用哈希，超大块交给 LLVM） |
| `alloca` | 元素数量不得为负（LLVM 按无符号解释会分配天文数字） |

完整的支配、类型与 SSA 语义仍以 LLVM verifier 为准；上面这些只负责让错误在本项目内
就带着可读信息暴露出来，而不是等 `opt` 报一句难以回溯源码的断言。

`test/ir/run_validator.cmake` 把 LLVM 校验封装成 ctest 用例；
仓库里没有 LLVM 工具时退回 `clang -x ir`。
`test/ir/sem`（语义回归）与 `test/ir/corpus`（合法性回归）也已注册进 ctest（`-L ir`）。

## 后端骨架（src/backend）

后端参照 LLVM 分层，链路已经打通到「源码 → 机器码 → 系统 ld → 可执行文件」：

```
src/backend/
├── Target/         目标机注册、选项、系统链接器调用
├── SelectionDAG/   IR -> 选择 DAG（保留基本块与 CFG）
├── IRTranslator/   DAG -> MachineFunction（多基本块、显式 def/use）
├── CodeGen/        MachineOperand/Instr/BasicBlock/Function、活跃区间、Greedy RA
├── X86/            x86-64：调用 ABI 降级、指令选择、帧布局、真实机器码编码
├── MC/             目标文件布局（段、符号、重定位）与 Mach-O 写入
└── Passes/         Module / MachineFunction pass 管理
```

**默认产物是原生可执行文件（`--type=cli`）**；文本 IR 需 `--emit-llvm`。
前后端诊断与对照仍可用环境变量开启原生管线的中间阶段：

| 开关 | 做到哪一步 |
| --- | --- |
| `CM_CODEGEN_CHECK=1` | 跑完 IR → DAG → MachineFunction → 调用 ABI 降级 → 活跃区间 → 寄存器分配 → 帧布局 |
| `CM_CODEGEN_OBJ=path` | 再往下做指令选择、编码，只写目标文件（核对用） |
| `CM_CODEGEN_STOP_AT_FRAME=1` | 强制只做到帧布局（覆盖测试专用，不受指令选择覆盖面影响） |
| `CM_CODEGEN_CHECK=1` 且 `-o out` | 完整路径：目标文件 + 系统 `ld` → 可执行文件（不经过 clang） |
| `CM_CODEGEN_DUMP=1` | 每个 machine pass 之后把机器 IR 打印到标准错误（第一份是分配前形态） |

`test/ir/check_codegen_coverage.py`（ctest 用例 `ir_codegen_coverage`）显式打开
该开关，要求 `test/ir/{corpus,sem,compare}` 下全部用例都能走完
「IR → SelectionDAG → MachineFunction → 调用 ABI 降级 → 活跃区间 → 寄存器分配 → 帧布局」。

### 调用 ABI 降级的时机

调用降级（`src/backend/X86/X86CallLowering.cpp`）在寄存器分配**之前**运行，
把调用约定写进机器 IR：

- 实参位置是 `FixedArg`（`argN:reg`），返回值位置是 `FixedReturn`（`ret:rax`）；
- 调用破坏的寄存器是调用指令上的隐式 def，分配器据此保护跨调用存活的值；
- 第 7 个及以后的实参先用 `Store` 落进抽象位置 `OutgoingArg(k)`，帧布局再把
  它落成 `[rsp + 8k]`（出参区紧贴整帧底部，`rsp` 在调用时保持 16 字节对齐）。

寄存器分配器直接读取这些约束（包括跨调用值只能落在未被破坏的寄存器）；
帧布局之后，指令选择只按已经确定的位置发射搬运，不再自己判断调用约定。
尚未支持的形态（立即数/内存实参、函数指针调用等）明确报错。

### 能力矩阵（`test/ir/run_backend_matrix.py`，ctest 用例 `backend_matrix`）

按功能类别逐项编译并运行，分 `REQUIRED`（必须通过）与 `GAP`（已知未支持）两组：

- **REQUIRED 全绿**：标量算术（加减乘）、局部变量、`if`/`if-else`/`while`/`for`/
  `break`/`continue`/`do-while`、全部整型比较谓词、`&&`/`||`/`!`、比较结果当值用、
  任意个实参的调用（前 6 个走寄存器、其余压栈）、嵌套调用、递归、跨调用存活的值、
  三元表达式、全局变量（读写、多全局、函数内修改、布尔全局）、运行时函数调用
  （未定义符号 + `libcminus_rt.a`）。
- **GAP 全部是「明确报错」而不是「算错」**：除/取余、位运算与移位、数组、字符串、
  类与对象、`switch`、浮点、类型转换。每一项都以
  `指令选择: 尚未实现的机器指令（opcode=N）` 之类的具体诊断失败。

这份矩阵是**能力的唯一真相**：改了后端就跑一次，`GAP` 里突然通过的用例会被
提示移进 `REQUIRED`，`REQUIRED` 里任何一条失败都直接判失败。

### 编码层的坑（都已用逐字节用例锁住）

`test/mc_encode_test.cpp` 的期望字节全部来自 clang 汇编同一行再 `otool -tX`：

| 坑 | 后果 |
| --- | --- |
| `89 /r` 是 `MOV r/m, r`：ModRM 的 reg 字段是**源** | 方向反了会编成 `mov src, dst`，静默算错 |
| RSP/R12 作基址必须多输出 SIB；R12 的低 3 位才是 4 | 少一个字节，从这里开始整条指令流错位 |
| RBP/R13 作基址不能用 `mod=00`（表示无基址） | 要退化成 `mod=01 + disp8=0` |
| SIB 的 base 字段只有 3 位，高位属于 index | 不掩码会把 r12 写成 `index=rcx` |
| 8 位寄存器 4..7 不带 REX 表示 `ah/ch/dh/bh` | `setcc %spl` 会写错寄存器，必须显式带 REX |
| 立即数分档 `83 /ext ib` 与 `81 /ext id` 的界是 -128..127 | 只影响长度，但会让后续偏移全错 |

### 指令选择层的不变量

| 不变量 | 违背时的表现 |
| --- | --- |
| 实参搬进 ABI 寄存器是**并行复制** | 按顺序 mov 会互相覆盖（`f(a,b,c)` 中 c 占 rdx 而 b 也要进 rdx），结果悄悄算错 |
| `ICmp` 的结果要落成 `setcc` + `movzx` | CMP 只设标志位，把比较结果当值用会读到寄存器里的旧垃圾 |
| `unreachable` 落成 `ud2` | 否则「两个分支都 return 的 if-else」整条形态编译不了 |
| `CondJump` 的条件不是比较结果时按「非零为真」 | `if (从变量读出的 bool)` 会被判成未实现 |
| 函数地址与数据全局变量地址是两种操作数 | 数据全局地址不能被当成调用目标静默跳过，否则寄存器里是垃圾 |
| 只有声明的函数（运行时/外部库）不能进目标文件 | 否则和库里的定义撞成 `duplicate symbol` |
| 全局数据地址用 `lea r64, [rip + sym]` 物化 | `mov r32, imm32` 只放得下 32 位地址，跨段就错 |
| 溢出装卸用的中转寄存器不能被任何虚拟寄存器占用 | 溢出 Load 会覆盖仍然存活的值（7 参数调用曾在读栈传参时覆盖局部变量地址） |
| 溢出访存一律按 64 位读写 | 槽位是 8 字节；按使用指令的宽度读会把 64 位地址截成 32 位 |
| 未覆盖的 opcode 一律报错 | 静默降级 = 语义不同的代码，比编译失败危险得多 |

约定与易错点：

| 约定 | 原因 |
| --- | --- |
| 常量是独立节点，不能顶替指令 opcode | `add %x, 5` 曾被常量整体覆盖成 `Constant`，加法丢失 |
| 聚合常量（字符串 `{ptr, i64}`）展开成元素节点 | 否则全部字符串程序被后端拒绝 |
| 浮点常量按位模式保存在 `imm`，`width` 记位宽 | 与 LLVM 的 `ConstantFP` 一致，避免打印/比较丢精度 |
| `undef` / `poison` / `null` / 全零统一按 0 | 它们允许任意值，取 0 是合法选择 |
| def/use 只认操作数上的显式标记 | 曾按「第一个操作数就是目的」猜测，`Store`/终结指令会判错 |
| 重写虚拟寄存器用 `setReg`，不整体替换操作数 | 整体替换会丢掉 def/use/kill/dead |
| 基本块与 CFG 后继必须保留 | 拍平成单块会让 liveness 与 phi 消除永久失去依据 |

`test/llvm_backend_test.cpp`（ctest 用例 `llvm_backend`）把这些约定写成断言，
覆盖常量操作数、块划分与后继、`FNeg` 不能退化成 `Copy`、def 标记、聚合常量。

## 方法分派与类型转换的边界

这两处的当前语义与旧原生后端不同，是有意为之，**写在用例里**而不是靠约定：

**方法调用按接收者运行时类型虚分派**：读对象 word0 的 `CmClassInfo*`，沿 `base` 链找到定义了该方法的最近类再调用；无覆写时退化为直接调用。编译期仍按静态类型做重载解析。

```cpp
class Animal { public int legs() { return 4; } }
class Bird : Animal { public int legs() { return 2; } }
int count(Animal a) { return a.legs(); }

Bird b = new Bird();
b.legs()        // 2
count(b)        // 2 —— 形参静态类型是 Animal，运行时仍调到 Bird
```

`test/ir/sem/s3.c--` 断言上述结果。

**向上转换零开销；向下转换与 `is` 读类描述校验。**

```cpp
Dog d = new Dog();
Animal a = d;      // 向上转换：只换静态类型，不产生指令
Dog back = (Dog)a; // 向下转换：cm_cast_check，失败抛 RuntimeError
if (a is Dog) { }  // 类型测试：cm_is_instance，不匹配得 false
```

对象布局见 [frame-layout.md](frame-layout.md)：word 0 是 `CmClassInfo*`，
用户字段从 word 1 开始。`CmClassInfo` 携带 base 链与 GC 位图，所以转换
只需沿 `base` 比对指针，与 C++ 单继承的 `dynamic_cast` 结构相同。
空引用在向下转换时保持为空、在 `is` 时为 false。回归用例
`test/classes_downcast.c--`、`test/e2e/type_cast.c--`、
`test/e2e/type_cast_bad.c--`。

向上/向下以外的组合（两个无关的类）在语义分析期直接拒绝。

**静态字段在任何语境下都是全局变量。** 静态方法里裸写 `total = total + 1`
曾经被当成实例字段、报「this 只能用在实例方法中」。现在按全局访问处理；
静态字段也可以出现在实例字段初始化器里。回归用例 `test/ir/sem/v_static.c--`。

## 对象构造的顺序

`new T(...)` 与构造函数的执行顺序（[native-backend.md](native-backend.md) 的规定）：

```text
基类实参求值 → 基类构造（或基类的字段初始化） → 本类字段初始化 → 构造函数体
```

`irgen` 用 `cm$%init$<类>` 函数承载「字段初始化」这一环，它自己先处理基类：

| 情况 | 行为 |
| --- | --- |
| 类没有构造函数、也没有字段初始化器 | 不生成初始化函数 |
| 类没有构造函数、有字段初始化器 | `new` 后直接调 `cm$%init$<类>` |
| 类没有构造函数、基类有无参构造 | 初始化函数里先调基类构造，再写本类字段 |
| 类有构造函数 | 构造函数在函数体之前补「基类链 + 本类字段」 |

**必须走函数调用而不是就地内联**：字段初始化器里的裸字段名（`int b = a + 10`）
要解析成 `this->a`，只有初始化函数自己才有正确的 `this` 槽。在调用方上下文里
内联会因为拿不到 `this` 而报「this 只能用在实例方法中」。

同一类只生成一次；生成时如果再次遇到同一个类（循环继承）会直接跳过，避免递归。

**这三个缺陷曾经同时存在，而且都是静默错误结果**（不是崩溃、不是报错）：

| 缺陷 | 表现 |
| --- | --- |
| 字段初始化器从不执行 | 带 `public int a = 7;` 的字段读到 0 |
| 隐式基类构造从不调用 | `class Child : Base {}` 时 `Base()` 里的赋值丢失 |
| 被导入模块的对象全局变量不初始化 | 全局 `Singleton singleton = new Singleton()` 永远是 null，运行时才 panic |

第三条的根因是 `initGlobal` 只认 string/bool/float/integer/array，对象类型落到最后
的 `throw`，而 `throw` 只在入口模块生效——导入模块里就既不初始化也不诊断。
现在对象类型与数组同样排进 `cminus.global_init`。

回归用例：`test/ir/sem/v_fieldinit.c--` 覆盖字段初始化器依赖其他字段、依赖函数调用、
依赖全局变量、构造函数叠加字段初始化、三层继承、隐式基类构造；
`test/e2e/import_modules.c--` 覆盖跨模块对象全局变量。

## 编译器健壮性

`test/ir/check_robustness.py`（ctest 用例 `ir_robustness`）做两件事：

**1. 畸形输入不崩。** 对合法程序做随机插入/删除/截断，再加一批纯随机字符流。
编译器必须以非零状态**正常退出并给出诊断**，不能崩溃（退出码 <0 或 ≥128）、
不能触发断言、不能卡死。对任何输入崩溃都是缺陷——用户的代码有错是常态。

**2. 全量 IR 合法性。** 扫描 `test/**/*.c--` 里所有应当编译成功的源码（跳过
`_err_` 用例、`/fail/`、模块片段），编成 `.ll` 后全部过 clang 的
parser + verifier。这比逐个用例跑更全面。

当前基线：变异 120 轮 + 142 份源码编出 IR，零失败。

已知的深度上限（都会给出明确诊断，不是崩溃）：

| 输入 | 行为 |
| --- | --- |
| 括号嵌套超过 1000 层 | `嵌套层数超过上限 1000（解析期），请拆分代码` |
| 表达式链过长 | `表达式嵌套过深，请拆分成多条语句` |

## 数组字面量初始化的指令数

`allocArray` 原先固定写 `length = 0`，`makeArray` 再覆盖成 `n`；并且把 `data`
指针存进对象后又立刻读回来。两处都已消除：

- `length` 按调用方给的初值写一次（新增 `length` 参数）；
- 需要 `data` 的调用方通过 `outData` 直接拿到缓冲指针，不再存进对象再读。

每条带字面量的数组声明省 4 条 IR 指令（`global_array` 的
`cminus.global_init` 91 → 83）。数组**元素读写**仍然每次重新读 `data`，
因为 `a[] = v` 的扩容会换缓冲，必须每次重新取——这部分归运行时，不改。

## 与 clang 的质量对照

`test/ir/compare/<name>.c--` 与同名 `.c` 是同一程序的两份写法。
`test/ir/compare_ll.py`（ctest 用例 `ir_clang_compare`）对每一对执行：

1. C-- 生成 `.ll`，clang `-O0 -disable-O0-optnone -emit-llvm` 生成另一份 `.ll`；
2. 两边都过 clang 的 parser + verifier；
3. 统计 IR 指令数、`alloca`/`load`/`store` 与运行时辅助调用（`cm_*`）；
4. 两边 IR 各自 `clang -O0`、`clang -O2` 汇编，逐函数比较机器指令条数；
5. 双方链接运行，比较退出码。

对照时会把 clang `-O0` IR 里的 `noinline` 去掉，否则 `-O2` 内联程度不同，数字没有可比性。
**机器指令条数只作参考**：它同时受内联、向量化、常量折叠影响。例如
`test/ir/compare/loop_sum` 里我们的循环被 LLVM 内联并 8 路向量化，条数反而比
clang 自己的 IR 多，但执行次数少得多。真正的硬性判据只有两条：IR 合法、退出码一致。

clang 能把输入全是常量的程序整体折叠成一条 `return`（如 `arith`、`array_sum`），
这时比的是「常量 vs 真实代码」，没有意义。脚本对 clang `-O2` 产物 ≤6 条指令的
用例标 `[clang 已常量折叠]`，这些比值不应作为后端质量指标。

`array_sum` 还暴露出一个已修复的前端 IR 冗余：数组字面量初始化曾经每个元素都
重新 `getelementptr` + `load` 一次数组对象的 `data` 指针。`data` 在整段字面量
初始化期间不变（只写元素缓冲，不 append、不扩容，且元素表达式无法引用尚未绑定
变量的新数组），现已提到循环外取一次。该用例 IR 指令数 143→129、`-O0` 汇编
138→132、`-O2` 汇编 63→52。数组元素读写的 `data` 重载保持不变，因为 `a[]=v`
的扩容会换缓冲，必须每次重新取。

## 空引用检查去重

语言要求解引用空引用抛 `RuntimeError`，`irgen` 因此在每次数组/对象访问前插一条
`icmp ne ptr ..., null` 加分支。同一个变量在一段代码里被访问多次时，这些检查是
重复的。

`irgen` 现在按**变量栈槽**去重（不是按载入的指针值：每次读变量都是一条新的
`load`，按值去重不成立）：

| 事件 | 效果 |
| --- | --- |
| 同一槽在一条路径上已查过 | 跳过后续检查 |
| 写入该槽（`storeValue`） | 清除该槽的记录 |
| 进入新的用户基本块（`start`） | 清除全部记录 |
| 判空自身产生的 `nn` 块 | 不算新路径，记录保留 |

失效规则是「宁可多查」：漏查会让本该 panic 的程序静默读到空指针内存，多查只是
一条分支。规则由 `test/ir/check_null_dedup.py`（ctest 用例 `ir_null_dedup`）
固定：连续三次访问只查一次、赋值后重查、循环内检查落在循环体内（静态一条、
每轮执行）、两个不同变量各查一次。

效果：`object_basic` 的 `Vec.dot` 从 3 条重复检查降到 1 条，对象用例 IR 指令数
约降 8%（`object_basic` 196→181），`-O2` 方法体与 clang 的差距从
「多 3 条分支」缩到「多 1 条判空分支」——那条是语言语义要求的，clang 的 C 版本
没有空引用概念，因此不应期待与它完全一致。

## 对象用例与 clang 的可比性

对照里的对象用例（`object_*`）在 C 侧用栈上结构体，C-- 侧是 GC 堆对象
（`cm_alloc` + 写屏障语义）。这带来两点系统性差异，**不是后端缺陷**：

- `main` 里无法被常量折叠：clang 能把整个程序算成一个 `ret` 常数，我们的
  分配是外部调用；
- 对象访问多一条判空分支。

因此脚本额外报告 `bodyO0`（去掉 `main` 后同名函数的指令数与比值）。方法体的
这个数字才反映指令选择质量。实测对象方法体在 `-O0` 为 0.74–1.42x，`-O2`
下的热点路径与 clang 逐条一致，只多一条 `testq`/`je`。

```sh
# 只看报告
python3 test/ir/compare_ll.py --compiler build/c-- --clang clang \
    --suite test/ir/compare --stubs test/ir/sem/runtime_stubs.c --verbose

# 想让 -O2 指令数也受约束（例如回归防线设为 2 倍）
python3 test/ir/compare_ll.py ... --strict-ratio 2.0
```

## 随机程序差分

固定用例只能覆盖我们想到的写法。`test/ir/run_fuzz.py`（ctest 用例
`ir_fuzz_differential`）随机生成程序，同一份源码分别交给 C-- 和 clang，
比较退出码。

生成器的约束都是为了「差分结果必须确定」：

| 约束 | 原因 |
| --- | --- |
| 算术只用 `uint` | 回绕有定义，两边一致 |
| 除数是非零常量 | 除零两边定义不同甚至 UB |
| 移位量 0..12，字面量 < 64 | C-- 按 C 规则在有符号 int32 里折叠常量表达式，大常量左移/相乘会命中正确的溢出错误 |
| 循环次数是常量且 ≤ 6 | 保证两边都在超时内结束 |
| 循环计数器只读 | 否则随机语句会把计数器改回去，生成真正不会结束的循环 |
| 移位只作用在字面量或变量上 | 减法结果可能为负，`负数 << n` 是语言错误 |
| 块内临时变量不加入累加 | 离开块就失效，累加会引用未声明变量 |
| 每个类只按自己可见的字段读写 | 生成 `基类实例.派生类字段` 会被语言正确拒绝，不是编译器的缺陷 |
| `--features objects,arrays` 时加类与数组 | 覆盖字段/方法/数组读写；C 版本机械翻译成结构体+函数与 `{}` 初始化 |

随机生成器里的类层次刻意覆盖那三类「值算错但不报错」的缺陷：

```text
Base      字段初始化器 + 无参构造
Mid       继承 Base，显式 : Base()，额外字段初始化器，自己的构造函数
Leaf      继承 Mid，显式 : Mid(seed)
Implicit  继承 Base，不声明构造函数  ← 隐式基类构造这条路径
```

对应的 C 参照必须把「字段初始化」与「构造函数体」拆成两个函数，因为 C-- 的
语义是**每层字段初始化器只执行一次**，而构造函数按继承链各执行一次：

```text
new Mid(seed) == 基类字段初始化 -> 基类构造 -> 本类字段初始化 -> 本类构造
```
| 输出 `return (expr) % 256` | 退出码 0..255 可直接比较 |

种子固定（默认 20261210），失败可复现；`--seed` 换一批，`--count` 调规模。
C 版本由同一份源码机械转换（`uint` → `unsigned int`、`case N {` → `case N: {`、
`new Cell(x)` → `Cell_ctor(&c, x)`），保证两边是同一程序。

两个 ctest 用例：

| 用例 | 覆盖 |
| --- | --- |
| `ir_fuzz_differential` | 标量、控制流、switch、循环（80 个程序） |
| `ir_fuzz_objects` | 类层次（字段初始化器 + 构造函数 + 继承 + 隐式基类构造）、数组读写（40 个程序） |
| `ir_fuzz_float` | 浮点四则与比较（40 个程序） |
| `ir_fuzz_string` | 拼接、长度、切片、相等（40 个程序，以 Python 为参照） |

**浮点**（`run_fuzz_float.py`）只使用二进制可精确表示的十进制值（0.5、1.25、
2.75 … 与小整数），最后乘整数倍再截断成 `int` 比较。二进制浮点的结合顺序与
扩展精度会让"近似相等"的值出现末位差异，那样测出来的是假阳性，所以这里刻意
把值域限制在运算必须逐位一致的范围。

**字符串**（`run_fuzz_string.py`）无法机械翻译成等值的 C 程序（C-- 的 string
是带长度的值类型，拼接/切片/比较都走运行时），所以参照物换成 Python 的 `str`：
把拼接、`.length`、`s[lo:hi]`、`==` 的结果逐行打印，与 Python 逐行比对。失败时
能看到具体哪一行、哪种行为不一致，而不是只有一个退出码。

两个易错点（都踩过）：

- 空字符串会打印成空行，比较输出时不能 `rstrip` 掉尾部换行，否则末尾空行整体消失；
- 切片期望值要连同一同打印的后缀（`"|end"`）一起算，否则空切片结果会被判错。

## 导入模块里生成不了的函数

被导入模块的函数如果用到 `atomic` 等 irgen 还不能降级的构造，只生成声明
（没有函数体）。`go`、`await`、单次 `await`、并发清单、`throw`/`try`/`defer`、
多维数组与切片赋值现在都会正常降级。只留声明的函数一旦被调用，原先会在链接期
变成「未定义符号」，用户编译成功后才看到一个链接器错误。

现在 `irgen` 记录这些「只有声明」的函数，在**调用点**直接报错：

```text
main5.c--:3:20: 错误: 被调函数 risky 无法生成代码: atomic（暂不支持并发）
```

不被调用时仍然不报错——导入模块里与本程序无关的代码不应阻断编译。

## 尚未实现

以下都能在不改动现有形状的前提下增量加入：

| 项 | 说明 |
| --- | --- |
| `invoke` / `landingpad` | 异常。⚠️ 这是唯一不做就会返工的形状：不能先做隐式 pending 再改 |
| 帧位图元数据（`!gc.frames`） | 用模块级 metadata 承载函数级静态位图 |
| 优化 pass | 后端重写时再做 |
