// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
// runtime_cabi.h：编译产物与运行时之间的稳定 C ABI 声明
// 编译产物与运行时之间的稳定 C ABI。
//
// 生成的机器码只能调用本文件声明的函数，不能依赖 Runtime.h 中的 C++ 类型。
// 约定见 design/frame-layout.md。所有函数使用目标平台的 C 调用约定。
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

// 类描述(对象 word 0 指向它)，见 design/frame-layout.md。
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

// 语言程序入口。由编译器输出的目标文件定义，运行时库中的 main 调用它。
int cm_main(void);

// 立即终止进程(先刷新输出)。
void cm_exit(int status) __attribute__((noreturn));

// ---------------------------------------------------------------------------
// 栈：序言检查与帧发布
// ---------------------------------------------------------------------------

// 函数序言：保证当前语言栈还能容纳 frameBytes。必要时把栈复制到更大的块上。
// base/nbits/bits 描述调用者此刻已存在的帧(没有则传 0)，增长时据此改写其中的栈内指针。
void cm_stack_check(uint64_t frameBytes);
void* cm_function_enter(uint64_t frameBytes);
void cm_stack_grow(uint64_t frameBytes, uintptr_t base, uint32_t nbits, const uint8_t* bits);

// GC：垃圾回收，自动查找并释放不再使用的对象。
// 发布一个帧：位图标记的字在 GC 时是精确根，栈增长时会被改写。
// 返回的句柄交给 cm_frame_pop。nbits 为 0 时返回 NULL，cm_frame_pop(NULL) 是空操作。
void* cm_frame_push(uintptr_t base, uint32_t nbits, const uint8_t* bits);
void* cm_frame_push_values(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values);
void cm_var_root_register(CmVar* slot);
void cm_var_load(CmVar* out, const CmVar* slot);
void cm_var_store(CmVar* slot, uint64_t tag, uint64_t payload);
void cm_var_box_string(CmVar* out, const uint8_t* data, int64_t length);
void cm_var_unbox_string(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc);
void cm_frame_pop(void* frame);

// 安全点：GC 停世界、抢占与取消响应都在这里发生。循环回边和长函数应插入。
void cm_safepoint(void);
void* cm_poll_address(void);

// ---------------------------------------------------------------------------
// 堆
// ---------------------------------------------------------------------------

// 分配 size 字节(已清零)。desc 描述其中哪些字是引用，可为 NULL(不含引用)。
void* cm_alloc(uint64_t size, const CmTypeDesc* desc);
// 分配 count 个元素的数组存储，每个元素 elemSize 字节，按 elem 位图重复扫描。
void* cm_alloc_array(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem);

// 数组对象是 {data, length, capacity}(24 字节，data 是引用)；下面三个函数的 elem 描述一个
// 元素里哪些字是引用，arr 描述数组对象本身。数组引用不能为空，由生成代码先检查。
// dup 与拼接只处理最外一层：元素是引用时只复制引用。
void* cm_array_dup(void* array, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr);
void* cm_array_concat(void* left, void* right, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr);

// 追加 value 到数组末尾，容量不足时翻倍扩容(容量 0 从 32 起)。value 指向 elemSize 字节的槽；
// isRef: 0=标量 1=引用 2=字符串 3=var(带类型的两槽值)。扩容保留数组对象身份，只替换其中的 data。失败时设置待处理异常。
void cm_array_append(void* array, const void* value, uint32_t elemSize, int isRef, const CmTypeDesc* elem,
                     const CmSrcLoc* loc);
// 返回 [lo, hi) 的新数组(端点截到 [0, length])。
void* cm_array_slice(void* array, int64_t lo, int64_t hi, uint64_t elemSize, const CmTypeDesc* elem,
                     const CmTypeDesc* arr);
// 用 src 替换 dst 的 [lo, hi)；元素数量不同则设置待处理异常，dst 保持不变。
void cm_array_slice_assign(void* dst, int64_t lo, int64_t hi, void* src, uint64_t elemSize, const CmTypeDesc* elem);

// 带写屏障的引用写入与读取。堆对象字段、全局变量、数组元素都必须使用。
void cm_store_ref(void** slot, void* value);
void* cm_load_ref(void** slot);

// 注册静态区中一个引用槽为永久根(全局变量、静态字段)。
void cm_root_register(void** slot);

