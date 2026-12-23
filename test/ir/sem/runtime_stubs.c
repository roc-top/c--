/* 最小运行时桩：让生成的 IR 能真正链接并运行，用于验证语义正确性。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef struct { char* data; int64_t len; } Str;

void* cm_alloc(uint64_t size, void* desc) { (void)desc; return calloc(1, size ? size : 1); }
void* cm_alloc_array(uint64_t elem, uint64_t count, void* desc) { (void)desc; return calloc(count ? count : 1, elem ? elem : 1); }
void* cm_alloc_array_loc(uint64_t elem, uint64_t count, void* desc, void* loc) { (void)desc; (void)loc; return calloc(count ? count : 1, elem ? elem : 1); }
void cm_panic(int32_t kind, void* loc) { (void)loc; fprintf(stderr, "panic kind=%d\n", kind); exit(70); }

/* 函数入口协作点。桩里没有语言栈，也没有待处理异常：直接返回空。 */
void cm_stack_check(uint64_t frameBytes) { (void)frameBytes; }
void* cm_function_enter(uint64_t frameBytes) { (void)frameBytes; return 0; }
void* cm_cancel_enter(void) { return 0; }
void* cm_exc_pending_fast(void) { return 0; }

/* 类描述的前缀：与 runtime_cabi.h 的 CmTypeDesc / CmClassInfo 同布局。 */
typedef struct { uint32_t nbits; uint32_t reserved; const uint8_t* bits; } StubTypeDesc;
typedef struct StubClassInfo {
    StubTypeDesc layout;
    const struct StubClassInfo* base;
    uint32_t id;
    uint32_t reserved;
    const char* name;
} StubClassInfo;

void* cm_cast_check(void* obj, const StubClassInfo* target, void* loc) {
    (void)loc;
    if (!obj) return obj;
    const StubClassInfo* actual = *(const StubClassInfo* const*)obj;
    for (; actual; actual = actual->base) if (actual == target) return obj;
    fprintf(stderr, "bad cast to %s\n", target && target->name ? target->name : "?");
    exit(71);
    return 0;
}

int64_t cm_is_instance(void* obj, const StubClassInfo* target) {
    if (!obj || !target) return 0;
    const StubClassInfo* actual = *(const StubClassInfo* const*)obj;
    for (; actual; actual = actual->base) if (actual == target) return 1;
    return 0;
}
void cm_print_str(const char* s, int64_t n) { if (s) fwrite(s, 1, (size_t)n, stdout); }
void cm_print_nl(void) { fputc('\n', stdout); }

int64_t cm_str_length(const char* s, int64_t n);   /* 下面定义，cm_str_cmp 先用 */

int32_t cm_str_eq(const char* a, int64_t an, const char* b, int64_t bn) {
    if (an != bn) return 0;
    if (an == 0) return 1;
    return memcmp(a, b, (size_t)an) == 0;
}
int32_t cm_str_cmp(const char* a, int64_t an, const char* b, int64_t bn) {
    // 先比码点数，再比公共前缀字节，与 runtime_cabi 的 cm_str_cmp 一致。
    int64_t ca = cm_str_length(a, an), cb = cm_str_length(b, bn);
    if (ca != cb) return ca < cb ? -1 : 1;
    int64_t common = an < bn ? an : bn;
    int r = common > 0 ? memcmp(a, b, (size_t)common) : 0;
    if (r) return r < 0 ? -1 : 1;
    return an == bn ? 0 : (an < bn ? -1 : 1);
}
int64_t cm_str_length(const char* s, int64_t n) {
    // 按 UTF-8 前导字节数码点：continuation 字节（10xxxxxx）不计。
    // 必须与 src/runtime/cabi/runtime_cabi.cpp 的 cm_str_length 一致，
    // 否则非 ASCII 用例会在桩上给出错误的 .length。
    int64_t count = 0;
    for (int64_t i = 0; i < n; ++i) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) ++count;
    }
    return count;
}
static int64_t stub_untag_len(int64_t stored) {
    if (stored > 0) return stored;
    if (stored == 0) return 0;
    return stored & 0x7fffffffffffffffLL;
}

