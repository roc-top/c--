// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
// runtime_cabi.h：编译产物与运行时之间的稳定 C ABI 声明
// 编译产物与运行时之间的稳定 C ABI。
//
// 生成的机器码只能调用本文件声明的函数，不能依赖 Runtime.h 中的 C++ 类型。
// 约定见 document/impl/frame-layout.md。生成代码与运行时边界使用后端的调用约定。
#ifndef cminus_runtime_cabi_h
#define cminus_runtime_cabi_h

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// 描述符(由编译器生成，放在只读数据段，生命周期为整个程序)
// ---------------------------------------------------------------------------

// 指针位图：第 i 位为 1 表示对应起始地址之后第 i 个机器字保存引用。
// 位在字节内按小端排列，与 StackMap 一致。
typedef struct CmTypeDesc {
    uint32_t nbits;        // 位图覆盖的机器字数
    uint32_t reserved;
    const uint8_t* bits;   // nbits 为 0 时可为空：对象不含引用
} CmTypeDesc;

// 源码位置，用于异常和运行时错误诊断。
typedef struct CmSrcLoc {
    const char* file;      // 以 NUL 结尾
    uint32_t line;
    uint32_t column;
    const char* function;  // 可为空
} CmSrcLoc;

// 类描述(对象 word 0 指向它)，见 document/impl/frame-layout.md。
typedef struct CmClassInfo {
    CmTypeDesc layout;                 // 位图覆盖对象的全部字，word 0 的位为 0
    const struct CmClassInfo* base;    // 基类，无则为 NULL
    uint32_t id;
    uint32_t reserved;
    const char* name;
} CmClassInfo;

// 字符串的两个字：数据指针与字节长度。
typedef struct CmStr {
    const uint8_t* data;
    int64_t length;
} CmStr;

// var ABI: 16 bytes; tag encodes language kind, representation and auxiliary bits.
typedef struct CmVar { uint64_t tag; uint64_t payload; } CmVar;
enum {
    CM_VAR_NULL = 0, CM_VAR_BOOL, CM_VAR_CHAR, CM_VAR_WCHAR,
    CM_VAR_I8, CM_VAR_U8, CM_VAR_I16, CM_VAR_U16, CM_VAR_I32, CM_VAR_U32,
    CM_VAR_I64, CM_VAR_U64, CM_VAR_F32, CM_VAR_F64, CM_VAR_STRING, CM_VAR_OBJECT, CM_VAR_ARRAY
};

// 运行时错误种类，同时是 cm_panic 的 kind。
enum {
    CM_ERR_BOUNDS = 1,       // 数组下标越界
    CM_ERR_DIV_ZERO = 2,     // 整数除零
    CM_ERR_NULL_REF = 3,     // 空引用访问
    CM_ERR_OVERFLOW = 4,     // 长度或容量溢出
    CM_ERR_BAD_CAST = 5,     // 向下转换失败
    CM_ERR_NEGATIVE_SIZE = 6, // 负数组长度
    CM_ERR_BAD_CONVERSION = 7, // 浮点数转整数超出目标范围(含 NaN 与无穷大)
    CM_ERR_VAR_TYPE = 9,       // var 严格类型断言失败
    CM_ERR_BAD_SCALAR = 8      // 整数转 wchar 的值不是 Unicode 标量
};

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

// 创建堆和调度器，在语言栈上运行 entry，完成后停止调度器。
// 返回 entry 的返回值；存在未捕获异常时返回 1 并输出诊断。
int cm_rt_run(int (*entry)(void));
struct CmAsyncPreemptSite;
int cm_rt_run_with_async_sites(int (*entry)(void), const struct CmAsyncPreemptSite* sites);
int cm_rt_run_with_policy(int (*entry)(void), const struct CmAsyncPreemptSite* sites, uint64_t asyncRequired);

// x86-64 后端在三端统一生成 SysV 调用序列。Win64 的宿主入口和系统 API
// 仍走平台 ABI，只有与生成代码互调的函数和回调使用此标记。
#if defined(_WIN32) && defined(__x86_64__)
#define CM_LANG_ABI __attribute__((sysv_abi))
#else
#define CM_LANG_ABI
#endif

// 语言程序入口。由编译器输出的目标文件定义；宿主入口包装须经
// cm_call_language_entry 调用它，以便安装 x86-64 语言上下文寄存器。
int CM_LANG_ABI cm_main(void);

// 宿主入口包装调用生成入口的桥。x86-64 上它在调用生成代码前把语言上下文
// 放进 R15，AArch64（非 Windows/Android）放进 x28；别的宿主包装如果直接
// 调用生成代码，也必须走这条桥。
int cm_call_language_entry(int (CM_LANG_ABI *entry)(void));

// thunk 入口与语言代码一样走 SysV。Win64 上未标注的函数指针默认是 ms_abi，
// 那样 cm_ffi_call 会把 slots 放进 rcx，而生成的 thunk 从 rdi 读取。
typedef void (CM_LANG_ABI *CmFfiThunk)(uint64_t*);
void CM_LANG_ABI cm_ffi_call(CmFfiThunk thunk, uint64_t* slots, int count, uint64_t arrays, const CmSrcLoc* loc);
int64_t CM_LANG_ABI cm_ffi_errno(void);

