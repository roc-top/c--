# 展开信息（`.eh_frame`）

本文设计 C-- 生成代码的**栈展开元数据**。它独立于 GC：GC 的根定位见 [safepoint.md](safepoint.md)，两者不共用任何字段。

## 为什么需要

本功能落地前生成代码不发任何展开信息；缺失展开信息的直接后果是：

- lldb 的 `bt` 只能看到最内层 C-- 帧，再往里断链。
- `sample` / Instruments 采不出 C-- 调用栈，等于无法做生产环境性能分析。
- 宿主 `longjmp`、或 C++ 异常穿过 C-- 帧时，跳过 `defer` 且没有任何诊断。

clang 在 Darwin 上即使不开异常也会发 `__eh_frame`，正是为了前两条。

## 为什么不能「顺手」加

展开信息错了比缺失更糟：缺失时工具报告「无法展开」；错误时工具会**自信地打印错误的调用栈**，把性能分析引向错误方向。因此本文要求：

1. 元数据必须由 `otool`/`lldb bt` 实测验证，不能只看字节「看起来对」。
2. 帧形状改变（序言/尾声变更）必须同时更新元数据，且由回归测试锁住。

## 帧形状前提

全部语言函数的帧形状固定（见 [frame-layout.md](frame-layout.md)）：

```text
push rbp            ; [rsp] = 旧 rbp
mov  rbp, rsp
sub  rsp, N         ; N 为 16 的倍数
mov  [rbp-8],  rbx  ; 只在用到时
mov  [rbp-16], r12
...
<body>
mov  r12, [rbp-16]  ; 逆序恢复
mov  rbx, [rbp-8]
lea rsp, [rbp]      ; mov rsp, rbp
pop rbp
ret
```

这给出四个恒定事实，展开信息只需描述它们：

| 事实 | 值 |
| --- | --- |
| CFA（调用者的 `rsp`） | `rbp + 16` |
| 返回地址 | `[rbp + 8]`，即 `CFA - 8` |
| 保存的 `rbp` | `[rbp]`，即 `CFA - 16` |
| 保存的 callee-saved 第 k 个 | `CFA - 24 - 8k`（按 `rbx r12 r13 r14 r15` 顺序） |

函数体内不再改 `rsp`（出参区只要求调用期间有效，由调用约定保证），因此**一条 CFI 记录覆盖整个函数体**，不需要按 pc 分段。

## 方案：DWARF CFI（`__eh_frame`）

选它而不是 Apple compact unwind，理由：

| 维度 | compact unwind | DWARF CFI |
| --- | --- | --- |
| 表达力 | 有限模式；`RBP_FRAME` 要求保存区从 `rbp-16` 起，与本文 `rbp-8` 起不符 | 任意偏移 |
| 验证工具 | `otool -u` 只能看条目，语义要靠 lldb | `llvm-dwarfdump --eh-frame` 可直接读指令 |
| 与 clang 产物 | Darwin 优先用 compact unwind，回退 `__eh_frame` | 同样可用 |

`RBP_FRAME` 硬编码「保存的第一组寄存器从 `rbp-16` 开始」；用它必须改写帧布局或少报寄存器，两者都会让展开结果错误。DWARF CFI 没有这个限制。

### CIE

```text
length                    u32
CIE_id = 0                u32
version = 1               u8
augmentation = "zR"       'z' 'R' 0
code_align = 1            ULEB128
data_align = -8           SLEB128
return_reg = 16           ULEB128   ; x86-64 的返回地址列
augmentation_length       ULEB128
  FDE encoding = 0x1B     u8        ; DW_EH_PE_pcrel | sdata4
```

初始指令只放返回地址规则（x86-64 的 `return_reg=16`，指令
`DW_CFA_offset rip(16), 1`，即 `CFA-8`）。CFA 与其余 callee-saved 寄存器位置
放在 FDE 里，因为每个函数的 callee-saved 集合不同。

### FDE（每个函数一条）

```text
length                    u32
CIE_pointer               u32   ; 相对本字段的负偏移（指向 CIE）
pc_begin                  s32   ; 0x1B 编码：相对该字段的 pcrel sdata4
pc_range                  s32   ; 0x1B 编码
augmentation_length = 0   ULEB128
instructions              ...
```

`pc_begin` 处的 4 字节在 ELF 里需要 `SIGNED`（pcrel）重定位到函数符号；
Mach-O 目标文件按最终段布局直接写入 pcrel 值（此时 `nreloc=0`）。`pc_range`
是函数体长度，**必须等函数编码完成**才知道，所以 FDE 只能在所有函数编码之后
回填：

