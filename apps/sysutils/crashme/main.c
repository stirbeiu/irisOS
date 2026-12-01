/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/sysutils/crashme/main.c
 * Purpose: `/System/Bin/crashme <mode>` - deliberately crash THIS process to
 *          exercise exception handling and the compositor crash dialog.
 *          Only the calling process dies; the kernel and servers are untouched.
 *
 * Licensing: MIT License.
 */

#include <iris/ipc.h>
#include <zircon/syscalls.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern zx_handle_t iris_get_system_channel(void);

static volatile int g_zero = 0;

/* Ask iris_init to panic the kernel. Needs a build packaged with IRIS_KPANIC=1. */
static int kernel_panic(void) {
    zx_handle_t ch = iris_get_system_channel();
    if (ch == ZX_HANDLE_INVALID) { puts("crashme: no system channel"); return 1; }
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_KERNEL_PANIC, 1, 0);
    if (zx_channel_write(ch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) {
        puts("crashme: failed to send request");
        return 1;
    }
    uint8_t buf[sizeof(iris_msg_hdr_t) + 16] __attribute__((aligned(8)));
    uint32_t n = 0;
    zx_signals_t obs = 0;
    zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                       zx_deadline_after(5000000000ULL), &obs);
    if (zx_channel_read(ch, 0, buf, NULL, sizeof(buf), 0, &n, NULL) == ZX_OK &&
        n >= sizeof(iris_msg_hdr_t)) {
        const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)buf;
        if (rep->status == ZX_ERR_ACCESS_DENIED)
            puts("crashme: refused - rebuild with IRIS_KPANIC=1 ./iris build <arch>");
        else
            printf("crashme: init replied status %d\n", (int)rep->status);
        return 1;
    }
    puts("crashme: no reply (kernel panic pending?)");
    return 0;
}

static int recurse(int depth) {
    volatile char pad[4096];
    pad[0] = (char)depth;
    if (g_zero == 0) return recurse(depth + 1) + pad[0]; /* g_zero is always 0 */
    return pad[0];
}

static int usage(void) {
    puts("usage: crashme <mode>\n"
         "  null    write to address 0 (page fault)\n"
         "  trap    execute a trap instruction (illegal instruction)\n"
         "  div0    integer divide by zero (x86_64 only; AArch64 returns 0)\n"
         "  stack   unbounded recursion (stack overflow)\n"
         "  abort   abort()\n"
         "  kernel  panic the KERNEL (needs image built with IRIS_KPANIC=1)");
    return 1;
}

int main(int argc, char** argv) {
    if (argc != 2) return usage();
    const char* m = argv[1];
    printf("crashme: crashing on purpose (%s)...\n", m);
    fflush(stdout);

    if (!strcmp(m, "null")) {
        *(volatile int*)0 = 42;
    } else if (!strcmp(m, "trap")) {
        __builtin_trap();
    } else if (!strcmp(m, "div0")) {
        printf("%d\n", 1 / g_zero);
    } else if (!strcmp(m, "stack")) {
        return recurse(0);
    } else if (!strcmp(m, "kernel")) {
        return kernel_panic();
    } else if (!strcmp(m, "abort")) {
        abort();
    } else {
        return usage();
    }
    return 0;
}
