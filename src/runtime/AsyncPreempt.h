#pragma once

#include <stdint.h>

// 这张表由编译器生成，完成链接和加载器重定位之后就固定不变了，运行时只读不改。
// 表项按地址从小到大排列、彼此不重叠，每项描述一段左闭右开的 PC 区间；
// 末尾以一个全零表项作为结束标记，读到它就知道表到头了。
struct CmAsyncPreemptSite {
    uintptr_t begin;
    uintptr_t end;
    uintptr_t landing;
};
