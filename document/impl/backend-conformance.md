# 原生后端与 LLVM / clang 的差距分析

本文对照 LLVM / clang 的成熟做法，评估 `src/backend/` 当前的设计，指出会影响**正确性**与**性能上限**的差距，并给出排序后的补齐顺序。本文是**评估**，不是实现说明；数字与结论都以当前代码为准（行号会随修改漂移，以函数名为准）。

对比基准：LLVM 的 `SelectionDAG` → `MachineInstr` → `PHIElimination` → `TwoAddressInstruction`/`RegisterCoalescer` → `LiveIntervals` → `RegAllocGreedy`（含 live range splitting、hinting、rematerialization、spill slot coloring）→ `PrologEpilogInserter` → `MC` 编码器，以及用于 GC 的 `StackMaps`。

## 结论先行

结构分层是对的：SelectionDAG → MachineInstr → 寄存器分配 → 帧布局 → MC 编码，与 LLVM 同构，而且「调用 ABI 降级必须在寄存器分配之前」这个顺序判断与 LLVM 一致。差距不在骨架，在三处：

1. **寄存器分配缺少块频度、区间拆分与 copy 合并**，因此会溢出过早、溢出过多。
2. **溢出槽不复用**，帧尺寸随溢出值总数线性增长。
3. **指令选择与 MC 编码都是手写 switch**，未覆盖形态只能运行时发现；编码正确性完全依赖逐字节断言。

### 本轮已处理

| 项 | 处理方式 | 回归 |
| --- | --- | --- |
| 块频度加权 | 新增 `LoopInfo`：支配树求自然循环，按循环深度 ×10 加权块频度；`LiveIntervals` 用频度累加 `weight` | `regalloc`、`backend_matrix`、`native_e2e` |
| 溢出槽复用 | `RAGreedy` 延迟到全部分配完成后再按冲突图着色（Welsh–Powell 顺序），槽数 = 峰值同时溢出数 | `regalloc::testSpillSlotColoring` |
| Copy 合并（偏好） | 记录 `Copy dst, src` 的 `dst → src` 偏好并把分配顺序改成「源先于目的」；偏好不成立时照旧分配 | `regalloc`、`native_e2e` |
| 溢出输入上限 | 从「硬限 2 个」改为「按活跃区间动态挑该点空闲的物理寄存器」，上限抬到可用寄存器数 | `backend_matrix`、`native_e2e` |
| 按值宽溢出访存 | 浮点 load/store 直接发 `movss`/`movsd`，不再经通用寄存器中转；顺带消除「按 8 字节读 float 槽」的隐式耦合 | `mc_encode`（5 条新字节断言）、`native_e2e` |
| 浮点 ABI 修复 | `CVTSS2SD`/`CVTSD2SS` 的 F2/F3 前缀、`MOV*r-fromXMM` 的 ModRM 方向、溢出的浮点形参落槽 | `mc_encode`、`e2e_float` |

### 仍缺（按优先级）

| 级 | 项 | 说明 |
| --- | --- | --- |
| P1 | LLVM 级逐块 live range splitting | 当前为「多段 holes + 调用间 LocalSplit」；完整分裂/重物化仍可加深 |

## 管线对比

