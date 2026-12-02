/*
 * irisOS - TinyCC AArch64 I-Cache Flush Helper
 *
 * File: apps/cc/tcc_rt_compat.c
 * Purpose: Provides __clear_cache(begin, end) for TinyCC on AArch64.
 *
 * Licensing: MIT License.
 */

#include <stdint.h>

void __clear_cache(void* begin, void* end) {
#if defined(__aarch64__)
    uintptr_t s = (uintptr_t)begin & ~(uintptr_t)63u;
    uintptr_t e = (uintptr_t)end;
    for (uintptr_t p = s; p < e; p += 64u) {
        __asm__ volatile("dc cvau, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" : : : "memory");
    for (uintptr_t p = s; p < e; p += 64u) {
        __asm__ volatile("ic ivau, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" : : : "memory");
#else
    (void)begin;
    (void)end;
#endif
}
