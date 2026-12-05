// Compatibility defaults are intentionally separate from runtime_main.cpp.
// The anchor pulls this archive member in even for older generated objects.
#include "../AsyncPreempt.h"

extern "C" const CmAsyncPreemptSite cm_async_sites[] __attribute__((weak)) = {{0, 0, 0}};
extern "C" const volatile uint64_t cm_async_required __attribute__((weak)) = 0;
extern "C" void cm_async_defaults_link(void) {}