// 立即终止进程(先刷新输出)。
void CM_LANG_ABI cm_exit(int status) __attribute__((noreturn));

// ---------------------------------------------------------------------------
// 栈：序言检查与帧发布
// ---------------------------------------------------------------------------

// 函数序言：保证当前语言栈还能容纳 frameBytes。先原地扩窗，装不下就整块搬迁到更大的栈
// （复制内容 + 沿 RBP 链修正帧指针，见 document/impl/growable-stack.md）。
// 这两个入口在实现里是裸汇编跳板，把调用处的 sp/fp 交给 C++ 实现 —— 搬迁要靠它们定位帧链。
void CM_LANG_ABI cm_stack_check(uint64_t frameBytes);
void* CM_LANG_ABI cm_function_enter(uint64_t frameBytes);
// 叶子小帧省略扩栈时的入口取消观察；不跑栈检查。
void* CM_LANG_ABI cm_cancel_enter(void);
// 兼容入口：显式请求栈空间。base/nbits/bits 只为保持 ABI 形状保留，不再参与搬迁
// （生成代码不保留跨调用的栈地址，搬迁只需要帧指针链）。
void CM_LANG_ABI cm_stack_grow(uint64_t frameBytes, uintptr_t base, uint32_t nbits, const uint8_t* bits);

// GC：垃圾回收，自动查找并释放不再使用的对象。
// 发布一个帧：位图标记的字在 GC 时是精确根；搬迁时按 frame->base 平移。
// 返回的句柄交给 cm_frame_pop。nbits 为 0 时返回 NULL，cm_frame_pop(NULL) 是空操作。
void* CM_LANG_ABI cm_frame_push(uintptr_t base, uint32_t nbits, const uint8_t* bits);
void* CM_LANG_ABI cm_frame_push_values(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values);
void CM_LANG_ABI cm_var_root_register(CmVar* slot);
void CM_LANG_ABI cm_var_load(CmVar* out, const CmVar* slot);
void CM_LANG_ABI cm_var_store(CmVar* slot, uint64_t tag, uint64_t payload);
void CM_LANG_ABI cm_var_store_noatomic(CmVar* slot, uint64_t tag, uint64_t payload);
void CM_LANG_ABI cm_var_box_string(CmVar* out, const uint8_t* data, int64_t length);
void CM_LANG_ABI cm_var_unbox_string(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc);
// 动态对象（var 的 Object 载荷）：创建、读写、删除、键快照。
void* CM_LANG_ABI cm_dyn_new(void);
void CM_LANG_ABI cm_dyn_set(void* obj, const uint8_t* key, int64_t keyLen, uint64_t tag, uint64_t payload);
void CM_LANG_ABI cm_dyn_get(CmVar* out, void* obj, const uint8_t* key, int64_t keyLen, const CmSrcLoc* loc);
void CM_LANG_ABI cm_dyn_remove(void* obj, const uint8_t* key, int64_t keyLen);
void* CM_LANG_ABI cm_dyn_keys(void* obj); // 返回 string[]（ArrayObject*）
void* CM_LANG_ABI cm_dyn_values(void* obj); // 返回 var[]，插入顺序的浅值快照
// var 二元运算：两侧皆为数值类时按通常算术写回 out；失败抛 CM_ERR_VAR_TYPE。
// op：0+ 1- 2* 3/ 4% 5& 6| 7^ 8<< 9>> 10< 11<= 12> 13>= 14== 15!=；比较结果为 bool。
void CM_LANG_ABI cm_var_binop(CmVar* out, uint64_t ltag, uint64_t lpay, uint64_t rtag, uint64_t rpay,
                  int32_t op, const CmSrcLoc* loc);
void CM_LANG_ABI cm_frame_pop(void* frame);

// ---------------------------------------------------------------------------
// 安全点根定位（document/impl/safepoint.md）
// ---------------------------------------------------------------------------
//
// 阶段 1：CmStatepointDesc 可为空，表示「发布当前任务整帧位图」（与 shadeFrame
// 链等价）。I7 脏位：栈上根可见写之后必须 cm_gc_stack_dirty；发布时清脏。

typedef struct CmLocation {
    int32_t frameOffset;   // rbp 相对字节偏移（负），8 字节对齐
    uint16_t kind;         // 0 托管引用；1 string；2 栈地址；3 var；4 保留
    uint16_t slots;        // 占用槽数（string/var 为 2）
} CmLocation;

typedef struct CmStatepointDesc {
    uint32_t id;
    uint32_t count;
    const CmLocation* locations;
    uint32_t flags;        // bit0: 可安全收尾；bit1: 该点不分配
    uint32_t reserved;
} CmStatepointDesc;

// 发布当前安全点：阶段 1 忽略 desc 细项，重扫当前帧链并清 I7 脏位。
void CM_LANG_ABI cm_gc_point(const CmStatepointDesc* desc);
// 栈根可见写之后调用：本代已发布的安全点失效，收尾前必须再 cm_gc_point。
void CM_LANG_ABI cm_gc_stack_dirty(void);

