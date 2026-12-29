# C-- 设计与实现

面向**编译器 / 运行时实现**讨论：描述仓库里**当前代码**实际在做什么。语言怎么写见 [语言使用指南](language/README.md)。分篇细则见 [impl/](impl/README.md)。

数值与入口以源码为准；文档与代码冲突时改文档。补充阅读：`src/runtime/README.md`（演进笔记，以后半与代码一致的部分为准）。

## 目录

| 章节 | 内容 |
| --- | --- |
| [端到端概览](#overview) | 管线、目录职责、产物范围 |
| [前端](#frontend) | 词法、AST、语义 |
| [中间表示](#ir) | 自研 IR、地址空间 |
| [后端](#backend) | DAG → 机器码 → Mach-O / 链接 |
| [运行时 C ABI](#runtime-abi) | `cm_*`、帧、描述符 |
| [复合值表示](#values) | 对象 / 数组 / 字符串 / `var` |
| [垃圾回收](#gc) | 精确非移动标记清扫 |
| [调度器](#scheduler) | G/M/P、时间片、取消 |
| [语言栈](#stack) | 可增长 / 可搬迁栈 |
| [异常模型](#exceptions) | 软异常 vs `__eh_frame` |
| [IO 与事件轮询](#io-runtime) | kqueue / epoll / WSAPoll |

```
源码 .c--
  → lexer / parse / sem          (src/lexer, src/parse)
  → irgen → IR                   (src/irgen, src/ir)
  → SelectionDAG → MachineInstr  (src/backend)
  → X86 / AArch64 ISel → MC → Mach-O / ELF / COFF
  → 链接 libcminus_rt.a
  → 运行时 Heap + Scheduler + Stack + IO
```


---

<a id="overview"></a>

## 端到端概览

### 进程入口

`src/main.cpp` 的 `runMain`：

1. `c-- build …` → `build::runBuild`（`src/build/Project.cpp`）按 `config.json` 解析目标、依赖快照、对象缓存，再回调编译入口。
2. 直接编译 `c-- file.c-- -o out` → `Helper::parseArguments` → 词法/语法/语义 → `backend::compile`。

`CompileSession`（`parse/CompileSession.h`）是进程级会话；`Helper::reset()` 在多目标 `build` 之间清状态。单次编译单元最多 **255** 个源文件（文件号 1 字节）。嵌套上限：解析约 **1000**，语义表达式深度约 **2000**。

### 编译管线（文件锚点）

```
Helper::drive / semanticAnalysis
  → irgen::generateModule          Generator.cpp
  → X86CallLowering::checkNativeABI
  → 每个函数 CodeGenPassPipeline::run
       SelectionDAGBuilder
       IRTranslator::translate       DAG → MachineInstr，phi → 边拷贝
       PassManager:
         1. X86CallLowering          SysV 实参/返回位、clobber
         2. X86TwoAddressLowering
         3. AllocaAddressFold        栈地址不跨指令（支撑搬迁栈）
         4. RegAllocGreedy           内含 LiveIntervals / LoopInfo
         5. CheckMachineOperands
         6. X86FrameLowering         帧偏移、序言/尾声、GC 位图、eh 寄存器
         7. CheckMachineOperands
         8. BlockLayout
  → X86InstrSelect::select → MCFunction
  → MCObjectBuilder → MachOWriter    (.o)
  → Linker::link + libcminus_rt.a    (可执行文件)
```

环境变量 `CM_CODEGEN_DUMP=1` 时，每个 machine pass 后打印机器 IR（见 `CodeGenPassPipeline.cpp`）。

### 目录职责

| 路径 | 职责 |
| --- | --- |
| `src/lexer` | UTF-8 词法、关键字、Unicode 标识符 |
| `src/parse` | AST、语义（`Sem*.cpp`）、类型、`Helper`、会话 |
| `src/exception` | 诊断与 tip |
| `src/ir` | Module / Function / Instruction / Type |
| `src/irgen` | AST → IR，插入运行时调用 |
| `src/backend` | DAG、机器 IR、X86、MC、链接驱动 |
| `src/build` | 项目配置、锁文件、缓存、多目标编排 |
| `src/runtime` | GC、调度、栈、IO；`cabi/` 为稳定 C ABI |
| `std/` | 标准库 `.c--` |

### 当前原生产物范围（以代码闸门为准）

`backend::supportsNativeOutput`（`Driver.cpp`）：

- x86-64 后端可输出 macOS 的 Mach-O、Linux 的 ELF 和 Windows 的 COFF 目标文件。可执行文件须在对应宿主系统上链接。
- 空目标默认采用宿主系统。x86-64 和 AArch64 都提供机器码生成与目标文件支持；Windows x86-64/ARM64 通过 SuspendThread/上下文注入、AArch64 Linux/macOS 通过 POSIX 信号实现异步抢占（见 [异步抢占](impl/async-preemption.md)）。

### IRGen 与运行时的契约（高层）

每个语言函数入口生成对 `cm_function_enter(frameBytes)` 的调用（叶子小帧可用 `cm_cancel_enter`）。`frameBytes` 在函数体降级后回填：AS2 alloca 合计 + 固定余量。

x86-64 POSIX 与 AArch64 POSIX 默认由监控线程异步抢占，不依赖循环安全点；Windows x86-64/ARM64 默认由挂起线程/上下文注入异步抢占。未接入异步的回落目标在每个循环回边比较 `pollEpoch`，变化才进入 `cm_safepoint`。`--safepoints=poll` 在所有平台对循环代号做比较，`--safepoints=always` 每轮完整检查；`--safepoints=off` 连默认回边 poll 也不插。

任务：`cm_go` / `cm_go_awaited` / `cm_await` 与任务组辅助。异常：`cm_throw`、`cm_catch_match`、`cm_defer_*`（软 pending，见 [异常模型](#exceptions)）。原子区：`cm_atomic_*`。引用写：`cm_store_ref` 等以配合 GC 屏障。

### 运行时聚合

`Runtime.h` 按固定顺序包含：Support → BlockPool → Stack → StackSwitch → HostStack → Heap → Scheduler。语言代码只应依赖 `cabi/runtime_cabi.h` 中的 `cm_*`，不依赖 C++ 类型布局。

### 项目构建

- `config.json` → 目标、依赖；快照在 `.cminus/packages/<name>/<sha256>`；`cminus.lock`。
- `c-- build` 在 macOS、Linux 和 Windows 上可用。
- 深度优化等开关可能参与缓存键，但后端优化“尚未实现”类路径仍可能硬报错——以具体 pass 为准。


---

<a id="frontend"></a>

## 前端：词法、AST、语义

### 词法（`src/lexer`）

- `Token` 紧凑（约 16 字节）；列按 UTF-8 **码点**计。
- 标识符允许 CJK / 希腊等（`Unicode.h`）。
- 关键字在枚举里连续排布，便于范围判断；访问修饰符 `PUBLIC`…`PROTECTED` 同样连续。
- `module` 是关键字，但解析器**没有**模块声明语法；模块边界由文件路径 + `import` 决定。
- `when` 是关键字。条件编译在解析期按当前 `--platform`、`--arch` 和 `--feature` 选中分支：各分支都做语法检查，只有选中分支登记符号并加载 `import`。
- 双引号字符串不插值。反引号字符串把 `${表达式}` 拆成文本片段和普通记号；解析器再把它收成与 `~` 相同的拼接。
- 调用可以写 `name: expr`。解析器保留源码顺序和名字；语义分析把名字绑到形参槽。代码生成按源码顺序求值，再按形参顺序传入。
- 函数声明、调用、构造和数组字面量允许尾随逗号。连续逗号和空的逗号列表仍拒绝。

### AST（`parse/ExprNode.h`）

设计目标是小节点、池分配：

- `Node` / `ExprNode` 带 tag；语义结果挂在 `semPtr`。
- 覆盖类、`go` / `await` / `await {}`、`atomic`、try/catch/defer、switch、数组、`var`、对象字面量等。
- Lambda `(params) => expr` / `(params) => { ... }` 收成嵌套函数。函数类型写作 `(T, U) => R`，签名驻留在旁表里，因为 `Type` 本身仍是 16 字节。

解析入口：`Parser.cpp`。内建符号在 `registerBuiltins` 注入（`print`/`println`、异常类等）。

### 语义阶段（`Sem*.cpp`）

大致顺序：

1. 准备内建 `Exception` 继承体系。
2. 按包 / 文件做顶层 `semanticAnalysis`（声明、表达式、语句、任务）。
3. 汇总 `errorCount`；有错则不以成功状态进入后端。

| 文件 | 关注点 |
| --- | --- |
| `SemDecl.cpp` | 声明、类成员、可见性、构造 |
| `SemExpr.cpp` | 表达式类型、转换、`is`、UFCS、调用 |
| `SemStmt.cpp` | 控制流、defer、作用域 |
| `SemTask.cpp` | `go` / `await` / 清单 / `atomic` |
| `SemCheck.cpp` | 可达性、分支终止、除零等规则检查 |
| `Type.cpp` | 类型表示、字面量定型、数组/函数类型 |

#### UFCS

`recv.f(args)`：先按方法查找；失败则尝试自由函数 `f(recv, args)`。标准库文本编解码依赖此机制。

#### 任务语义要点（实现侧）

- 清单 AST 只接受 `GoStatement` 与简单接收赋值；语义拒绝字段接收、重复接收、清单内读接收变量等。
- `go`/`await` 参数个数上限 32（含 receiver）在语义层强制。
- `atomic` 目标解析为可写路径；块内禁调用 / `new` / 嵌套 / 异步 / defer。

#### switch

分支必须显式终止；常量 / 范围 / Unicode 集合在编译期做**不重叠**检查。Unicode 数据版本与集合名见语言文档；实现挂在解析/语义与 `parse/unicode/`。

### 诊断

`exception/Diagnostic.cpp` + tips。部分“模块成员缺失”可能呈现为看似无关的未声明名——属于已知诊断质量问题，不是语义允许未定义引用。

### 与 irgen 的交接

语义成功后 AST 上的类型与绑定已填好；`irgen::Generator` 遍历函数体，按语言规则插入运行时调用与地址空间限定的 alloca（见 [中间表示](#ir)）。


---

<a id="ir"></a>

## 中间表示（IR）

位置：`src/ir`。形态接近 LLVM IR 的子集，但是**自研**，不链接 LLVM 库。

### 模块结构

- `Module`：函数、全局、类型聚合。
- `Function` / `BasicBlock` / `Instruction` / `GlobalVariable`。
- `verifyModule`、文本打印：在非原生产物或调试路径仍可用。

### 类型（`Type.h`）

`TypeKind`：`Void`、`Int`、`Float`、`Ptr`（含地址空间）、`Array`、`Struct`、`Function`、`Var`。

`Var` 在 IR 层表现为两个 `i64` 的聚合（与 ABI `CmVar { tag, payload }` 一致）。

`DataLayout::x86_64()` / `aarch64()` 都有定义；当前原生后端只走 x86_64 布局。

#### 地址空间（irgen 约定）

| AS | 含义 |
| --- | --- |
| 0 | 默认 / 原生边界 |
| 1 | GC 堆对象指针 |
| 2 | 语言栈上的 alloca |

跨越 C ABI 边界时插入 `AddrSpaceCast`（或等价位转换），避免把语言栈指针当成堆根乱登记。

### 指令集（`Instruction.h`）

扁平 `Opcode` + 属性查询，不为每条指令建 C++ 子类：

- 终结：`Ret`、`Br`、`CondBr`、`Switch`、`Unreachable`
- 整数：`Add`…`Xor`（含 div/rem/shift）
- 浮点：`FAdd`…`FDiv`、`FNeg`
- 比较：`ICmp` / `FCmp` + 谓词枚举（命名对齐 LLVM）
- 内存：`Alloca`、`Load`、`Store`、`GetElementPtr`
- 转换：trunc/ext、FP 转换、`PtrToInt`/`IntToPtr`/`BitCast`/`AddrSpaceCast`
- 其他：`Phi`、`Select`、`Call`、`Freeze`、`ExtractValue`、`InsertValue`

`InstFlags`：`nsw` / `nuw` / `exact` / `inbounds`。有符号溢出在语言里按未定义处理，故有符号算术可带 `nsw`；无符号取模有定义，不带 `nuw`。

### Irgen 插入的运行时形状

`Generator.cpp` 典型模式：

1. 函数入口 `call cm_function_enter(i64)`，常量参数后填。
2. 需要 GC 根的引用槽通过帧推入 / `cm_store_ref` 等路径暴露。
3. 循环头 `cm_safepoint()`（当前实现见源码，勿与旧“默认不插”文档混读）。
4. `go`/`await`/`throw`/`defer`/`atomic` 全部降为对 `cm_*` 的 `Call`。
5. 类方法调用：加载对象的类描述符，按槽位做间接调用（语言层无 `virtual` 关键字，IR 层仍是显式间接 call）。
6. Lambda 降成带闭包参数的函数。闭包对象第 0 字是函数指针，后面是捕获的 `this` 和捕获单元指针。被捕获的局部/形参改放到堆单元里，按引用共享。调用函数值时先取第 0 字，再把闭包本身作为第一个实参。

帧大小估计：AS2 alloca 字节和 + 余量（约 1KiB 量级常量，以 Generator 为准），**不是** LLVM stackmap 体系。

### 实现约束

讨论 IR 变更时优先：

- 是否保持地址空间纪律（栈指针不逃逸跨调用）。
- 是否在所有语言可挂起点保持异常 pending 检查约定。
- `verifyModule` 与后端 `CheckMachineOperands` 是否仍能抓住非法形态。


---

<a id="backend"></a>

## 后端：DAG、机器 IR、MC、链接

### 总流程

入口 `backend::compile`（`Driver.cpp`）。原生产物闸门见 [端到端概览](#overview)。

每个函数：

1. **SelectionDAGBuilder**（`SelectionDAG/`）：IR → DAG。
2. **IRTranslator**：DAG → `MachineInstr`；phi 拆成前驱边上的拷贝。
3. **Pass 管线**（`CodeGenPassPipeline.cpp`），顺序固定：
   - `X86CallLowering`：在寄存器分配**之前**固定 SysV 实参/返回位置与调用破坏集。
   - `X86TwoAddressLowering`：`Add`/`Sub`/`Mul` 变成双地址 + 必要时 `Copy`。
   - `AllocaAddressFold`：见 [语言栈](#stack)——栈地址存活不超过一条指令。
   - `RegAllocGreedy`：贪心分配；内部建 `LiveIntervals`，可用 `LoopInfo` 加权。
   - `CheckMachineOperands`（分配后）。
   - `X86FrameLowering`：确定帧偏移；写序言/尾声；生成 GC 帧位图符号；记录 eh 需保存的寄存器。
   - 再检查操作数。
   - `BlockLayout`：基本块落序，利于 fallthrough。
4. **X86InstrSelect** → `MCFunction`。
5. **MCObjectBuilder** + **MachOWriter** → `.o`。
6. **Linker**：宿主上调系统链接器，链上 `libcminus_rt.a`。

### x86-64 ABI（语言侧）

`X86CallLowering` / `MachineRegisterInfo` ABI 表：

- SysV：6 个整型/指针参数寄存器 + 8 个 XMM；其余走栈。
- 小型聚合可走 `rax`+`rdx`。
- 帧：经典 `rbp` 帧；被调用者保存 `rbx,r12–r15`。
- 大帧可插入 `STACK_PROBE`（`MCOpcode`）。

与运行时的所有交互必须符合 `runtime_cabi.h` 的 C 调用约定。

### GC 与帧元数据

`X86FrameLowering` 为含堆引用的帧生成静态位图（`cm$fb$` / `cm$fv$`），并汇总进 `cm$gc$frames`。序言把根槽清零，不调用 `cm_frame_push`。标记时按返回地址查表，帧底是帧指针减去帧大小。位图语义见 [运行时 C ABI](#runtime-abi)。

### `__eh_frame`

Mach-O 里写入 DWARF CFI（`MCObject.cpp`，`setEhFrameSavedRegs`），描述固定 rbp 帧，方便原生工具栈展开。**语言异常不走 personality / DWARF landing pad**；见 [异常模型](#exceptions)。

### 对象文件与链接

| 组件 | 状态 |
| --- | --- |
| `MachOWriter` | x86_64 Mach-O |
| ELF / PE writer | 无 |
| macOS `Linker` | `xcrun ld` 路径 |
| Linux `cc` 链接 | 代码中有路径，受原生产物闸门约束 |
| Windows | 对象/链接路径不完整 |

全局数据经 `serializeGlobalData` 进 `__const` / `__data` 及重定位。

### 优化档位

`optimize.md` 的历史目标（默认 vs 深度优化）与当前实现之间仍有差距：部分开关进缓存哈希，但“深度优化管线”可能未接满。寄存器分配是已落地的核心；更多 IR 级优化按 `backend/Passes` 与 Driver 选项逐项核对。

### 调试辅助

- `CM_CODEGEN_DUMP=1`：每 pass 后 dump 机器 IR。
- 源码级调试信息生成仍弱 / 未提供完整 DWARF 行号与变量——见 `document/guides/debugging.md`。

### 扩展后端时要注意

1. 新架构必须实现与 `AllocaAddressFold` 等价的“栈地址不逃逸”约束，否则 [语言栈](#stack) 的搬迁模型失效。
2. 帧位图的字序必须与 `cm$gc$frames` 一致：第 i 位是帧指针减去帧大小之后的第 i 个字。
3. 先接通对象格式 + 链接 + cabi，再谈语言测试全绿。


---

<a id="runtime-abi"></a>

## 运行时 C ABI

权威头文件：`src/runtime/cabi/runtime_cabi.h`。生成代码**只能**调用这里声明的 `cm_*`，不能依赖 `Runtime.h` 里的 C++ 类型。

### 描述符

```c
typedef struct CmTypeDesc {
    uint32_t nbits;
    uint32_t reserved;
    const uint8_t* bits;   // 第 i 位表示起始地址后第 i 个机器字是否为引用；字节内小端
} CmTypeDesc;

typedef struct CmClassInfo {
    CmTypeDesc layout;     // word0（类信息指针）位为 0
    const struct CmClassInfo* base;
    uint32_t id;
    uint32_t reserved;
    const char* name;
} CmClassInfo;
```

对象头 word0 指向 `CmClassInfo`。方法分派表由编译器按类层次生成（与 `Generator` 的 virtualImpls / 间接 call 配合）；具体槽布局以 irgen/后端为准。

`CmSrcLoc` 用于恐慌与异常诊断（文件、行列、可选函数名）。

### 字符串与 var

```c
typedef struct CmStr { const uint8_t* data; int64_t length; } CmStr;
typedef struct CmVar { uint64_t tag; uint64_t payload; } CmVar;
```

`CmVar` tag 枚举：`CM_VAR_NULL`…`CM_VAR_STRING` / `CM_VAR_OBJECT` / `CM_VAR_ARRAY` 等。tag 的低 8 位是 Kind，表示位在 meta 高位：堆字符串/对象/数组使用 `Representation::Reference`（2），短字符串使用 `ShortString`（1）；短数据可内联在 payload，引用类型走指针。相关 API：`cm_var_load` / `cm_var_store` / `cm_var_box_string` / `cm_dyn_*`。

### 生命周期入口

- `cm_rt_run(entry)`：建堆与调度器，在语言栈跑 `entry`，返回退出码；未捕获异常时打印并返回非 0。
- `cm_main`：编译器生成的语言入口；运行时库的 `main` 调它。
- `cm_exit`：冲洗后立刻结束进程。

历史兼容：`cm_rt_run_with_async_sites` 等异步抢占站点参数仍保留在签名里。x86-64 POSIX/Windows x86-64、AArch64 POSIX 和 Windows ARM64 的 `CM_ASYNC_PREEMPT=1`；POSIX 由信号落地区、Windows 由 SuspendThread/上下文注入实现抢占。未接入异步的目标为 0，站点参数为空操作。

### 栈与帧

| 符号 | 作用 |
| --- | --- |
| `cm_stack_check` / `cm_function_enter` | 序言：保证 `frameBytes`；可扩窗或搬迁。汇编跳板传入调用处 sp/fp |
| `cm_cancel_enter` | 叶子小帧：取消观察，不做栈检查 |
| `cm_stack_grow` | 兼容形状；搬迁不再依赖传入的旧 bit 图做指针平移 |
| `cm_frame_push` / `cm_frame_push_values` | 手动公布一帧。生成代码不调用 |
| `cm_frame_pop` | 摘掉手动公布的帧 |

搬迁只修 RBP 链的假设见 [语言栈](#stack)。

### 分配与引用

- `cm_alloc*` 系列按类型描述符分配清零对象。
- `cm_store_ref` / `cm_load_ref`：带屏障语义的引用读写。
- 数组有专门的长度/容量/扩容与元素访问入口（见 cabi 后半与 irgen）。

### 任务 / 异常 / 原子 / IO

分组前缀（完整列表以头文件为准）：

- 任务：`cm_go`、`cm_go_awaited`、`cm_await`、任务组与取消相关
- 异常：`cm_throw`、`cm_exc_pending`、`cm_catch_match`、`cm_defer_*`
- 原子：`cm_atomic_*`、`cm_shared_*`
- IO/网络/时间：`cm_io_*`、`cm_net_*`、`cm_time_*` / sleep
- GC：`cm_gc_collect`、统计
- 安全点：`cm_safepoint`

### 致命错误种类

`cm_panic` 的 kind 枚举包括越界、除零（语言除零语义与 panic 路径要分清：语义层可规定结果为 0，panic kind 仍保留）、空引用、溢出、坏转换、`var` 类型断言失败、非法 wchar 等。

### 讨论约定

改 ABI 必须同步：头文件、运行时实现、irgen 调用点、后端帧 lowering、以及本目录文档。优先保持二进制形状稳定；新增用新符号，避免偷偷改旧符号参数含义。


---

<a id="values"></a>

## 复合值表示

本节汇总对象、数组、字符串、`var` 在实现上的关键约束，便于前后端与运行时对齐。用户写法见语言指南。

### 对象

- 引用语义；变量存指针。  
- word0 → `CmClassInfo`；其后字段按布局；引用字段进类型位图。  
- 构造：清零 → 基类构造 → 字段初始化 → 构造体。  
- 方法覆写：编译期建分派信息，调用间接跳转；源码无 `virtual` 关键字。  
- 向下转换：查 class id / 继承链；失败 → 运行时错误（可表现为 `RuntimeError`）。  
- `null`：独立空引用；字段访问前检查。

### 数组

- 堆上数组对象：元素存储、`length`、`capacity`、`identity`。`T a[N]` 定长，长度不可变；`T a[]` 可扩容（触发分配与屏障）。  
- 用户变量持有数组引用。  
- **用法上优先定长**：长度编译期已知、不追加且不逃逸时，优化可将元素进帧/rodata，避免堆分配与扩容拷贝（见 [array.md](impl/array.md)、[frame-layout.md](impl/frame-layout.md)）。  
- 可增长数组可追加 `a[] = x`；定长数组和切片禁止追加。`dup`、`~` 拼接得到可增长的新数组。
- 定长数组下标读和写都与 C 一样直接访问元素。可增长数组和切片的下标读直接取 `data`；它们的越界写是运行时错误。  
- `atomic(arr)` 隔离整表（元素、长度、容量、扩容），不是单个下标。

### 字符串

- ABI：`CmStr { data, length }`（字节长度）；语言层另有标量长度（码点）。  
- 不可变；拼接产生新串，切片共享只读缓冲。
- 内容比较 `==`。  
- 与 GC：若 data 指向堆缓冲，则按引用/描述符扫描；短串策略以实现为准。

### var

- 固定 **16 字节**：`{ tag, payload }`。  
- 标量内联；字符串/对象/数组用 tag 区分并持堆引用。  
- 数组元素内联 `CmVar`，避免“每个 int 一个盒”。  
- 动态对象：`cm_dyn_new` / `set` / `get` / `remove` / `keys`。  
- 严格 `(T)v` 与 `is` 都看 tag；失败路径 `CM_ERR_VAR_TYPE`。  
- 并发：语言 `atomic` 保护槽位；不是 CPU 的 16 字节原子指令保证。

### 地址空间提醒

堆对象指针走 AS1；栈上临时走 AS2。把数组/对象引用存进栈槽时，帧位图必须标成引用，否则 GC 漏根。详见 [gc.md](impl/gc.md)。

### atomic 目标身份

- 对象/数组：按指针身份。  
- 标量：按存储地址。  
- 对象隔离不递归到子引用。  
运行时 `Atomic.h` 负责去重、全有或全无准入、冲突排队；编译器负责目标解析与块内限制。若 README 提到“插桩未完成”，以 `SemTask` + irgen 是否生成 `cm_atomic_*` / 共享访问检查为准做 code review。


---

<a id="gc"></a>

## 垃圾回收

实现：`src/runtime/Heap.h`（及 TLS/辅助）。用户 API：`@std.gc`。

### 模型摘要

- **精确**：只把位图标出的槽当指针，不把整数当指针猜。
- **非移动**：堆对象地址稳定；语言栈可以搬迁，堆不行。
- **非分代**：两色标记 + 清扫。
- **协作收尾**：没有“停掉所有 mutator”的全局 STW；标记结束条件是工作栈空 **且** 所有存活任务的栈根都在当前 epoch 扫过。

相位：`Phase { Idle, Mark, Sweep }`。

### 分配

- 小对象：约 10 个 size class（8…4096），span + 空闲链表。
- 大对象单独路径。
- 页表支持**内部指针**找到所属对象。
- 每 P 有 `AllocCache`（批量约 32），减少堆锁。
- 分配清零。标记期间新对象直接视为存活，并协助做一小段标记/清扫工作。

环境变量：

- `CMINUS_GC_GROWTH`：堆增长百分比，默认 100。
- `CMINUS_GC_BUDGET`：软预算，触达触发回收，不单靠它让分配失败。

### 根

1. **稳定原生存储**上的 `Heap::Root`（语言栈地址登记会被拒绝）。
2. 已发布的 `StackFrame` 链 + `StackMap` 位图（`StackScanner`）。
3. `valueRoots_` 等运行时附加根（如 var 注册）。

`allocateInto` 把新对象写入已登记根槽，避免 allocate 与 store 之间的窗口。

### 写屏障与 P 缓冲

引用写入必须走 `store`/`cm_store_ref` 路径。标记期记录旧值与新值（shade）。每个 P 有带锁的屏障缓冲区：共享执行租约下可先缓冲，满了再批量进堆；未绑定 P 的线程走堆锁路径。`attach`/`detach` 与调度器生命周期绑定。

空闲态 `load` 一次原子读；空闲态 `store` 用较强顺序（实现里对每线程标志 `seq_cst` 交换再发布指针），以便回收侧观察到并发写。

### 协作与执行租约

语言任务共享 `ExecutionGate` **读租约**，可并行。堆运行时边界与需要独占的操作升级为独占租约（升级前暂交还读租约）。

自动 GC：

- 开始标记时只等待“已武装且正在写引用”的 mutator 完成，不要求全停在 safepoint。
- 运行中的任务在 `cm_function_enter` 的慢路径 `cooperateGcAtCall`，顺着自己的栈给根着色并倒空线程屏障。慢路径按调用预算触发；取消和独占门闩通过 `pollEpoch` 立刻触发。
- 挂起任务由调度器在排除恢复之后，从挂起时的帧指针往上扫。
- `tryFinishMark`：工作空且每任务帧 epoch 对齐后才 `enterSweep`。
- 显式 `gcCollect()`：推进固定预算；预算不够或帧未齐则保留轮次，下次继续——不是经典 STW collect。

并行标记：宽扇出时可多线程；纯链状结构仍单线程推进。并行标记时分配需等待，避免页映射并发修改。

### 清扫

分批清扫；空 span 解除映射。协助量可按访问槽位计。统计经 `stats()` / `cm_runtime_stats` / `@std.gc` 暴露：存活字节、目标堆大小、扫描量、屏障与协助等。

### 与编译器的接口要点

- 帧位图必须精确；漏根会用悬空对象，多根只会保守。
- 栈上不要登记 `Heap::Root`；用 frame push。
- 写引用必须经屏障 API。
- AS1 堆指针与 AS2 栈指针不要混淆。

### 已知压力

大量挂起任务 → 每任务语言栈 + 宿主栈映射，RSS 与 Linux `vm.max_map_count` 成为实际瓶颈。这是调度/栈资源问题，常在 GC 讨论里一起出现。


---

<a id="scheduler"></a>

## 调度器（G/M/P）

实现：`src/runtime/Scheduler.h`、`TaskGroup.h`。语言表面：`go` / `await` / `Canceller`。

### 角色

| 角色 | 含义 |
| --- | --- |
| G（Task） | 协程任务：语言栈、续体、取消与等待状态 |
| M（Machine） | 操作系统工作线程 |
| P（Processor） | 调度资源：本地队列、分配缓存、屏障缓冲、时间片状态 |

M 必须持有 P 才能跑语言任务。`CMINUS_WORKERS` 限制 P 数量（1–256）；默认约等于 CPU 核数。M 上限大约 `max(2n, n+4)`（以实现为准）。

### 队列

每 P：

- 512 槽无锁本地环（所有者写尾，他人 CAS 弹头）
- `runnext` 优先槽
- 无锁 inbox

另有全局队列。空闲 P 从其他 P 偷约一半工作；对方正在跑语言代码时避免抢其 `runnext`。周期节拍（实现里约每 61 次）处理到期休眠并看一眼全局队列。

发现工作的握手：`searchers_` 只计正在找活的 M；发布任务后按规则唤醒休眠 M。每 M 独立条件变量 + 通知令牌，避免广播误伤。

### 控制流：返回值，不是 C++ 异常

调度动作经 `Action` / `ResumeStatus` 返回：`Done`、`Ready`、`Sleep`、`Await`、`Poll`、`Park`、`EnterLanguage`、`Failed`、`Preempted` 等。

宿主侧：

- `callGenerated` / `callGeneratedOnce` 返回 `EnterLanguage` 时，g0 续体必须把动作交回调度器。
- 取消、失败返回 `ResumeStatus`；调用方正常 return，让 RAII 跑完。
- **禁止**把 C++ 异常抛进语言栈；cabi 在 g0 把可报告错误转成语言 pending 异常。

### 协作式时间片

x86-64 POSIX 和 AArch64 POSIX 默认由信号异步抢占；Windows x86-64/ARM64 默认由 SuspendThread/上下文注入异步抢占；未接入异步的目标采用下面的协作路径。

`cm_function_enter` 路径上：

1. 栈检查 / 可能扩栈或搬迁  
2. 执行门闩 / GC 交帧  
3. **让出判据**  
4. 取消检查  

让出判据两级：

1. **有没有别人在等**（全局队列、inbox、本地环/`runnext`）——无竞争则立刻返回继续跑。  
2. **有竞争才武装约 10 ms 时间片**；到期则 `Preempted`。

统计：`Scheduler::stats().slicePreempts`；单任务无竞争负载应接近 0。

循环头的 `cm_safepoint` 提供额外协作点（与 CLI `--safepoints` 的接线状态见 [端到端概览](#overview)）。卡在无插桩的原生死循环里无法被协作切换。

### 挂起与迁移

任务挂起后一般可在任意 M 恢复（**不要**缓存跨挂起的 TLS 指针）。Windows 例外：正在语言栈/宿主栈上执行时绑在 `boundMachine`，避免 TEB/宿主栈跨线程错乱；挂起后解绑。

跨越挂起点的宿主帧必须重新取当前 M / `StackThread`（`parkHere`、`runThunk`、`callOnSystem` 之后等）。

### 原生阻塞

`blockingCall`：`enterNative` 交 P → 跑阻塞操作 → `leaveNative` 再取 P。直接 `sleep`/`read`/互斥锁**不会**自动包装。

`submitStackful`：有限的有栈宿主回退（最多约 64 条原生线程），适合嵌套宿主集成，不适合海量任务。容量用尽时的依赖可能死锁或显式报错——见 runtime README 后半。

### 取消与任务组

- 取消协作：置请求，在 enter/safepoint/等待点观察到后退出。  
- 私有取消不能被语言里普通 `catch (Exception)` 吞掉。  
- `TaskGroup`：结构化并发、首次失败取消同组、结果串行提交；析构会 cancel+wait，**不能**在调度器工作线程上析构。  
- 语言 `await {}` 清单降级到组语义；结果“全有或全无写回”在编译器 + 运行时共同保证。

### 定时与 IO 等待

休眠进定时器堆；IO 经 `PollShard` / `EventPoller`（见 [IO 与事件轮询](#io-runtime)）。取消提升世代号，防止过期事件误唤醒。

### 调参与压测注意

- 工人数增加不一定单调加速。
- 巨量 fan-out 会在任务块分配、栈映射、队列上积累秒～百秒级时间。  
- Linux 上同时挂起任务数受 `vm.max_map_count` 约束。


---

<a id="stack"></a>

## 可增长 / 可搬迁语言栈

实现：`Stack.h`、`StackSwitch.h`、`HostStack.h`；编译器配合：`AllocaAddressFold`、`cm_function_enter`。

### 常数（以 `Stack.h` 为准）

| 符号 | 值 | 含义 |
| --- | --- | --- |
| `kStackMin` | 16 KiB | 初始预算下限，另加保护区和扩栈余量（须显著大于 `CM_ASYNC_LANDING_MIN`） |
| `kStackGuard` | 928 B | 低端软件保护余量（序言比较用，不是每栈 PROT_NONE） |
| `kStackWindow` | 256 KiB | 单块地址空间预留；也是原地扩窗上限 |
| `kGrowReserve` | 2048 B | 增长路径自身需要的余量 |
| `kStackMax` | **4 MiB** | 单语言栈硬上限；超出致命错误退出码 70 |
| `kStackCacheBlocks` | 8 | 空闲栈块缓存 |

宿主栈：POSIX 约 128 KiB，Windows 约 512 KiB（另有 TEB 边界同步）。

### 增长策略

1. 函数入口发现放不下下一帧 → 先**原地**把窗口向下翻倍（不超过 `kStackWindow`）。  
2. 仍不够 → **搬迁**：新块容量翻倍（受 `kStackMax` 限制），复制已用内容到新块顶部，**沿 RBP 链修正帧指针**，在新栈继续。  
3. 运行时回调压在语言栈上时（栈 pinned）→ **只允许原地扩窗**，不能搬迁。

任务挂起时，若语言栈已经扩过窗口，会收到「当前已用 + 保护区 + 增长储备」，且不低于 `kStackMinWindow`。任务结束：`drainRetired` 归还搬迁旧块；池子 `normalize` 把窗口收回 `kStackMin`，并用 `madvise(MADV_DONTNEED)` / `VirtualFree(MEM_DECOMMIT)` 还物理页。

### 为什么搬迁不必扫“栈上的栈指针”

生成代码保证：

1. `alloca` 地址在 RA 前被 `AllocaAddressFold` 折成 `[rbp+off]` 或紧邻 `lea`，**不跨调用存活**。  
2. 局部变量类型不含“指向本栈其他槽”的指针。  
3. 少数把栈缓冲传给运行时的调用只在调用期间有效；搬迁发生在下一函数入口检查时。

因此搬迁只修 FP 链，不需要额外的“栈指针位图”。若后端破坏此约定，搬迁后静默损坏。

### 栈切换汇编

`StackSwitch.h`：`callOnStack` / `callOnSystem` 等，覆盖 SysV x64、Win64（更新 TEB）、AArch64。语言执行在语言栈；系统调用与调度逻辑在 g0/系统栈。

Darwin/Clang 构建运行时需 `-fno-stack-check`：Apple 栈检查器按 pthread 栈假设探测，会与自定义栈冲突。语言栈溢出靠序言比较；宿主栈另有保护页。

### 与 GC

已发布 `StackFrame` 的位图提供堆引用根。`Heap::Root` 拒绝语言栈地址。搬迁后帧的 base 更新，使扫描仍对准正确窗口。

### 故障模式

- 创建栈失败 / 映射过多：致命信息提示 Linux 提高 `vm.max_map_count`，退出 70。  
- 栈溢出：系统栈上报告后退出 70。  
- Windows 上增长路径余量不足可能在提交过程中踩未提交页——故有 `kGrowReserve`。


---

<a id="exceptions"></a>

## 异常模型

### 语言异常：pending 槽，不是 DWARF unwind

抛出路径大致是：

1. `cm_throw` 把异常对象写入当前任务的 pending 槽并**返回**（不是 C++ `throw`）。  
2. 生成代码在调用后 / 安全点检查 `cm_exc_pending`（或等价）。  
3. 匹配：`cm_catch_match` 按类型兼容性选择 catch。  
4. 重新抛出 `throw;` 保持原异常身份。  
5. 未捕获：运行时诊断后非零退出。

因此：**没有**语言级 personality 函数，也没有依赖 `__eh_frame` 来找 catch 子句。控制流边是编译器显式生成的。

### defer

`cm_defer_*` 与清理栈：按作用域深度 LIFO 执行。异常退出与正常离开共用清理登记。主异常存在时，清理失败不覆盖主异常（附加诊断）。实现上与 `CleanupStack` 一类结构对应（运行时 / irgen 分工以代码为准）。

取消：私有取消状态不能被普通 `catch (Exception)` 当成业务异常吞掉；在 await 边界以 `CancelledError` / 组规则出现。

### `__eh_frame` 是另一件事

Mach-O 中的 DWARF CFI 描述**固定 rbp 帧**的寄存器恢复，给调试器 / 原生栈展开工具用。`X86FrameLowering` / `MCObject` 记录需要保存的寄存器。它**不**实现语言 catch。

讨论时请分开说：

| 机制 | 用途 |
| --- | --- |
| pending + 显式检查 | 语言 try/catch/defer/cancel |
| `__eh_frame` CFI | 原生工具栈展开 |
| C++ 异常 | 仅限运行时内部谨慎使用；不得穿越语言栈 |

### 与除零等“错误”

语言规则里整数/浮点除零结果可为 0（语义检查层）。`CM_ERR_DIV_ZERO` 等 panic kind 仍存在于 ABI，用于其他路径的致命错误。不要假设所有 `CM_ERR_*` 都会变成可 catch 的 `Exception`。


---

<a id="io-runtime"></a>

## IO 与事件轮询

### 事件后端

`EventPoller` / `PollShard`（经 `Scheduler` 接入）：

| 平台 | 机制 |
| --- | --- |
| Apple | kqueue |
| Linux | epoll + eventfd |
| Windows | WSAPoll（另有历史 busy-poll 痕迹时以代码开关为准） |

当前实现通常 **1 个分片**（映射逻辑可按每 4 个 P 预留，以源码为准）。套接字边沿触发、一次性登记；token 指向 `PollDesc`。空闲 M 竞选阻塞等待资格，把就绪任务重新入队——没有永久占用的专用轮询线程。

### 取消安全

登记时带不可变期限与**世代号**。唤醒前在锁内核对 fd 与世代；取消使旧世代失效，避免过期事件叫醒新等待。登记与取消锁顺序消除“先取消后登记”的漏洞窗口。

### 语言侧契约

- `@std.io` / `@std.net` 等待只挂起**当前任务**。  
- 取消在等待点展开为取消路径，不伪装成普通 `IOError`。  
- 期限：网络 API 使用 `monotonicMilliseconds()` 的绝对时间。  
- 文本 IO 严格 UTF-8；网络 API 偏向 `char[]` 原始字节。

### 阻塞网关

未走事件接口的宿主阻塞必须包在 `Scheduler::blockingCall`（交还 P）。语言 `extern` 不会自动包装——长时间占住 M 会降低并行度。

### 标准库降级

`std/*.c--` 通过 `__io_*` / `__net_*` / `__io_sleep` 等编译器认识的内部符号落到 `cm_io_*` / `cm_net_*`。改 cabi 时同步改标准库与 irgen 符号表。

### 与设计讨论相关的边界

- GC 不会关闭 fd；`defer close()` 是用户协议。  
- 高并发连接数时关注 PollDesc 生命周期与分片锁竞争。  
- Windows 任务在语言/宿主栈执行期间绑 M，影响跨核偷取，但挂起后仍可迁移。