1. 编码函数时记录 `(符号名, __text 段内偏移, 长度)`；
2. 所有函数编码完成后统一生成 `__eh_frame` 段；
3. ELF 为该段建立重定位：`pc_begin` → 函数符号（`SIGNED`，pcrel）；Mach-O
   保持 `nreloc=0` 的直接 pcrel，由 `ld` 原样接受。

### 目标格式

`MCObjectBuilder` 接收目标格式与架构（由 `Driver` 按 `--platform`/`--arch`
传入），不再假定 Mach-O x86-64：

| 格式 | 展开段 | `pc_begin` |
| --- | --- | --- |
| Mach-O（macOS/iOS） | `__TEXT,__eh_frame` | 直接 pcrel，无重定位 |
| ELF（Linux/Android） | `.eh_frame` + `.rela.eh_frame` | `R_X86_64_PC32` / `R_AARCH64_PREL32`，addend 0 |
| COFF（Windows x64/ARM64） | `.pdata` + `.xdata` | x64 使用 `RUNTIME_FUNCTION`/`UNWIND_INFO`；ARM64 使用 8 字节 `.pdata` 与带 epilogue scope 的异常数据；都不是 `.eh_frame` |

COFF 不走 DWARF `.eh_frame`，而是为每个生成函数生成 Windows 展开表。

- x64：`.pdata` 中的 `RUNTIME_FUNCTION` 指向 `.xdata` 中的 `UNWIND_INFO`；展开码
  描述 `push rbp`、固定栈分配以及 `mov` 保存的 callee-saved 寄存器。尾声统一为
  Windows 可识别的 `lea rsp, [rbp]; pop rbp; ret`。大帧序言里 `cm_stack_check`
  的临时参数 push/pop 与 STACK_PROBE 循环内部不提供逐指令展开码，进入函数体后
  的最终帧和尾声保持正确。
- ARM64：参数的临时保存区与被调用者保存区固定在帧顶，主体 locals/出参区在
  `cm_stack_check` 之后一次性分配；尾声改为显式 `add sp`、寄存器恢复和
  `ldp x29,x30`。选择器为序言每条指令记录一条 ARM64 展开码（参数存取、栈检查、
  恢复等使用 nop），尾声共享一条 `end` 序列；`.xdata` 使用显式 epilogue scope，
  需要时写扩展头，`.pdata` 为 8 字节记录。SIMD callee-saved 寄存器使用
  `save_any_qreg`（Windows 11+）。目标文件已用 `llvm-readobj --unwind` 解码
  验证，ARM64 Windows CI 运行完整回归。

### 指令序列

```text
DW_CFA_def_cfa    rbp(6), 16      0x0C 0x06 0x10
DW_CFA_offset     rbp(6), 2       0x86 0x02      ; CFA-16
DW_CFA_offset     rbx(3), 3       0x83 0x03      ; CFA-24
DW_CFA_offset     r12(12), 4      0x8C 0x04
DW_CFA_offset     r13(13), 5      0x8D 0x05
DW_CFA_offset     r14(14), 6      0x8E 0x06
DW_CFA_offset     r15(15), 7      0x8F 0x07
```

`DW_CFA_offset` 的操作数是 `保存位置 / |data_align|`，`data_align = -8`，所以 `CFA-16` 写成 `2`。只对**实际保存了**的寄存器发对应行。

DWARF 寄存器编号（x86-64）：`rax=0 rdx=1 rcx=2 rbx=3 rsi=4 rdi=5 rbp=6 rsp=7 r8..r15=8..15`。**顺序不是寄存器名顺序**，写错会让展开读到错误的槽。

## arm64

同一结构，替换为：

| 项 | 值 |
| --- | --- |
| 帧链 | `x29` 指向 `[x29]`=旧 `x29`、`[x29+8]`=返回地址 |
| CFA | `x29 + 16` |
| 返回地址 | `CFA - 8`，DWARF reg `30`（`x30`） |
| 保存的 `x29` | `CFA - 16`，reg `29` |
| 保存的 `x19..x28` | 8 字节槽，按 `ehFrameSavedRegs` 顺序紧接 `x29`，reg `19..28` |
| 保存的 `v8..v15` | 16 字节槽，接在 GPR 槽之后，DWARF reg `64 + v`（72..79） |

CIE 的 `code_align = 4`、`return_reg = 30`，初始指令为
`DW_CFA_offset x30(30), 1`。FDE 使用 `DW_CFA_def_cfa x29(29), 16` 与
`DW_CFA_offset x29, 2`。

