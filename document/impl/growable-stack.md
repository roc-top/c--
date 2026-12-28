# 可增长、可搬迁的语言栈

语言代码运行在运行时分配的栈上，而不是系统线程栈。栈按需增长：先尽量**原地**扩窗（不复制、
地址不变），扩到单块容量上限之后**搬迁**到更大的块（复制内容、沿 RBP 链修正帧指针）。
本文描述当前实现。帧布局与调用约定见 [frame-layout.md](frame-layout.md)，调度与协程见
[scheduler-mn.md](scheduler-mn.md)。

## 尺寸

| 项目 | 实际值 |
| --- | --- |
| 单块容量（预留地址空间） | `kStackWindow` = 256 KiB，超过即搬迁 |
| 初始窗口 | 取调用者预算和 16 KiB（`kStackMin`）的较大值，再加 928 B 保护区与 2048 B 扩栈余量，最小 19360 B |
| 保护区 | 窗口底部之上 928 字节（`kStackGuard`），纯软件边界，没有单独的不可访问页 |
| 原地增长 | 窗口向下翻倍，直到 `kStackWindow` |
| 搬迁增长 | 新块容量 = 旧容量的 2 倍（按 2 的幂对齐），没有深度上限 |
| 硬上限 | `kStackMax` = 4 MiB：只用来在耗尽内存前给出干净的栈溢出 |
| 缩小 | 任务结束时收回超过最小入口窗口的部分；归还到栈池时再缩到 `kStackMin`；运行中不缩栈 |

窗口锚在栈顶：`StackBlock` 的 `hi` 固定，`lo` 随窗口变化，`guard = lo + kStackGuard`。
`StackPool` 借出时预留 `reserved`（2 的幂，至少 `kStackWindow`）地址空间、提交自栈顶起的窗口；
归还时收回超过最小入口窗口的物理页；进入栈池空闲链表时再缩到 `kStackMin`。同一块预留可跨任务复用，
池里最多缓存 `kStackCacheBlocks`（8）块。
容量更大的块（搬迁产生的）也进同一个缓存，按容量匹配复用。

预留几乎不占物理内存：POSIX 用 `MAP_NORESERVE` 映射，页面在首次触达时才分配；Windows 只做
`MEM_RESERVE`，增长时再 `MEM_COMMIT`。缩小时 POSIX 用 `madvise(MADV_DONTNEED)`、Windows 用
`VirtualFree(MEM_DECOMMIT)` 立即归还物理页，映射与地址保持不变。

起始窗口受 `CM_ASYNC_LANDING_MIN`、保护区与 grow 路径 C++ 帧约束；再小（例如 4 KiB）余量过紧，
易在 enter→grow / suspend 路径上反复扩栈或触边界。

宿主栈和原生回退线程的栈不受这些规则管理。Windows 宿主栈 512 KiB，POSIX 宿主栈 128 KiB。

## 为什么搬迁是安全的

搬迁必须能找到「哪些机器位置存着语言栈地址」，否则复制之后就是悬空指针。这里不靠帧位图，
而是靠三条**编译期就能保证**的性质，让这种位置根本不存在：

1. **局部变量的地址不跨调用存活。** `alloca` 的结果在寄存器分配之前就被折叠掉
   （`AllocaAddressFold`）：`Load`/`Store` 的地址位直接变成 `[rbp+off]`，其余使用点
   （实参、指针运算、把地址存进内存）在紧邻处重新物化一条 `lea`。于是任何持有栈地址的
   机器寄存器活跃区间都只有一条指令，既不会被分到被调用者保存寄存器，也不会进溢出槽。
   旧实现正是在这里失败：`lea -0x20(%rbp), %rbx; call cm_function_enter; mov %r13d, (%rbx)`
   —— 栈地址留在被调用者保存寄存器里，复制之后写入的是旧块地址。
2. **栈槽里存不下栈地址。** 语言的类型里没有指针，局部变量只可能是标量、堆引用
   （数组/字符串/类实例）或它们的聚合。`Heap::Root` / `registerValueRoot` 也明确拒绝语言栈槽。