| 阶段 | LLVM / clang | 本仓库 | 评价 |
| --- | --- | --- | --- |
| IR → DAG | `SelectionDAGBuilder`，含合法化（DAG combine / legalize types / legalize ops） | `SelectionDAGBuilder`，几乎无合法化 | 缺合法化意味着非法类型要由前端提前拒绝；目前靠 `X86CallLowering::checkNativeABI` 粗粒度挡，粒度是「函数级」 |
| DAG → MachineInstr | `InstrEmitter` + `ScheduleDAG`（列出序） | `IRTranslator`，按 DAG 节点顺序 | 无指令调度。对 x86 影响小（乱序执行掩盖），但不是零 |
| PHI 消除 | `PHIElimination` + `RegisterCoalescer` 合并副本 | `IRTranslator` 期间就地消除，产出 `Copy` | 没有 copy 合并，副本全部留给分配器 |
| 二地址化 | `TwoAddressInstructionPass` + 可交换性信息 | `X86TwoAddressLowering` | 无「可交换操作数」信息，`sub a,b` 方向固定，多一条 `mov` |
| 寄存器分配 | `RegAllocGreedy`（拆分/提示/重物化/槽着色/驱逐） | `RAGreedy`（贪心 + 局部拆分 + 重物化 + 固定中转寄存器） | 见下节 |
| 序言/尾声 | `PrologEpilogInserter`：shrink-wrapping、红区、动态对齐、callee-saved 消除 | `X86FrameLowering`：固定 `push rbp; mov rbp,rsp; sub rsp,N` | 无 shrink-wrapping（每个函数无条件建帧）、不用红区、不消除未用的 callee-saved |
| 编码 | TableGen 生成的 `MCCodeEmitter` | 手写 `switch`，每种形式一组字节 | 见「MC 层」 |
| 分支 | 汇编器做 branch relaxation（rel8 ↔ rel32） | 只有 rel32 | 代码尺寸偏大；无害但浪费 I-cache |
| GC 元数据 | `StackMaps` + `gc.statepoint` | 静态位图（未接线） | 见 [safepoint.md](safepoint.md) |

## 寄存器分配：逐项对比

### 活区间表示

| 项 | LLVM | 本仓库 |
| --- | --- | --- |
| 位置编号 | 每条指令拆成 slot 区间，含 `SlotIndex` 与 bundle | `3 * id + 1` 单点编号（`LiveIntervals.h`） |
| 区间形状 | `LiveRange` = 若干 `LiveInterval`，带 **holes** | `LiveInterval` = 若干 `LiveSegment`，已合并重叠段 |
| 活跃性 | 精确到「定义点/使用点/块边界」四类 slot | 块内反向扫描 + 块级 live-in/live-out 定点迭代 |
| 权重 | `weight` 按**块频度**累加（`getBlockFreq`） | `weight += 1.0`（`LiveIntervals.cpp`），所有块等权 |

三条差距的实际后果：

- **没有块频度**：循环体内的一次使用和冷路径的一次使用权重相同。分配器按 `weight / length` 排序，于是在循环里被反复使用的值可能排在冷路径值之后**被溢出**。这通常是最容易观测到的性能回退，而且修复成本很低（块频度可以由循环深度近似：循环体权重 ×10，或多重循环 ×100）。
- **没有 holes**：`[a, b]` 中段的空洞无法表达，所以两个不重叠的片段必须当作一个连续区间占用寄存器。结果是**过早判定冲突**，进而过早溢出。LLVM 的拆分正是围绕 holes 做的。
- **单点编号**：`3 * id + 1` 让「定义在指令前、使用在指令后」可以区分，够用；但不支持 bundle 与「同一指令内多定义」。目前没有需要，属于可接受简化。

### 分配策略

| 能力 | LLVM `RegAllocGreedy` | 本仓库 `RAGreedy` |
| --- | --- | --- |
| 优先级 | 按 spill weight / 区间大小，动态重排（失败后降级重试） | 一次性排序，失败即溢出，不重试 |
| 区间拆分 | 核心能力：把溢出区间劈成「留在寄存器里的子区间 + 栈上的其余部分」，尽量逐块拆分 | **只有一条规则**：整块无 `Call`/`RawMC`、且该值在该块只被使用不被定义、使用次数 ≥3 时，整块提留到一个空闲寄存器（`RegAllocGreedy.cpp` 的 `LocalSplit`） |
| 重物化 | 支持 `Const`/`Sym`/`Slot` 三类 | 只支持「单次 `Copy` 立即数」（`immediateDefs`），且浮点已禁用（见下） |
| Copy 合并 / hinting | `RegisterCoalescer` + 分配时的 hint | 无。`Copy` 全部变成真实 `mov` |
| 驱逐/重试 | 支持（evict 后重试） | 无 |
| 栈槽着色 | `StackSlotColoring`：复用生命周期不重叠的溢出槽 | **无**，每个虚拟寄存器永久一个槽 |
| 寄存器类 | 多类 + 子类，交叉类复制 | GPR64 / XMM 两类，物理编号编码在 `MachineRegisterInfo` |
| 固定寄存器约束 | 用 `LiveRegMatrix` 统一表达（物理/虚拟同构） | 用「保留寄存器 + 显式检查」：`r10`/`r11`、`xmm14`/`xmm15` 不参与分配，溢出重载只用它们 |

