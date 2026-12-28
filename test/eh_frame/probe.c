// 供 C-- 测试调用的宿主展开探针。_Unwind_Backtrace 只走每帧的 CFI：
// 缺 FDE 或 CFA/返回地址规则错误时帧数会断链或重复。
#include <unwind.h>

static int eh_unwind_frames;

static _Unwind_Reason_Code eh_unwind_cb(struct _Unwind_Context *ctx, void *arg) {
    (void)ctx;
    (void)arg;
    ++eh_unwind_frames;
    return eh_unwind_frames >= 4096 ? _URC_END_OF_STACK : _URC_NO_REASON;
}

int eh_unwind_count(void) {
    eh_unwind_frames = 0;
    _Unwind_Backtrace(eh_unwind_cb, 0);
    return eh_unwind_frames;
}

void eh_unwind_break(void) {
}