3. **交给别人的栈地址只在调用期间有效。** 只有少数几处把语言栈上的临时缓冲传给运行时
   （字符串格式化输出缓冲、数组追加的元素指针），它们都是 `cm_*` 运行时入口，调用返回后
   不再使用该缓冲；而搬迁只发生在生成代码的函数入口。

因此搬迁只需要修改：(a) RBP 链上每个生成帧保存的调用者帧指针；(b) 线程/任务里记录的栈指针
（`sp`/`fp`/`heldSp`/`savedHeldSp`/`savedFp`/`rootFp`）；(c) 已发布 `StackFrame` 的 `base`。

## 谁触发增长

生成代码的入口检查在 x86-64 函数体和 AArch64（macOS/Linux）序言/函数体中由指令选择内联；只有慢路径才调用入口运行时。运行时入口跳板本身仍存在：x86-64 的快路径直接在跳板里读 R15 上下文，慢路径才把只有汇编才知道的三个量交给 C++ 实现；AArch64 对应的慢路径走 `cm_enter_probe`/`cm_stack_check` 的保存区。

```text
cm_function_enter:
    x86-64: 从 R15 的 LanguageFastContext 读栈槽、pollEpoch 与预算；
            栈够、epoch 未变、预算还在 → 直接 ret 空值
            否则: push rbx,r12-r15 ; mov %rsp,%rsi ; mov %rbp,%rdx ; mov 40(%rsp),%rcx
                  call cm_function_enter_impl ; pop r15-r12,rbx ; ret
            慢路径: sp = 保存区底部（返回地址在 40(%rsp)），fp = 生成帧帧指针
    AArch64: call cm_enter_probe；返回空则 ret，否则走上面的保存区
cm_stack_check:     目前仍是调用 cm_stack_probe 的保存区跳板（供大帧序言检查）
```

快路径不压那 5 个寄存器。慢路径才保存**被调用者保存寄存器**（x86-64 的 `rbx`/`r12-r15`，arm64 的 `x19-x28`/`x30`），
因为搬迁发生在 `cm_function_enter_impl` 内部：它的 C++ 帧分配在 `sp` 之下，随旧栈整块丢弃，
`cm_stack_relocated_return` 只恢复 `rsp`/`rbp`。生成代码在调用点之后仍会使用这些寄存器里
跨调用保存的常量、循环变量与帧内数组地址（ABI 保证子调用者不改它们）；跳板不保存就等于
让运行时用自己的残留值覆盖它们。表现是循环上界变成 0、下标判断失效、递归不再收敛，
最终以 `stack overflow` 或段错误结束。保存区紧贴返回地址下方，属于 `[sp, hi)` 的一部分，
搬迁时随栈一起复制，`cm_stack_relocated_return` 从新栈弹回后跳过保存区 `ret`。

慢路径的 `cm_function_enter_impl` 比较 `frameBytes + kGrowReserve` 与 `sp - guard`，不足时进入增长路径。
生成代码还在进入会消耗较深 C++ 帧的运行时调用前检查 1024 字节桥接容量；错误路径在调用
`cm_panic` 前也检查 1024 字节。任何检查都不足以容纳时，在系统栈上报告 `stack overflow` 并终止，
不在语言栈上抛 C++ 异常。

## 增长过程

`performGrow` 只有两条路径：

1. **原地扩窗**（`need <= reserved`）：窗口向下翻倍到够用为止，只改 `lo`/`guard` 与 TEB 边界。
   地址不变，不复制，任何指针都继续有效。这条路径也用于没有搬迁锚点的场合
   （`ensureLanguage`、循环安全点前预留余量、运行时回调内部）。
