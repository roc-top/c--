// MinGW 大帧会调用 ___chkstk_ms，按 OS 栈守卫页链向下探测。
// 语言栈与宿主栈是 VirtualAlloc 的独立已提交区域，底部还有 PROT_NONE，
// 探测会误触发。软件 cm_stack_check 负责溢出检测，这里改为空操作。
#if defined(_WIN32) && defined(__GNUC__)
extern "C" void ___chkstk_ms(void) {}
extern "C" void __chkstk_ms(void) {}
#endif