`ehFrameSavedRegs` 在 AArch64 上编码为：小于 32 的值是 GPR 编号，大于等于 32
的值表示 `32 + 向量寄存器号`（例如 40 表示 `v8`）。保存/恢复与 CFI 共用这套
编码；生成 FDE 时 GPR 映射为原 DWARF 编号并占 8 字节，向量映射为
`64 + (saved - 32)` 并占 16 字节。向量寄存器的 DWARF 编号大于 63，必须用
`DW_CFA_offset_extended`，不能塞进只编码 0..63 的 `DW_CFA_offset` 操作码。
所有 callee-saved 槽按 `ehFrameSavedRegs` 的顺序紧接 `x29` 向下排列，CFA
因子按实际槽大小累加；`test/eh_frame_test.cpp` 锁定这一映射。

## 与 GC 的边界（不可违反）

**展开信息不得被当作 GC 根信息。** 它只回答「上一帧在哪、寄存器恢复成什么」，不回答「哪些槽是活跃引用」：

- `DW_CFA_offset` 只说明寄存器**保存位置**，不说明该值活不活跃；
- 拿它当根会与 [safepoint.md](safepoint.md) 的槽复用、寄存器根规划冲突；
- 若将来需要「从展开栈读根」，必须走安全点描述符，而不是 CFI。

## 落地阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| 1 | `MCObjectBuilder` 记录函数长度，生成 `__eh_frame` 骨架（CIE + FDE；Darwin 上 pcrel 直接写死、nreloc=0） | **已完成**：`otool`/`llvm-dwarfdump --eh-frame` 解析成功 |
| 2 | 按实际 callee-saved 集合生成指令序列，并在 CIE 加返回地址规则 | **已完成**：macOS `lldb bt` 实测递归调用链（见下） |
| 3 | arm64 | **已完成**：CIE `return_reg=30`/`code_align=4`，x29/x30、x19..x28、v8..v15 规则与槽大小由单测锁定 |
| 4 | 帧形状不变量测试 | **已完成**：`test/eh_frame_test.cpp` 锁 CIE/FDE 字节；`test/eh_frame/run.py` 锁真实目标文件与展开 |
| 5 | ELF `.eh_frame` | **已完成**：独立 `.eh_frame` 段与 `.rela.eh_frame` 的 PC-relative 重定位 |

阶段 1 的验收必须包含「故意写错一个 `DW_CFA_offset` 后 `lldb bt` 显示错误帧」——证明测试确实在看展开结果，而不是只看段存在。

## 测试

- `eh_frame_metadata`（`test/eh_frame_test.cpp`）：不需要外部工具，直接驱动
  `MCObjectBuilder`，逐字节/逐条 CFI 指令验证 x86-64 与 AArch64、Mach-O 与
  ELF 的 CIE/FDE、callee-saved 槽因子、AArch64 向量寄存器映射与重定位语义。
- `eh_frame_unwind`（`test/eh_frame/run.py`）：
  - 交叉生成 macOS/Linux × x86-64/AArch64 四个真实 C-- 目标文件，用自带解析器
    检查 `__eh_frame`/`.eh_frame`、`.rela.eh_frame`、FDE 覆盖每个函数及 CFI 规则；
  - 另外编译一个真实向量化函数，要求 AArch64 FDE 出现 v8..v15 的 16 字节槽
    规则（`DW_CFA_offset_extended`），覆盖 `32+reg` 编码到 DWARF 72..79 的映射；
  - 在 Linux/macOS 宿主（x86-64 与 AArch64）上用 `_Unwind_Backtrace` 实测 7 层递归调用链的帧数；
  - macOS x86-64 与 AArch64 上用 `lldb` 在递归最深处断下，要求 `bt` 出现完整的 7 个 C-- 帧；AArch64 通过带显式 x29 CFA 的独立汇编桥跨越 FFI 系统栈边界。
  - 没有 C 编译器、`_Unwind_Backtrace` 不可用或 lldb 权限被拒时明确打印 `SKIP`；
    静态目标文件检查始终运行。

## 已知不做

- **compact unwind**：`RBP_FRAME` 与本文帧布局不匹配，改帧布局的代价大于收益。
- **`.debug_*` 调试信息**：诊断走自定义 `CmSrcLoc` 与调用链，不依赖 DWARF 变量信息。
- **用 `_Unwind_Backtrace` 驱动语言异常展开**：语言异常走待处理槽
  （[frame-layout.md](frame-layout.md)），不与宿主 unwind ABI 互操作。展开元数据
  本身可由 DWARF 展开器（包括 `_Unwind_Backtrace`）遍历，测试用它验证真实帧链；
  但它不参与语言异常处理。