// 安全点：GC 协作、抢占与取消响应都在这里发生。循环回边和长函数应插入。
void CM_LANG_ABI cm_safepoint(void);
void* CM_LANG_ABI cm_poll_address(void);

// ---------------------------------------------------------------------------
// 堆
// ---------------------------------------------------------------------------

// 分配 size 字节(已清零)。desc 描述其中哪些字是引用，可为 NULL(不含引用)。
void* CM_LANG_ABI cm_alloc(uint64_t size, const CmTypeDesc* desc);
// 分配 count 个元素的数组存储，每个元素 elemSize 字节，按 elem 位图重复扫描。
void* CM_LANG_ABI cm_alloc_array(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem);
// 同 cm_alloc_array，但溢出诊断带源码位置。生成代码使用这个入口。
void* CM_LANG_ABI cm_alloc_array_loc(uint64_t elemSize, uint64_t count,
                                      const CmTypeDesc* elem, const CmSrcLoc* loc);

// 数组对象是 {data, length, capacity, identity}(32 字节，仅 data 是引用)；下面三个函数的 elem 描述一个
// 元素里哪些字是引用，arr 描述数组对象本身。数组引用不能为空，由生成代码先检查。
// dup 与拼接只处理最外一层：元素是引用时只复制引用。
void* CM_LANG_ABI cm_array_dup(void* array, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr);
void* CM_LANG_ABI cm_array_concat(void* left, void* right, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr);

// 追加 value 到数组末尾，容量不足时翻倍扩容(容量 0 从 32 起)。value 指向 elemSize 字节的槽；
// isRef: 0=标量 1=引用 2=字符串 3=var(带类型的两槽值)。扩容保留数组对象身份，只替换其中的 data。失败时设置待处理异常。
void CM_LANG_ABI cm_array_append(void* array, const void* value, uint32_t elemSize, int isRef, const CmTypeDesc* elem,
                     const CmSrcLoc* loc);
// 返回 [lo, hi) 的共享视图，端点截到 [0, length]，固定长度且不可追加。
void* CM_LANG_ABI cm_array_slice(void* array, int64_t lo, int64_t hi, uint64_t elemSize, const CmTypeDesc* elem,
                     const CmTypeDesc* arr);
// 用 src 替换 dst 的 [lo, hi)；元素数量不同则设置待处理异常，dst 保持不变。
void CM_LANG_ABI cm_array_slice_assign(void* dst, int64_t lo, int64_t hi, void* src, uint64_t elemSize, const CmTypeDesc* elem);

// 带写屏障的引用写入与读取。堆对象字段、全局变量、数组元素都必须使用。
void CM_LANG_ABI cm_store_ref(void** slot, void* value);
void* CM_LANG_ABI cm_load_ref(void** slot);

// 注册静态区中一个引用槽为永久根(全局变量、静态字段)。
void CM_LANG_ABI cm_root_register(void** slot);

typedef void (CM_LANG_ABI *CmTaskFn)(void* arg);

// 弱引用运行时入口：handle 不是 GC 根，目标死亡后 get 返回 nullptr。
// get 返回的是裸对象指针；语言包装必须立即把它写入根槽，C/宿主调用方
// 也必须保证返回期间对象有强根。
uint64_t CM_LANG_ABI cm_weak_create(void* target);
uint64_t CM_LANG_ABI cm_weak_create_var(const CmVar* source);
void* CM_LANG_ABI cm_weak_get(uint64_t handle);
void CM_LANG_ABI cm_weak_get_var(CmVar* out, uint64_t handle);
void CM_LANG_ABI cm_weak_remove(uint64_t handle);

// 语言级终结器：目标对象注册一个由 holder 发起的一次性 finalize 任务。
// fn 是与最终化方法对应的生成任务入口。
void CM_LANG_ABI cm_finalizer_attach(void* target, CmTaskFn fn);

// 请求推进一次协作 GC；未交齐根时保留当前轮，后续由分配/调度继续推进，不进行 STW。
void CM_LANG_ABI cm_gc_collect(void);