int32_t cm_str_try_append(Str* out, const char* base, int64_t baseLen,
                          const char* add, int64_t addLen) {
    (void)out; (void)base; (void)baseLen; (void)add; (void)addLen;
    return 0;
}

void cm_str_append(Str* out, const char* base, int64_t baseLen,
                   const uint64_t* words, int64_t n, const void* loc) {
    int64_t oldLen = stub_untag_len(baseLen);
    int64_t add = 0;
    int64_t i;
    (void)loc;
    if (oldLen < 0) oldLen = 0;
    for (i = 0; i < n; ++i) {
        const uint64_t* w = words + i * 4;
        if (w[2] == 0 && w[0] && (int64_t)w[1] > 0) add += (int64_t)w[1];
    }
    if (oldLen + add <= 0) { out->data = NULL; out->len = 0; return; }
    out->data = (char*)malloc((size_t)(oldLen + add) + 1);
    if (oldLen > 0 && base) memcpy(out->data, base, (size_t)oldLen);
    {
        int64_t at = oldLen;
        for (i = 0; i < n; ++i) {
            const uint64_t* w = words + i * 4;
            int64_t len = (int64_t)w[1];
            if (w[2] != 0 || !w[0] || len <= 0) continue;
            memcpy(out->data + at, (const void*)(uintptr_t)w[0], (size_t)len);
            at += len;
        }
    }
    out->data[oldLen + add] = 0;
    out->len = oldLen + add;
}

void cm_str_build(Str* out, const uint64_t* words, int64_t n, const void* loc) {
    cm_str_append(out, NULL, 0, words, n, loc);
}

void cm_str_concat(Str* out, const char* a, int64_t an, const char* b, int64_t bn) {
    out->data = malloc((size_t)(an + bn) + 1);
    if (an) memcpy(out->data, a, (size_t)an);
    if (bn) memcpy(out->data + an, b, (size_t)bn);
    out->data[an + bn] = 0;
    out->len = an + bn;
}
void cm_str_from_i64(Str* out, int64_t v) {
    char buf[32]; int n = snprintf(buf, sizeof buf, "%lld", (long long)v);
    out->data = strdup(buf); out->len = n;
}
void cm_str_from_u64(Str* out, uint64_t v) {
    char buf[32]; int n = snprintf(buf, sizeof buf, "%llu", (unsigned long long)v);
    out->data = strdup(buf); out->len = n;
}
void cm_str_from_f64(Str* out, double v) {
    char buf[64]; int n = snprintf(buf, sizeof buf, "%g", v);
    out->data = strdup(buf); out->len = n;
}
void cm_str_from_bool(Str* out, int32_t v) {
    const char* s = v ? "true" : "false";
    out->data = strdup(s); out->len = (int64_t)strlen(s);
}
void cm_str_from_wchar(Str* out, int32_t cp) {
    char buf[8]; int n = 0;
    if (cp < 0x80) { buf[n++] = (char)cp; }
    else if (cp < 0x800) { buf[n++] = (char)(0xC0|(cp>>6)); buf[n++] = (char)(0x80|(cp&0x3F)); }
    else { buf[n++] = (char)(0xE0|(cp>>12)); buf[n++] = (char)(0x80|((cp>>6)&0x3F)); buf[n++] = (char)(0x80|(cp&0x3F)); }
    out->data = malloc((size_t)n); memcpy(out->data, buf, (size_t)n); out->len = n;
}
void cm_str_dup(Str* out, const char* s, int64_t n) {
    out->data = malloc((size_t)n + 1); if (n) memcpy(out->data, s, (size_t)n);
    out->data[n] = 0; out->len = n;
}

/* 真正的入口是 cm_main（运行时负责调用）；测试桩直接转发。 */
int32_t cm_main(void);
int main(void) { return cm_main(); }

/* 数组：对象是 { data, length, capacity }，ABI 与 runtime_cabi.h 一致。 */
typedef struct { void* data; int64_t len; int64_t cap; uintptr_t view; } Arr;