2. **搬迁**（`need > reserved`，且不在运行时回调里）：
   1. 计入已用后缀 `[sp, hi)`、保护区与即将进入的帧，申请容量翻倍的新块；
   2. `memcpy [sp, hi)` 到新块顶部，`delta = 新 hi - 旧 hi`；
   3. 从入口跳板给的 `fp` 沿 RBP 链向上，逐帧把保存的调用者帧指针加上 `delta`，走到最外层
      生成帧为止（链的尽头是 `fabricateEntry` 造出的 0 帧）；
   4. 修正线程/任务里记录的栈指针与已发布帧的 `base`；
   5. 旧块**推迟归还**（`StackPool::retire`）：此刻还在旧块上执行，等下一次
      `drainRetired()`（任务结束或下一次搬迁）才真正释放；
   6. 更新 `thread->stack` / `task->stack` 与 TEB 边界，然后通过
      `cm_stack_relocated_return(sp+delta, fp+delta, entry)` 切到新栈继续执行 —— 这个函数
      **不返回**：调用它的 C++ 帧都压在旧栈上，随旧栈一起作废。

装不下时 `growFailed` 置位，入口跳板以 `fatal("stack overflow")` 终止当前进程。

### 运行时回调期间不搬迁

运行时 C++ 代码在语言栈上执行时（`callGenerated` 发现已经在语言栈上），语言栈上压着 C++ 帧，
它们里面的局部指针无法在复制之后修正。这段区间把 `thread->pinned` 加一，只允许原地扩窗；
需要搬迁时干净地报 `stack overflow`。这也是单块容量取 256 KiB 的原因：回调里还能用这么多栈。

## 对编译器的要求

1. 保留帧指针；局部槽用帧指针相对寻址。搬迁依赖 RBP 链，链断了就无法修正帧指针。
2. `alloca` 的地址不能跨调用存活 —— 由 `AllocaAddressFold` 保证，不要再把 alloca 结果
   直接交给寄存器分配（否则会重新出现跨调用的栈地址）。
3. 引用槽和 `var` 标记槽的位图必须精确；`var` 标记值按 `metadata`（字地址）和 `payload`
   （metadata − 8）两个位置描述。
4. 栈检查在分配帧之前；参数引用由调用者保护，见 [frame-layout.md](frame-layout.md)。
5. 可能使用较多栈的运行时函数先切到系统栈；外部 C 调用同样切到稳定宿主栈。
6. 语言栈地址不能交给 C 函数或堆长期保存；需要时复制到堆。搬迁会改变地址。

## 生命周期

- **运行中不缩栈。** 递归深度上下波动时反复收缩/扩大（以及搬迁）代价很高。
- **任务结束收回窗口。** `releaseStack` 先 `drainRetired()` 归还搬迁留下的旧块，再
  把窗口收回最小入口窗口（`kStackMinWindow`）并归还多出的物理页；进入当前 M 的缓存。
  缓存块转交栈池时再缩到 `kStackMin`。最小入口窗口保留保护区与增长储备，避免下一次入口还要
  为这几 KiB 重新扩窗并撤销提交。
- **每个 M 缓存一块空闲栈**，任务切换时优先复用；容量不够时还给池重新借。
- **挂起任务保留自己的栈块**，恢复时继续使用；迁移到其他 M 不改变任何地址。

## 平台

| 平台 | 状态 |
| --- | --- |
| x86-64 | 已实现；POSIX 与 Windows 均可用（`ret` 从新 sp 处取返回地址） |
| arm64 | 已实现；macOS、Linux、Windows（返回地址在链接寄存器里，搬迁不影响它） |
| 其他 | 栈切换汇编未实现，运行时报告 `unsupported stack architecture` 并终止 |

Darwin 上自定义栈的 C++ 代码必须用 `-fno-stack-check` 编译，否则 Apple 的原生栈探测会按 pthread
栈的假设越界探测。运行时库与生成代码的调用路径都要保持这一点。

## 需要保证的结果

- 原地扩窗与搬迁交错执行时，帧内引用保持有效；搬迁后每一层帧里的局部变量都还是对的。
- 保护区足够容纳序言检查之前的所有压栈。
- 深度没有人为上限（只受内存与 `kStackMax` 限制）；耗尽时以栈溢出错误终止，不破坏其他任务。
- 增长期间不需要全局停顿，其他 M 上的任务继续运行。

回归用例：`test/e2e/stack_relocation.c--`（搬迁到远超单块容量的深度、连做多轮）、
`runtime_stack_map_edges`（原地扩窗保持地址与内容）、`runtime_stack_large`（容量与边界）、
`runtime_stack_overflow`。