// 内存诊断快照。live* 是 GC 堆上仍被引用的对象；span*/slot*/cache* 是
// 堆已向系统保留并可复用的容量；stack*/pool* 是调度器侧的栈与任务块池。
// RSS 还包含分配器自身的保留和代码映射，不等于这里任何一项。
typedef struct CmRuntimeStats {
    uint64_t liveObjects;
    uint64_t liveBytes;
    uint64_t targetBytes;
    uint64_t allocatedBytes;
    uint64_t markedObjects;
    uint64_t markedBytes;
    uint64_t sweepBacklog;
    uint64_t spanCount;
    uint64_t spanBytes;
    uint64_t slotBytes;
    uint64_t freeSlotBytes;
    uint64_t emptySpanBytes;
    uint64_t cacheFreeSlots;
    uint64_t cacheFreeBytes;
    uint64_t pageMapBytes;
    uint64_t roots;
    uint64_t barrierWrites;
    uint64_t assistSteps;
    uint64_t epoch;
    uint64_t phase;               // 0 空闲 1 标记 2 清扫
    uint64_t growthPercent;
    uint64_t stackSpans;
    uint64_t stackReservedBytes;
    uint64_t stackLiveBytes;
    uint64_t stackFreeBytes;
    uint64_t poolChunks;
    uint64_t poolReservedBytes;
    uint64_t poolFreeBytes;
    uint64_t tasksLive;
    uint64_t gcCycles;
    uint64_t markStartStws;
    uint64_t markStartStwFallbacks;
    uint64_t markFinishStws;
    uint64_t markFinishStwFallbacks;
    uint64_t markNanos;
    uint64_t sweepNanos;
    uint64_t minorCycles;
    uint64_t majorCycles;
    uint64_t rememberedRecorded;
    uint64_t rememberedDrained;
    uint64_t rememberedOverflowEvents;
    uint64_t rememberedForcedMajors;
    uint64_t rememberedCurrent;
    uint64_t majorFirstCycles;
    uint64_t majorExplicitCycles;
    uint64_t majorMinorLimitCycles;
    uint64_t majorMemoryLimitCycles;
    uint64_t majorRememberedOverflowCycles;
    uint64_t lastMinorPromotedObjects;
    uint64_t lastMinorCollectedObjects;
    uint64_t youngPromotedTotal;
    uint64_t youngCollectedTotal;
    uint64_t gcCpuNanos;
    uint64_t gcWorkerCpuNanos;
    uint64_t gcAssistCpuNanos;
    uint64_t gcParallelCpuNanos;
    uint64_t gcMonitorCpuNanos;
    uint64_t gcOtherCpuNanos;
    uint64_t processCpuNanos;
    uint64_t markStartStwWaitNanos;
    uint64_t markStartStwPauseNanos;
    uint64_t markStartStwMaxPauseNanos;
    uint64_t markFinishStwWaitNanos;
    uint64_t markFinishStwPauseNanos;
    uint64_t markFinishStwMaxPauseNanos;
} CmRuntimeStats;

// 一次填充完整快照。out 为空时忽略。
void CM_LANG_ABI cm_runtime_stats(CmRuntimeStats* out);
// 按字段编号读取单个值，编号见 CmStatField；未知编号返回 -1。
int64_t CM_LANG_ABI cm_runtime_stat(int64_t which);
enum {
    CM_STAT_LIVE_OBJECTS = 1, CM_STAT_LIVE_BYTES, CM_STAT_TARGET_BYTES,
    CM_STAT_ALLOCATED_BYTES, CM_STAT_MARKED_OBJECTS, CM_STAT_MARKED_BYTES,
    CM_STAT_SWEEP_BACKLOG, CM_STAT_SPAN_COUNT, CM_STAT_SPAN_BYTES,
    CM_STAT_SLOT_BYTES, CM_STAT_FREE_SLOT_BYTES, CM_STAT_EMPTY_SPAN_BYTES,
    CM_STAT_CACHE_FREE_SLOTS, CM_STAT_CACHE_FREE_BYTES, CM_STAT_PAGE_MAP_BYTES,
    CM_STAT_ROOTS, CM_STAT_BARRIER_WRITES, CM_STAT_ASSIST_STEPS,
    CM_STAT_EPOCH, CM_STAT_PHASE, CM_STAT_GROWTH_PERCENT,
    CM_STAT_STACK_SPANS, CM_STAT_STACK_RESERVED_BYTES, CM_STAT_STACK_LIVE_BYTES,
    CM_STAT_STACK_FREE_BYTES, CM_STAT_POOL_CHUNKS, CM_STAT_POOL_RESERVED_BYTES,
    CM_STAT_POOL_FREE_BYTES, CM_STAT_TASKS_LIVE,
    CM_STAT_GC_CYCLES, CM_STAT_MARK_START_STWS, CM_STAT_MARK_START_STW_FALLBACKS,
    CM_STAT_MARK_FINISH_STWS, CM_STAT_MARK_FINISH_STW_FALLBACKS,
    CM_STAT_MARK_NANOS, CM_STAT_SWEEP_NANOS,
    CM_STAT_MINOR_CYCLES, CM_STAT_MAJOR_CYCLES,
    CM_STAT_REMEMBERED_RECORDED, CM_STAT_REMEMBERED_DRAINED,
    CM_STAT_REMEMBERED_OVERFLOW_EVENTS, CM_STAT_REMEMBERED_FORCED_MAJORS,
    CM_STAT_REMEMBERED_CURRENT,
    CM_STAT_MAJOR_FIRST_CYCLES, CM_STAT_MAJOR_EXPLICIT_CYCLES,
    CM_STAT_MAJOR_MINOR_LIMIT_CYCLES, CM_STAT_MAJOR_MEMORY_LIMIT_CYCLES,
    CM_STAT_MAJOR_REMEMBERED_OVERFLOW_CYCLES,
    CM_STAT_LAST_MINOR_PROMOTED_OBJECTS, CM_STAT_LAST_MINOR_COLLECTED_OBJECTS,
    CM_STAT_YOUNG_PROMOTED_TOTAL, CM_STAT_YOUNG_COLLECTED_TOTAL,
    CM_STAT_GC_CPU_NANOS, CM_STAT_GC_WORKER_CPU_NANOS,
    CM_STAT_GC_ASSIST_CPU_NANOS, CM_STAT_GC_PARALLEL_CPU_NANOS,
    CM_STAT_GC_MONITOR_CPU_NANOS, CM_STAT_GC_OTHER_CPU_NANOS,
    CM_STAT_PROCESS_CPU_NANOS,
    CM_STAT_MARK_START_STW_WAIT_NANOS, CM_STAT_MARK_START_STW_PAUSE_NANOS,
    CM_STAT_MARK_START_STW_MAX_PAUSE_NANOS,
    CM_STAT_MARK_FINISH_STW_WAIT_NANOS, CM_STAT_MARK_FINISH_STW_PAUSE_NANOS,
    CM_STAT_MARK_FINISH_STW_MAX_PAUSE_NANOS
};

