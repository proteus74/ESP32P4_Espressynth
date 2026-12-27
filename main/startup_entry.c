#include "esp32p4/rom/cache.h"
#include "esp_attr.h"

void call_start_cpu0(void);

// Entry point of the app instead of ESP-IDF's call_start_cpu0() (see "-e" in CMakeLists.txt).
//
// On chip revisions before v3 the app is loaded over the first part of the bootloader's code, and nobody empties
// the L1 instruction cache afterwards. Whatever the app puts there and calls early runs the bootloader's old
// instructions if that cache line is still in place: the board then hangs before app_main() until the bootloader's
// watchdog resets it, in an endless loop. Which function gets hit depends on the link layout, so any build can.
//
// The section keeps this function next to the vector table, far below the addresses the bootloader ran from.
__attribute__((section(".exception_vectors.text"), noreturn, used)) void app_start_cpu0(void)
{
    Cache_Invalidate_All(CACHE_MAP_L1_ICACHE_MASK);
    __asm__ volatile("fence.i");
    call_start_cpu0();
    __builtin_unreachable();
}