**最关键的两条**：

1. **没有区间拆分，只有整块提留**。当前 `LocalSplit` 的前提（块内无调用）在调用密集的函数里几乎总不成立，于是这些值在**每个**使用点都 `Load` 一次、定义点 `Store` 一次。LLVM 在这种情形会把「块内高频子区间」单独留在寄存器，只在块边界溢出。
2. **溢出槽不复用**。`result_.spilled[reg] = function.allocateStackSlot(8)` 一行就决定了一个虚拟寄存器在整个函数生命期内独占 8 字节。LLVM 的 `StackSlotColoring` 能把这个数字压到「峰值同时溢出数」。这是帧尺寸与栈带宽的直接损失。

### 溢出代码生成

| 项 | LLVM | 本仓库 |
| --- | --- | --- |
| 溢出单元 | 按寄存器类的 spill size（GPR 8、XMM 16） | **恒 8 字节**，`Load`/`Store` 宽度恒 64（`RegAllocGreedy.cpp`） |
| 重载寄存器 | 每个使用点临时选，可复用 | `r10`/`r11`（GPR）、`xmm14`/`xmm15`（XMM），**每条指令最多 2 个溢出输入**，超过即编译错误（`寄存器分配: 指令的溢出输入超出可用重载寄存器`） |
| 违反 | 不适用 | 「单条指令 3 个以上溢出输入」会**硬失败**，而不是生成更多重载 |

后果与风险：

- `Load`/`Store` 恒 64 位，而值可能是 8/16/32 位。x86 的 32 位写会清零高 32 位，所以在整数侧通常无害；但对 `float` 的溢出，`Store` 64 会写出 XMM 的 8 字节（高 4 字节无意义），`Load` 64 再读回。**正确性上目前靠「只用低 32 位」兜住**，与 [frame-layout.md](frame-layout.md) 里「float 只保证低 32 位有效」的约定互相依赖。这是一个隐式耦合，应在实现里显式化（按值宽选 `movss`/`movsd`）。
- 单条指令的溢出输入上限是 2。典型触发点是被内联后的长表达式、或 `switch` 的比较序列。现在会**明确报错**（不是静默错误，这点是对的），但用户体验是「编译器拒绝合法程序」。
- 「驻留缓存」（`resident[2]`）只在线性直通块内有效，遇到 `Call`/`RawMC`/`Switch` 或定义同一寄存器就清零。这是一条保守但正确的启发式；它带来的是每条指令重复 `Load` 的可能。

### 与 GC 的交叉

[frame-layout.md](frame-layout.md) 的借用规则 3（引用不得驻留 callee-saved 跨调用）把「引用值必须在调用前落槽」变成硬约束。在寄存器分配视角下，这条直接等价于「所有活跃引用在每次调用点都必须溢出」。LLVM 的 StackMaps 允许引用驻留 callee-saved，因为它记录 callee-saved 槽。这是 C-- 当前最大的一笔固定开销，缓解路径见 [safepoint.md](safepoint.md) 阶段 3。

## 指令选择与 MC 层

| 项 | LLVM | 本仓库 | 风险 |
| --- | --- | --- | --- |
| 选择方式 | TableGen 生成的 matcher（`ISel`），覆盖不到的模式由 `SelectionDAGLegalize` 提前改写 | 手写 `switch` + 逐形态模式匹配 | 未覆盖形态只能运行时发现；靠结尾兜底 `指令选择: 尚未实现的机器指令（opcode=N）` 显式失败 |
| 可选特性 | `-mcpu`/`-mattr` 自动启用 | 固定基线（无 SSE4/AVX） | 明确不做，可接受 |
| 编码器 | TableGen 生成的 per-instruction encoder | 手写字节序列 | 逐字节正确性完全依赖 `test/mc_encode_test.cpp`。本次就发现了 `CVTSS2SD`/`CVTSD2SS` 前缀颠倒与 `MOV*r-fromXMM` ModRM 写反两处静默错误 |
| 立即数/位移宽度 | 自动在 `imm8`/`imm32`、`disp8`/`disp32` 间选 | 部分形式选，部分不支持（如 64 位立即数比较） | 已知缺口，`break` 后落到兜底错误 |
| 分支 | rel8/rel32 自动放松 | 只有 rel32 | 代码尺寸 |