// ---------------------------------------------------------------------------
// 错误与异常
// ---------------------------------------------------------------------------

// 运行时错误：已注册标准异常类时在待处理槽留下 RuntimeError 并返回(由生成代码展开)；
// 未注册或大小溢出时输出诊断并终止进程。
void CM_LANG_ABI cm_panic(int kind, const CmSrcLoc* loc);

// 语言异常使用“待处理槽 + 调用点检查”模型：
// cm_throw 记录异常并返回，生成代码随后沿清理表退出当前函数；
// 调用点在返回后检查是否正在展开：生成代码用 cm_exc_pending_fast，
// 其它入口与运行时内部仍可用 cm_exc_pending。
void CM_LANG_ABI cm_throw(void* exception, const CmSrcLoc* loc);
void* CM_LANG_ABI cm_exc_pending(void);
// 生成代码调用点检查的快速入口。x86-64 上从保留寄存器读待处理槽，
// 没有线程局部存储查找；其它目标回退到 cm_exc_pending。
void* CM_LANG_ABI cm_exc_pending_fast(void);
// 取出并清空待处理异常。运行 defer 或 catch 之前使用，结果应放进帧内被标记的槽。
void* CM_LANG_ABI cm_exc_take(void);
// 恢复先前取出的异常(NULL 为空操作)。运行 defer 之后用它放回主异常。
// 异常对象在待处理期间由运行时持根；取出后只受帧内被标记的槽保护。
void CM_LANG_ABI cm_exc_restore(void* exception);
// 展开经过某一帧时记录调用链。
void CM_LANG_ABI cm_exc_trace(const CmSrcLoc* loc);
// catch 匹配：exception 是 type 或其派生类的实例时返回 1。取消哨兵与空值不匹配任何 catch。
int CM_LANG_ABI cm_catch_match(void* exception, const CmClassInfo* type);
// 注册内建异常类描述，供运行时构造 RuntimeError / CancelledError / TimeoutError 实例。
void CM_LANG_ABI cm_rt_set_exceptions(const CmClassInfo* runtimeErr,
                          const CmClassInfo* cancelledErr,
                          const CmClassInfo* timeoutErr);
// catch 命中并接管主异常后清空附带的次要异常诊断。
void CM_LANG_ABI cm_exc_caught(void);
// catch 接管：把主异常连同它的 GC 根移到任务 held 槽，返回同一指针。
// 此后 cm_exc_pending() 为空；catch 体内的分配由 held 槽持根，不依赖栈位图。
void* CM_LANG_ABI cm_exc_hold(void);
// 释放 held 槽。catch 正常结束或被 break/continue/return 跳过时都必须调用。
void CM_LANG_ABI cm_exc_release(void);
// defer 清理区边界：保护区内屏蔽外部取消，并在离开时按异常优先级合并主异常与清理异常。
void CM_LANG_ABI cm_defer_enter(void);
void CM_LANG_ABI cm_defer_leave(void);

// ---------------------------------------------------------------------------
// 协程、结构化并发组与取消器
// ---------------------------------------------------------------------------