void* cm_array_dup(void* array, uint64_t elemSize, const void* elem, const void* arrDesc) {
    (void)elem; (void)arrDesc;
    Arr* src = (Arr*)array;
    Arr* out = (Arr*)calloc(1, sizeof(Arr));
    out->len = src->len;
    out->cap = src->len;
    out->data = malloc((size_t)(src->len * (int64_t)elemSize) + 1);
    if (src->len) memcpy(out->data, src->data, (size_t)(src->len * (int64_t)elemSize));
    return out;
}

void* cm_array_slice(void* array, int64_t lo, int64_t hi, uint64_t elemSize,
                     const void* elem, const void* arrDesc) {
    (void)elem; (void)arrDesc;
    Arr* src = (Arr*)array;
    if (lo < 0) lo = 0;
    if (lo > src->len) lo = src->len;
    if (hi > src->len) hi = src->len;
    if (hi < lo) hi = lo;
    Arr* out = (Arr*)calloc(1, sizeof(Arr));
    out->len = hi - lo;
    out->cap = out->len;
    out->view = 1;
    if (out->len) out->data = (char*)src->data + lo * (int64_t)elemSize;
    return out;
}

void cm_array_append(void* array, const void* value, uint32_t elemSize, int isRef,
                     const void* elem, const void* arrDesc) {
    (void)isRef; (void)elem; (void)arrDesc;
    Arr* a = (Arr*)array;
    if (a->view) cm_panic(1, NULL);
    if (a->len + 1 > a->cap) {
        int64_t ncap = a->cap ? a->cap * 2 : 4;
        // Existing slices retain the previous buffer for the lifetime of this non-GC stub.
        void* fresh = calloc((size_t)ncap, (size_t)elemSize);
        if (a->len) memcpy(fresh, a->data, (size_t)a->len * elemSize);
        a->data = fresh;
        a->cap = ncap;
    }
    memcpy((char*)a->data + a->len * (int64_t)elemSize, value, elemSize);
    a->len = a->len + 1;
}

void cm_array_slice_assign(void* dst, int64_t lo, int64_t hi, void* src,
                           uint64_t elemSize, const void* elem) {
    (void)elem;
    Arr* d = (Arr*)dst;
    Arr* s = (Arr*)src;
    int64_t n = hi - lo;
    if (n > s->len) n = s->len;
    if (n <= 0) return;
    memmove((char*)d->data + lo * (int64_t)elemSize, s->data, (size_t)(n * (int64_t)elemSize));
}

int64_t cm_str_at(const char* s, int64_t n, int64_t i) {
    // 按码点下标取 U+ 码点，与 runtime_cabi 的 cm_str_at 语义一致。
    if (i < 0) return 0;
    int64_t seen = -1;
    for (int64_t k = 0; k < n; ++k) {
        unsigned char b = (unsigned char)s[k];
        if ((b & 0xC0) == 0x80) continue;
        if (++seen != i) continue;
        int extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
        uint32_t cp = extra == 0 ? b : (uint32_t)(b & (0x3F >> extra));
        for (int m = 1; m <= extra && k + m < n; ++m)
            cp = (cp << 6) | ((unsigned char)s[k + m] & 0x3F);
        return (int64_t)cp;
    }
    return 0;
}
void cm_str_slice(Str* out, const char* s, int64_t n, int64_t lo, int64_t hi) {
    // 码点下标 -> 字节偏移；端点截到 [0, 码点数]，反向给空串。
    // 返回的是原缓冲的内部指针（不复制），与 runtime_cabi 一致。
    if (lo < 0) lo = 0;
    if (hi < 0) hi = 0;
    out->data = NULL;
    out->len = 0;
    if (n <= 0 || hi <= lo) return;
    int64_t startByte = n, endByte = n, index = 0;
    for (int64_t k = 0; k < n; ++k) {
        if (((unsigned char)s[k] & 0xC0) == 0x80) continue;
        if (index == lo) startByte = k;
        if (index == hi) { endByte = k; break; }
        ++index;
    }
    if (lo >= index && startByte == n) return;
    if (endByte <= startByte) return;
    out->data = (char*)s + startByte;
    out->len = endByte - startByte;
}