void cm_gc_collect(void);

// ---------------------------------------------------------------------------
// 错误与异常
// ---------------------------------------------------------------------------

// 运行时错误：已注册标准异常类时在待处理槽留下 RuntimeError 并返回(由生成代码展开)；
// 未注册或大小溢出时输出诊断并终止进程。
void cm_panic(int kind, const CmSrcLoc* loc);

// 语言异常使用“待处理槽 + 调用点检查”模型：
// cm_throw 记录异常并返回，生成代码随后沿清理表退出当前函数；
// 调用点在返回后用 cm_exc_pending 检查是否正在展开。
void cm_throw(void* exception, const CmSrcLoc* loc);
void* cm_exc_pending(void);
// 取出并清空待处理异常。运行 defer 或 catch 之前使用，结果应放进帧内被标记的槽。
void* cm_exc_take(void);
// 恢复先前取出的异常(NULL 为空操作)。运行 defer 之后用它放回主异常。
// 异常对象在待处理期间由运行时持根；取出后只受帧内被标记的槽保护。
void cm_exc_restore(void* exception);
// 展开经过某一帧时记录调用链。
void cm_exc_trace(const CmSrcLoc* loc);
// catch 匹配：exception 是 type 或其派生类的实例时返回 1。取消哨兵与空值不匹配任何 catch。
int cm_catch_match(void* exception, const CmClassInfo* type);
// 注册内建异常类描述，供运行时构造 RuntimeError / CancelledError / TimeoutError 实例。
void cm_rt_set_exceptions(const CmClassInfo* runtimeErr,
                          const CmClassInfo* cancelledErr,
                          const CmClassInfo* timeoutErr);
// catch 命中并接管主异常后清空附带的次要异常诊断。
void cm_exc_caught(void);
// defer 清理区边界：保护区内屏蔽外部取消，并在离开时按异常优先级合并主异常与清理异常。
void cm_defer_enter(void);
void cm_defer_leave(void);

// ---------------------------------------------------------------------------
// 协程、结构化并发组与取消器
// ---------------------------------------------------------------------------