// 在当前任务的隐式组(或 defer 保护组)中启动新任务 fn(arg)。
void* CM_LANG_ABI cm_go(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 为单次 await call() 启动子任务(随父任务取消传播，不进入隐式组)。
void* CM_LANG_ABI cm_go_awaited(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 在语言任务中挂起，直到 task 完成。返回 0 表示成功；返回 1 表示任务失败或取消，
// 此时异常或取消状态已写入调用者的待处理槽，生成代码应当展开。
int CM_LANG_ABI cm_await(void* task);
uint64_t CM_LANG_ABI cm_await_call_scalar(CmTaskFn fn, void* argRecord, uint64_t argBytes,
                                          uint64_t resultOffset, uint64_t resultSize,
                                          const CmSrcLoc* loc);
// 请求取消任务：它在下一个挂起点(sleep、IO 等待、await、安全点)展开。
void CM_LANG_ABI cm_task_cancel(void* task);
void CM_LANG_ABI cm_task_release(void* task);
// 任务入口函数若顶层含有 defer，先认领入口身份并在入口 defer 前收束本任务的隐式组。
int CM_LANG_ABI cm_task_claim_entry(void);
void CM_LANG_ABI cm_task_join_implicit(void);

// 结构化 await 组：cancelller 可为 NULL。绑定非法或已前置取消/零超时时在待处理槽留下异常并返回 NULL。
void* CM_LANG_ABI cm_group_begin(void* canceller, const CmSrcLoc* loc);
// 组是否已停止(兄弟失败、取消或超时)：返回 1 表示后续分支不再求值与派发。
int CM_LANG_ABI cm_group_check(void* group);
void CM_LANG_ABI cm_group_go(void* group, CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 纯标量参数的任务：参数记录在调用者栈上，派发时复制到任务控制块内联区。
// 返回的子任务令牌只在 group_wait 成功后、group_commit 前读取结果时有效。
void* CM_LANG_ABI cm_group_go_scalar(void* group, CmTaskFn fn, void* argRecord,
                                     uint64_t argBytes, const CmSrcLoc* createdAt = nullptr);
uint64_t CM_LANG_ABI cm_group_result_scalar(void* token, uint64_t resultOffset,
                                           uint64_t resultSize);
// 等待组内全部已启动任务结束；若存在子任务异常则写入待处理槽并关闭组。
void CM_LANG_ABI cm_group_wait(void* group);
// 写回接收变量前的提交点：若提交前已取消或超时，留下 CancelledError/TimeoutError 并关闭组。
void CM_LANG_ABI cm_group_commit(void* group, const CmSrcLoc* loc);
// 展开路径清理：取消并等待组内已启动任务，合并次要异常并关闭组(幂等)。
void CM_LANG_ABI cm_group_abort(void* group);
// Canceller.cancel() 内部入口。
void CM_LANG_ABI cm_canceller_cancel(void* canceller, const CmSrcLoc* loc);

// ---------------------------------------------------------------------------
// atomic 临界区与普通共享访问协调
// ---------------------------------------------------------------------------

void CM_LANG_ABI cm_atomic_begin(void);
void* CM_LANG_ABI cm_atomic_check_obj(void* obj, const CmSrcLoc* loc);
void* CM_LANG_ABI cm_atomic_load_path(void** slotAddr, const CmSrcLoc* loc);
// size: 1/2/4/8 for scalar, 16 for var (both lanes revalidated; tagged reference pinned).
void CM_LANG_ABI cm_atomic_target_scalar(void* slotAddr, uint32_t size);
void CM_LANG_ABI cm_atomic_target_array(void* arr, const CmSrcLoc* loc);
void CM_LANG_ABI cm_atomic_target_array_slot(void** slotAddr, const CmSrcLoc* loc);
// 返回 1：已获得全部目标并通过重验，进入临界区；返回 0：路径或前置值失配，需重新解析；返回 -1：已取消或出错。
int CM_LANG_ABI cm_atomic_enter(const CmSrcLoc* loc);
void CM_LANG_ABI cm_atomic_leave(void);

// isRef: 0=标量(1/2/4/8 字节), 1=引用(8 字节), 2=字符串(16 字节 {data, len}), 3=var(16 字节，载荷按标记识别引用)。
void CM_LANG_ABI cm_shared_read(const void* addr, void* outBuf, uint32_t size, int isRef);
void CM_LANG_ABI cm_shared_write(void* addr, const void* inBuf, uint32_t size, int isRef, const CmSrcLoc* loc);
int64_t CM_LANG_ABI cm_shared_array_len(void* arr, int isCap, const CmSrcLoc* loc);
void CM_LANG_ABI cm_shared_array_read(void* arr, int64_t index, void* outBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc);
void CM_LANG_ABI cm_shared_array_write(void* arr, int64_t index, const void* inBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc);

// ---------------------------------------------------------------------------
// 基础输出与字符串辅助(标准库落地前供生成代码使用)
// ---------------------------------------------------------------------------

void CM_LANG_ABI cm_print_i64(int64_t value);
void CM_LANG_ABI cm_print_u64(uint64_t value);
void CM_LANG_ABI cm_print_f64(double value);
void CM_LANG_ABI cm_print_bool(int value);
void CM_LANG_ABI cm_print_str(const uint8_t* data, int64_t length);
void CM_LANG_ABI cm_print_nl(void);

void CM_LANG_ABI cm_str_concat(CmStr* out, const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);

// 一条拼接链的片段。words 每 4 个 uint64 一组：data、length、kind、bits。
// kind 为 CM_STR_PIECE_STR 时用 data/length；其余 kind 用 bits 现场格式化。
enum {
    CM_STR_PIECE_STR = 0,
    CM_STR_PIECE_I64 = 1,
    CM_STR_PIECE_U64 = 2,
    CM_STR_PIECE_F64 = 3,
    CM_STR_PIECE_BOOL = 4,
    CM_STR_PIECE_WCHAR = 5,
};
void CM_LANG_ABI cm_str_build(CmStr* out, const uint64_t* words, int64_t n, const CmSrcLoc* loc);
// 把片段追加到已有字符串后面。baseLen 可带 ASCII 标记。
// 若 base 是堆缓冲起点且尾部容量足够，只写新字节；否则按几何容量分配新缓冲。
// 已发布快照仍按各自的旧长度读取，前缀字节不被改写。
void CM_LANG_ABI cm_str_append(CmStr* out, const uint8_t* base, int64_t baseLen,
                               const uint64_t* words, int64_t n, const CmSrcLoc* loc);
// 独占缓冲且容量足够时，把 add 直接写到已发布长度后面并更新 out。
// 成功返回 1；字面量、切片、快照、容量不足或需要分配时返回 0，由调用方走 cm_str_append。
int CM_LANG_ABI cm_str_try_append(CmStr* out, const uint8_t* base, int64_t baseLen,
                                  const uint8_t* add, int64_t addLen);
int CM_LANG_ABI cm_str_eq(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);
void CM_LANG_ABI cm_str_from_i64(CmStr* out, int64_t value);
void CM_LANG_ABI cm_str_from_u64(CmStr* out, uint64_t value);
void CM_LANG_ABI cm_str_from_f64(CmStr* out, double value);
void CM_LANG_ABI cm_str_from_bool(CmStr* out, int value);
void CM_LANG_ABI cm_str_from_wchar(CmStr* out, uint32_t codepoint);
// 按 var 的运行时种类转成文本。数值、bool、wchar、string 可以；char、null、对象、数组失败。
void CM_LANG_ABI cm_str_from_var(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc);
// 复制字节得到独立存储；空串不分配。
void CM_LANG_ABI cm_str_dup(CmStr* out, const uint8_t* data, int64_t length);
// 按码点切片 [lo, hi)：端点截到 [0, 码点数]，终点不大于起点得到空串；结果与原缓冲共享。
void CM_LANG_ABI cm_str_slice(CmStr* out, const uint8_t* data, int64_t length, int64_t lo, int64_t hi);
// 码点数量；按码点下标读取，越界或负下标返回 0；先比较码点数量再比较字节。
// @std.string 和 @std.array 的运行时入口。array 是 char 数组对象({data, length, capacity, identity})，空引用按空数组处理。
int64_t CM_LANG_ABI cm_text_check(void* array);                               // 第一个非法 UTF-8 字节的下标，合法返回 -1
// 复制已校验的 UTF-8 区间 [start,end) 生成独立 string。调用方保证区间是合法 UTF-8。
void CM_LANG_ABI cm_text_slice_valid(CmStr* out, void* array, int64_t start, int64_t end);
int64_t CM_LANG_ABI cm_bytes_index_of(void* array, int64_t begin, int64_t byte); // 从 begin 起第一个等于 byte 的下标，没有返回 -1
void CM_LANG_ABI cm_text_decode(CmStr* out, void* array, int64_t ignore);     // ignore 非零时跳过非法字节
int64_t CM_LANG_ABI cm_text_byte_length(const uint8_t* data, int64_t length);
int64_t CM_LANG_ABI cm_text_byte_at(const uint8_t* data, int64_t length, int64_t index);
// 编译器已检查范围。叶函数不得分配、挂起或触发 GC。
void CM_LANG_ABI cm_copy_utf8_bytes(uint8_t* dst, const uint8_t* src, uint64_t length);
// 按源 length 和目标 capacity 检查，允许同一数组内重叠复制。
void CM_LANG_ABI cm_bytes_append(void* src, void* dst, int64_t at, int64_t start, int64_t count, const CmSrcLoc* loc);
// 把 [data, data+length) 拷进 char[] 的下标 at。区间必须落在容量内；超出当前 length 时把 length 伸到区间末尾。
void CM_LANG_ABI cm_text_append_bytes(const uint8_t* data, int64_t length, void* array, int64_t at, const CmSrcLoc* loc);
void CM_LANG_ABI cm_text_nfc(CmStr* out, const uint8_t* data, int64_t length);
int64_t CM_LANG_ABI cm_str_length(const uint8_t* data, int64_t length);
uint32_t CM_LANG_ABI cm_str_at(const uint8_t* data, int64_t length, int64_t index);
// 从 offset 起跳过续字节，解出一个码点。产出时返回 1，并把下一轮要传入的字节偏移写入 *next。
int64_t CM_LANG_ABI cm_str_next(const uint8_t* data, int64_t length, int64_t offset, int64_t* cp, int64_t* next);
int CM_LANG_ABI cm_str_cmp(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);

// ---------------------------------------------------------------------------
// 流式 IO(标准库使用)
// ---------------------------------------------------------------------------
// 句柄是整数：0/1/2 为标准输入、输出、错误。成功返回非负数，失败返回 -errno，
// 被取消时返回 -ECANCELED 并留下取消状态(生成代码随后检查待处理异常)。
// 文本读取只产出严格有效的 UTF-8，否则返回 -EILSEQ。读取结果先留在流里，
// 由 cm_io_take 取走。同一个流同一时刻只能被一个任务使用，否则返回 -EBUSY。
// 路径与模式以(指针,长度)传入，路径不得为空或含 NUL。

// mode: r w a r+ w+ a+。返回句柄。
int64_t CM_LANG_ABI cm_io_open(const uint8_t* path, int64_t pathLength, const uint8_t* mode, int64_t modeLength);
int64_t CM_LANG_ABI cm_io_close(int64_t handle);                       // 标准流上是空操作；重复关闭返回 -EBADF
// 读一行(去掉 \n 与前面的 \r)。返回 1 表示读到一行，0 表示 EOF。
int64_t CM_LANG_ABI cm_io_read_line(int64_t handle);
// 读到 EOF 为止，返回字节数。
int64_t CM_LANG_ABI cm_io_read_all(int64_t handle);
// 最多读 count 字节，必要时多读几个字节以补全末尾的多字节字符。返回字节数，0 表示 EOF。
int64_t CM_LANG_ABI cm_io_read(int64_t handle, int64_t count);
void CM_LANG_ABI cm_io_take(CmStr* out, int64_t handle);               // 取走最近一次读取的文本
int64_t CM_LANG_ABI cm_io_write(int64_t handle, const uint8_t* data, int64_t length);  // 完整写入，返回字节数
int64_t CM_LANG_ABI cm_io_flush(int64_t handle);
// whence: 0 开头 1 当前 2 末尾。返回新位置，并清除 EOF。
int64_t CM_LANG_ABI cm_io_seek(int64_t handle, int64_t offset, int64_t whence);
// 是否已没有更多数据：缓冲为空时会等待下一次读取的结果(可被取消)。返回 1/0。
int64_t CM_LANG_ABI cm_io_eof(int64_t handle);
int64_t CM_LANG_ABI cm_io_exists(const uint8_t* path, int64_t pathLength);   // 1/0
int64_t CM_LANG_ABI cm_io_remove(const uint8_t* path, int64_t pathLength);
// 挂起当前任务 ms 毫秒，等待期间可被取消。
int64_t CM_LANG_ABI cm_io_sleep(int64_t milliseconds);
void CM_LANG_ABI cm_io_strerror(CmStr* out, int64_t code);             // code 可以是 -errno 或 errno

// 向下转换：obj 是 target 或其派生类的实例(或 NULL)时原样返回，否则 CM_ERR_BAD_CAST。
void* CM_LANG_ABI cm_cast_check(void* obj, const CmClassInfo* target, const CmSrcLoc* loc);
// 类型测试：obj 是 target 或其派生类的实例时返回 1，否则（含 NULL）返回 0。
int64_t CM_LANG_ABI cm_is_instance(void* obj, const CmClassInfo* target);

// ---------------------------------------------------------------------------
// TCP / UDP 网络(@std.net)与单调时钟(@std.time)
//
// 句柄是整数。失败时在待处理槽留下 RuntimeError、TimeoutError，或响应取消；
// 返回值 -1 或 NULL 只表示失败，生成代码应在调用后检查待处理异常。
// 期限是 cm_time_monotonic_ms() 的值，负数表示清除期限。
// ---------------------------------------------------------------------------

int64_t CM_LANG_ABI cm_time_monotonic_ms(void);

// 从操作系统熵源填充 n 字节，返回新的 char[]。n < 0 或读取失败时留下 RuntimeError 并返回 NULL。
void* CM_LANG_ABI cm_random_bytes(int64_t n);

int64_t CM_LANG_ABI cm_net_tcp_connect(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t CM_LANG_ABI cm_net_tcp_listen(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t CM_LANG_ABI cm_net_tcp_accept(int64_t listener);
int64_t CM_LANG_ABI cm_net_tcp_read_into(int64_t handle, void* bytes, int64_t offset, int64_t count);
void* CM_LANG_ABI cm_net_tcp_read(int64_t handle, int64_t count);          // 返回 char[]；空数组表示对端已关闭
int64_t CM_LANG_ABI cm_net_tcp_write(int64_t handle, void* bytes);         // 写满为止，返回字节数
int64_t CM_LANG_ABI cm_net_tcp_close_write(int64_t handle);
int64_t CM_LANG_ABI cm_net_close(int64_t handle);                          // 幂等；唤醒该套接字上的等待者
int64_t CM_LANG_ABI cm_net_local_port(int64_t handle);
void CM_LANG_ABI cm_net_remote_address(CmStr* out, int64_t handle);        // "IP:端口"，IPv6 为 "[IP]:端口"
int64_t CM_LANG_ABI cm_net_set_deadline(int64_t handle, int64_t which, int64_t milliseconds);   // which: 0 读，1 写；极大值按远期饱和

int64_t CM_LANG_ABI cm_net_udp_listen(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t CM_LANG_ABI cm_net_udp_connect(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t CM_LANG_ABI cm_net_udp_send_to(int64_t handle, const uint8_t* host, int64_t hostLength, int64_t port, void* bytes);
int64_t CM_LANG_ABI cm_net_udp_send(int64_t handle, void* bytes);
int64_t CM_LANG_ABI cm_net_udp_receive(int64_t handle, int64_t maxBytes); // 返回报文句柄
void* CM_LANG_ABI cm_net_packet_data(int64_t packet);                      // 返回 char[]
void CM_LANG_ABI cm_net_packet_host(CmStr* out, int64_t packet);
int64_t CM_LANG_ABI cm_net_packet_port(int64_t packet);
void CM_LANG_ABI cm_net_packet_free(int64_t packet);

#ifdef __cplusplus
}
#endif

#endif // 结束条件编译：cminus_runtime_cabi_h。