`mc_encode_test.cpp` 的设计（用 clang 汇编同一行、`otool -tX` 取参考字节、逐字节锁死）是这层唯一可靠的防线，应当保持「每新增一种编码形式必须同时新增一条字节断言」的硬规则。

## 缺少的整类 pass

以下在 LLVM 中都是默认管线的一部分，这里完全没有：

| Pass | 作用 | 缺失后果 |
| --- | --- | --- |
| `MachineScheduler` | 列出序，缩短关键路径、提高 ILP | x86 乱序执行掩盖大部分；arm64 受影响更大 |
| `PeepholeOptimizer` / `MachineCSE` | 消冗余 `mov`、重复计算 | 多出 `mov`；`Copy` 无合并时尤其明显 |
| `MachineLICM` | 把循环不变量提出循环 | 循环内重复计算 |
| `MachineBlockPlacement` | 基本块布局，减少跳转 | 多一条无条件跳转 |
| `TailDuplicate` | 复制小 successor 以消除跳转 | 代码尺寸与跳转数 |
| `BranchRelaxation` | 短跳转 | 代码尺寸 |
| `StackSlotColoring` | 溢出槽复用 | 帧尺寸 |
| `ShrinkWrapping` | 只在必要时保存/建立帧 | 叶函数也多一条 `push rbp` |
| `.cfi` 发射 | 调试与采样 | lldb/`sample` 拿不到 C-- 帧 |

## 优先级

| 级 | 项 | 状态 |
| --- | --- | --- |
| P0 | 溢出槽复用 | **已完成**（冲突图着色） |
| P0 | 块频度加权 | **已完成**（循环深度近似） |
| P1 | 区间拆分（真正的 live range splitting） | **阶段性完成**：`LiveInterval` 多段即 holes；`LocalSplit` 按调用切开只读热点区段提留（非 LLVM 级逐块分裂） |
| P1 | Copy 合并 | **已完成**（同色偏好，非区间合并） |
| P2 | 按值宽溢出访存 | **已完成**（`movss`/`movsd`） |
| P2 | 溢出输入数不再硬限 2 | **已完成**（动态挑选空闲物理寄存器） |
| P3 | `.cfi` 发射 | **已完成**（`__TEXT,__eh_frame` CIE/FDE，见 [eh-frame.md](eh-frame.md)） |
| P3 | 分支放松、块布局、窥孔 | **已完成**（rel8 放松；fallthrough 优先块布局；恒等 mov / fallthrough jmp 删除） |

## 明确不抄的部分

以下 LLVM 能力对 C-- 不适用或收益不足，**不作为目标**：

| 项 | 理由 |
| --- | --- |
| `gc.statepoint` 的完整形态（含 `allocate`/`relocate` 状态机） | 非移动 GC，不需要重定位协商；见 [safepoint.md](safepoint.md) |
| 异常表（`.gcc_except_table`） | 语言异常走待处理槽，与栈搬迁/协程迁移相容；见 [frame-layout.md](frame-layout.md) |
| 全局指令调度 + 软件流水 | 目标场景不含短向量内核；收益不成比例 |
| 多 `-mcpu` 特性开关 | 固定基线，减少矩阵 |
| 完整 TableGen 工具链 | 引入构建期生成；当前规模下手写 + 逐字节断言更可控 |

## 与前端设计的接口约束

后端有两条约束是**由设计而非实现**决定，改前端时必须一起看：

1. **必须保留帧指针**（[frame-layout.md](frame-layout.md)）。因此 `PrologEpilogInserter` 式的「消除帧指针」永不适用，shrink-wrapping 也只能在保留 `rbp` 的前提下做。
2. **`alloca` 地址不得跨调用存活**（`AllocaAddressFold`）。这把「栈地址」的活跃区间压到单条指令，是搬栈安全的前提，也意味着后端不需要为栈地址做 spill slot。