typedef void (*CmTaskFn)(void* arg);
// 在当前任务的隐式组(或 defer 保护组)中启动新任务 fn(arg)。
void* cm_go(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 为单次 await call() 启动子任务(随父任务取消传播，不进入隐式组)。
void* cm_go_awaited(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 在语言任务中挂起，直到 task 完成。返回 0 表示成功；返回 1 表示任务失败或取消，
// 此时异常或取消状态已写入调用者的待处理槽，生成代码应当展开。
int cm_await(void* task);
// 请求取消任务：它在下一个挂起点(sleep、IO 等待、await、安全点)展开。
void cm_task_cancel(void* task);
void cm_task_release(void* task);
// 任务入口函数若顶层含有 defer，先认领入口身份并在入口 defer 前收束本任务的隐式组。
int cm_task_claim_entry(void);
void cm_task_join_implicit(void);

// 结构化 await 组：cancelller 可为 NULL。绑定非法或已前置取消/零超时时在待处理槽留下异常并返回 NULL。
void* cm_group_begin(void* canceller, const CmSrcLoc* loc);
// 组是否已停止(兄弟失败、取消或超时)：返回 1 表示后续分支不再求值与派发。
int cm_group_check(void* group);
void cm_group_go(void* group, CmTaskFn fn, void* arg, const CmSrcLoc* createdAt = nullptr);
// 等待组内全部已启动任务结束；若存在子任务异常则写入待处理槽并关闭组。
void cm_group_wait(void* group);
// 写回接收变量前的提交点：若提交前已取消或超时，留下 CancelledError/TimeoutError 并关闭组。
void cm_group_commit(void* group, const CmSrcLoc* loc);
// 展开路径清理：取消并等待组内已启动任务，合并次要异常并关闭组(幂等)。
void cm_group_abort(void* group);
// Canceller.cancel() 内部入口。
void cm_canceller_cancel(void* canceller, const CmSrcLoc* loc);

// ---------------------------------------------------------------------------
// atomic 临界区与普通共享访问协调
// ---------------------------------------------------------------------------

void cm_atomic_begin(void);
void* cm_atomic_check_obj(void* obj, const CmSrcLoc* loc);
void* cm_atomic_load_path(void** slotAddr, const CmSrcLoc* loc);
// size: 1/2/4/8 for scalar, 16 for var (both lanes revalidated; tagged reference pinned).
void cm_atomic_target_scalar(void* slotAddr, uint32_t size);
void cm_atomic_target_array(void* arr, const CmSrcLoc* loc);
void cm_atomic_target_array_slot(void** slotAddr, const CmSrcLoc* loc);
// 返回 1：已获得全部目标并通过重验，进入临界区；返回 0：路径或前置值失配，需重新解析；返回 -1：已取消或出错。
int cm_atomic_enter(const CmSrcLoc* loc);
void cm_atomic_leave(void);

// isRef: 0=标量(1/2/4/8 字节), 1=引用(8 字节), 2=字符串(16 字节 {data, len}), 3=var(16 字节，载荷按标记识别引用)。
void cm_shared_read(const void* addr, void* outBuf, uint32_t size, int isRef);
void cm_shared_write(void* addr, const void* inBuf, uint32_t size, int isRef, const CmSrcLoc* loc);
int64_t cm_shared_array_len(void* arr, int isCap, const CmSrcLoc* loc);
void cm_shared_array_read(void* arr, int64_t index, void* outBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc);
void cm_shared_array_write(void* arr, int64_t index, const void* inBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc);

// ---------------------------------------------------------------------------
// 基础输出与字符串辅助(标准库落地前供生成代码使用)
// ---------------------------------------------------------------------------

void cm_print_i64(int64_t value);
void cm_print_u64(uint64_t value);
void cm_print_f64(double value);
void cm_print_bool(int value);
void cm_print_str(const uint8_t* data, int64_t length);
void cm_print_nl(void);

void cm_str_concat(CmStr* out, const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);
int cm_str_eq(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);
void cm_str_from_i64(CmStr* out, int64_t value);
void cm_str_from_u64(CmStr* out, uint64_t value);
void cm_str_from_f64(CmStr* out, double value);
void cm_str_from_bool(CmStr* out, int value);
void cm_str_from_wchar(CmStr* out, uint32_t codepoint);
// 复制字节得到独立存储；空串不分配。
void cm_str_dup(CmStr* out, const uint8_t* data, int64_t length);
// 按码点切片 [lo, hi)：端点截到 [0, 码点数]，终点不大于起点得到空串；结果与原缓冲共享。
void cm_str_slice(CmStr* out, const uint8_t* data, int64_t length, int64_t lo, int64_t hi);
// 码点数量；按码点下标读取，越界或负下标返回 0；先比较码点数量再比较字节。
// @std.text 的运行时入口。array 是 char 数组对象({data, length, capacity})，空引用按空数组处理。
int64_t cm_text_check(void* array);                               // 第一个非法 UTF-8 字节的下标，合法返回 -1
int64_t cm_bytes_index_of(void* array, int64_t begin, int64_t byte); // 从 begin 起第一个等于 byte 的下标，没有返回 -1
void cm_text_decode(CmStr* out, void* array, int64_t ignore);     // ignore 非零时跳过非法字节
int64_t cm_text_byte_length(const uint8_t* data, int64_t length);
int64_t cm_text_byte_at(const uint8_t* data, int64_t length, int64_t index);
void cm_text_nfc(CmStr* out, const uint8_t* data, int64_t length);
int64_t cm_str_length(const uint8_t* data, int64_t length);
uint32_t cm_str_at(const uint8_t* data, int64_t length, int64_t index);
int cm_str_cmp(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen);

// ---------------------------------------------------------------------------
// 流式 IO(标准库使用)
// ---------------------------------------------------------------------------
// 句柄是整数：0/1/2 为标准输入、输出、错误。成功返回非负数，失败返回 -errno，
// 被取消时返回 -ECANCELED 并留下取消状态(生成代码随后检查待处理异常)。
// 文本读取只产出严格有效的 UTF-8，否则返回 -EILSEQ。读取结果先留在流里，
// 由 cm_io_take 取走。同一个流同一时刻只能被一个任务使用，否则返回 -EBUSY。
// 路径与模式以(指针,长度)传入，路径不得为空或含 NUL。

// mode: r w a r+ w+ a+。返回句柄。
int64_t cm_io_open(const uint8_t* path, int64_t pathLength, const uint8_t* mode, int64_t modeLength);
int64_t cm_io_close(int64_t handle);                       // 标准流上是空操作；重复关闭返回 -EBADF
// 读一行(去掉 \n 与前面的 \r)。返回 1 表示读到一行，0 表示 EOF。
int64_t cm_io_read_line(int64_t handle);
// 读到 EOF 为止，返回字节数。
int64_t cm_io_read_all(int64_t handle);
// 最多读 count 字节，必要时多读几个字节以补全末尾的多字节字符。返回字节数，0 表示 EOF。
int64_t cm_io_read(int64_t handle, int64_t count);
void cm_io_take(CmStr* out, int64_t handle);               // 取走最近一次读取的文本
int64_t cm_io_write(int64_t handle, const uint8_t* data, int64_t length);  // 完整写入，返回字节数
int64_t cm_io_flush(int64_t handle);
// whence: 0 开头 1 当前 2 末尾。返回新位置，并清除 EOF。
int64_t cm_io_seek(int64_t handle, int64_t offset, int64_t whence);
// 是否已没有更多数据：缓冲为空时会等待下一次读取的结果(可被取消)。返回 1/0。
int64_t cm_io_eof(int64_t handle);
int64_t cm_io_exists(const uint8_t* path, int64_t pathLength);   // 1/0
int64_t cm_io_remove(const uint8_t* path, int64_t pathLength);
// 挂起当前任务 ms 毫秒，等待期间可被取消。
int64_t cm_io_sleep(int64_t milliseconds);
void cm_io_strerror(CmStr* out, int64_t code);             // code 可以是 -errno 或 errno

// 向下转换：obj 是 target 或其派生类的实例(或 NULL)时原样返回，否则 CM_ERR_BAD_CAST。
void* cm_cast_check(void* obj, const CmClassInfo* target, const CmSrcLoc* loc);

// ---------------------------------------------------------------------------
// TCP / UDP 网络(@std.net)与单调时钟(@std.time)
//
// 句柄是整数。失败时在待处理槽留下 RuntimeError、TimeoutError，或响应取消；
// 返回值 -1 或 NULL 只表示失败，生成代码应在调用后检查待处理异常。
// 期限是 cm_time_monotonic_ms() 的值，负数表示清除期限。
// ---------------------------------------------------------------------------

int64_t cm_time_monotonic_ms(void);

// 从操作系统熵源填充 n 字节，返回新的 char[]。n < 0 或读取失败时留下 RuntimeError 并返回 NULL。
void* cm_random_bytes(int64_t n);

int64_t cm_net_tcp_connect(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t cm_net_tcp_listen(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t cm_net_tcp_accept(int64_t listener);
int64_t cm_net_tcp_read_into(int64_t handle, void* bytes, int64_t offset, int64_t count);
void* cm_net_tcp_read(int64_t handle, int64_t count);          // 返回 char[]；空数组表示对端已关闭
int64_t cm_net_tcp_write(int64_t handle, void* bytes);         // 写满为止，返回字节数
int64_t cm_net_tcp_close_write(int64_t handle);
int64_t cm_net_close(int64_t handle);                          // 幂等；唤醒该套接字上的等待者
int64_t cm_net_local_port(int64_t handle);
void cm_net_remote_address(CmStr* out, int64_t handle);        // "IP:端口"，IPv6 为 "[IP]:端口"
int64_t cm_net_set_deadline(int64_t handle, int64_t which, int64_t milliseconds);   // which: 0 读，1 写

int64_t cm_net_udp_listen(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t cm_net_udp_connect(const uint8_t* host, int64_t hostLength, int64_t port);
int64_t cm_net_udp_send_to(int64_t handle, const uint8_t* host, int64_t hostLength, int64_t port, void* bytes);
int64_t cm_net_udp_send(int64_t handle, void* bytes);
int64_t cm_net_udp_receive(int64_t handle, int64_t maxBytes); // 返回报文句柄
void* cm_net_packet_data(int64_t packet);                      // 返回 char[]
void cm_net_packet_host(CmStr* out, int64_t packet);
int64_t cm_net_packet_port(int64_t packet);
void cm_net_packet_free(int64_t packet);

#ifdef __cplusplus
}
#endif

#endif // 结束条件编译：cminus_runtime_cabi_h。
