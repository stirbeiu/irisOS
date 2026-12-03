/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/init/src/main.c
 * Purpose: Initial userspace bootstrap supervisor (first Ring 3 process spawned by userboot).
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>

#include <zircon/types.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/log.h>
#include <zircon/syscalls/object.h>
#include <zircon/syscalls/port.h>
#include <zircon/syscalls/system.h>
#include <zircon/syscalls/resource.h>

#ifndef ZX_IOMMU_TYPE_DUMMY
#define ZX_IOMMU_TYPE_DUMMY 0
typedef struct { uint8_t reserved; } zx_iommu_desc_dummy_t;
#endif

#include <iris/ipc.h>
#include <iris/pci.h>
#include <servers/drivers/pci/pci.h>

#ifndef PA_FD
#define PA_FD 0x30u
#endif
#ifndef PA_NS_DIR
#define PA_NS_DIR 0x20u
#endif

#define BOOTFS_MAGIC 0xa56d3ff9u
#define PAGE_SIZE    4096ULL
#define PAGE_MASK    (~(PAGE_SIZE - 1ULL))
#define IRIS_BOOTSTRAP_MAX_HANDLES 64
#define IRIS_BOOTSTRAP_MSG_BYTES   4096

#ifndef ZX_SEC
#define ZX_SEC(n) ((zx_duration_t)(n) * 1000000000ULL)
#endif

#if defined(__x86_64__)
#define IRIS_ARCH_NAME "x86_64"
#elif defined(__aarch64__)
#define IRIS_ARCH_NAME "aarch64"
#else
#define IRIS_ARCH_NAME "unknown"
#endif

/*
 * System Node / Hostname Configuration:
 * Defaults to "irisOS-dev" for development builds.
 * For production release builds, this can be overridden via -DIRIS_SYSTEM_NODE="..."
 * or configured down the road via system configuration / kernel cmdline.
 */
#ifndef IRIS_SYSTEM_NODE
#define IRIS_SYSTEM_NODE "irisOS-dev"
#endif

/* 4-character ANSI status tags for perfect 6-character bracket alignment */
#define STATUS_OKAY "\033[32m OKAY \033[0m"
#define STATUS_INFO "\033[36m INFO \033[0m"
#define STATUS_WARN "\033[33m WARN \033[0m"
#define STATUS_FAIL "\033[31m FAIL \033[0m"

/* Root capabilities extracted from userboot */
static zx_handle_t g_root_resource   = ZX_HANDLE_INVALID;
static zx_handle_t g_bootfs_vmo      = ZX_HANDLE_INVALID;
static zx_handle_t g_root_job        = ZX_HANDLE_INVALID;
static zx_handle_t g_vdso_vmo        = ZX_HANDLE_INVALID;
static zx_handle_t g_vmar_root_self  = ZX_HANDLE_INVALID;
static zx_handle_t g_debuglog_handle = ZX_HANDLE_INVALID;
static uintptr_t   g_vdso_base_self  = 0;
static const uint8_t* g_bootfs_data  = NULL;

/* Sandboxed child jobs under g_root_job */
static zx_handle_t g_job_drivers     = ZX_HANDLE_INVALID;
static zx_handle_t g_job_servers     = ZX_HANDLE_INVALID;
static zx_handle_t g_job_apps        = ZX_HANDLE_INVALID;

/* Boot configuration extracted from kernel command line */
static char g_iris_mode[32] = "normal";
static char g_iris_slot[16] = "a";
static bool g_kpanic_enabled = false; /* kernel cmdline iris.kpanic=1 (debug opt-in) */

/* ==============================================================================
 * Freestanding 64-bit ELF & vDSO Dynamic Resolver
 * ============================================================================== */

typedef struct { uint8_t e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version; uint64_t e_entry, e_phoff, e_shoff; uint32_t e_flags; uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Elf64_Phdr;
typedef struct { int64_t d_tag; union { uint64_t d_val, d_ptr; } d_un; } Elf64_Dyn;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Elf64_Sym;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Elf64_Rela;

static void* vdso_lookup(uintptr_t base, const char* name) {
    if (!base || !name) return NULL;
    const uint8_t* p = (const uint8_t*)base;
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)p;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F') return NULL;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(p + eh->e_phoff);
    const Elf64_Dyn* dyn = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == 2 /* PT_DYNAMIC */) { dyn = (const Elf64_Dyn*)(p + ph[i].p_vaddr); break; }
    }
    if (!dyn) return NULL;
    const Elf64_Sym* sym = NULL; const char* str = NULL; size_t strsz = 0;
    for (const Elf64_Dyn* d = dyn; d->d_tag != 0; d++) {
        if (d->d_tag == 6) sym = (const Elf64_Sym*)(p + d->d_un.d_ptr);
        else if (d->d_tag == 5) str = (const char*)(p + d->d_un.d_ptr);
        else if (d->d_tag == 10) strsz = d->d_un.d_val;
    }
    if (!sym || !str) return NULL;
    size_t count = ((uintptr_t)str - (uintptr_t)sym) / sizeof(Elf64_Sym);
    for (size_t i = 0; i < count; i++) {
        if (sym[i].st_name < strsz) {
            const char *s = str + sym[i].st_name, *n = name;
            while (*s && *n && (*s == *n)) { s++; n++; }
            if (*s == '\0' && *n == '\0') return (void*)(p + sym[i].st_value);
        }
    }
    return NULL;
}

static void* vdso_find(uintptr_t base, const char* name, const char* alt) {
    void* ptr = vdso_lookup(base, alt);
    return ptr ? ptr : vdso_lookup(base, name);
}

/* System call function stubs */
static zx_status_t (*g_zx_channel_read)(zx_handle_t, uint32_t, void*, zx_handle_t*, uint32_t, uint32_t, uint32_t*, uint32_t*) = NULL;
static zx_status_t (*g_zx_channel_create)(uint32_t, zx_handle_t*, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_channel_write)(zx_handle_t, uint32_t, const void*, uint32_t, const zx_handle_t*, uint32_t) = NULL;
static zx_status_t (*g_zx_handle_close)(zx_handle_t) = NULL;
static zx_status_t (*g_zx_handle_duplicate)(zx_handle_t, zx_rights_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_debuglog_create)(zx_handle_t, uint32_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_debuglog_write)(zx_handle_t, uint32_t, const void*, size_t) = NULL;
static zx_status_t (*g_zx_debug_write)(const char*, size_t) = NULL;
static zx_status_t (*g_zx_vmo_create)(uint64_t, uint32_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_vmo_get_size)(zx_handle_t, uint64_t*) = NULL;
static zx_status_t (*g_zx_vmo_write)(zx_handle_t, const void*, uint64_t, size_t) = NULL;
static zx_status_t (*g_zx_vmo_replace_as_executable)(zx_handle_t, zx_handle_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_vmar_map)(zx_handle_t, zx_vm_option_t, uint64_t, zx_handle_t, uint64_t, uint64_t, zx_vaddr_t*) = NULL;
static zx_status_t (*g_zx_vmar_unmap)(zx_handle_t, zx_vaddr_t, uint64_t) = NULL;
static zx_status_t (*g_zx_vmar_allocate)(zx_handle_t, zx_vm_option_t, uint64_t, uint64_t, zx_handle_t*, zx_vaddr_t*) = NULL;
static zx_status_t (*g_zx_job_create)(zx_handle_t, uint32_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_process_create)(zx_handle_t, const char*, size_t, uint32_t, zx_handle_t*, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_thread_create)(zx_handle_t, const char*, size_t, uint32_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_process_start)(zx_handle_t, zx_handle_t, zx_vaddr_t, zx_vaddr_t, zx_handle_t, uintptr_t) = NULL;
static zx_status_t (*g_zx_object_wait_one)(zx_handle_t, zx_signals_t, zx_time_t, zx_signals_t*) = NULL;
static zx_status_t (*g_zx_port_create)(uint32_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_port_wait)(zx_handle_t, zx_time_t, zx_port_packet_t*) = NULL;
static zx_status_t (*g_zx_object_wait_async)(zx_handle_t, zx_handle_t, uint64_t, zx_signals_t, uint32_t) = NULL;
static zx_status_t (*g_zx_task_kill)(zx_handle_t) = NULL;
static zx_status_t (*g_zx_system_powerctl)(zx_handle_t, uint32_t, const zx_system_powerctl_arg_t*) = NULL;
static zx_status_t (*g_zx_nanosleep)(zx_time_t) = NULL;
static zx_status_t (*g_zx_debug_send_command)(zx_handle_t, const char*, size_t) = NULL;
static zx_time_t   (*g_zx_deadline_after)(zx_duration_t) = NULL;
static zx_status_t (*g_zx_vmo_create_physical)(zx_handle_t, uintptr_t, size_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_iommu_create)(zx_handle_t, uint32_t, const void*, size_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_bti_create)(zx_handle_t, uint32_t, uint64_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_resource_create)(zx_handle_t, uint32_t, uint64_t, size_t, const char*, size_t, zx_handle_t*) = NULL;
static zx_status_t (*g_zx_object_get_info)(zx_handle_t, uint32_t, void*, size_t, size_t*, size_t*) = NULL;
#if defined(__x86_64__)
static zx_status_t (*g_zx_ioports_request)(zx_handle_t, uint16_t, uint16_t) = NULL;
#endif
static zx_status_t (*g_zx_clock_adjust)(zx_handle_t, uint32_t, int64_t) = NULL;
static zx_time_t   (*g_zx_clock_get_monotonic)(void) = NULL;
static zx_status_t (*g_zx_framebuffer_get_info)(zx_handle_t, uint32_t*, uint32_t*, uint32_t*, uint32_t*) = NULL;

static void vdso_init(uintptr_t base) {
    #define RESOLVE(fn) g_##fn = (void*)vdso_find(base, #fn, "_" #fn)
    RESOLVE(zx_channel_read); RESOLVE(zx_channel_create); RESOLVE(zx_channel_write);
    RESOLVE(zx_handle_close); RESOLVE(zx_handle_duplicate); RESOLVE(zx_debuglog_create);
    RESOLVE(zx_debuglog_write); RESOLVE(zx_debug_write); RESOLVE(zx_vmo_create);
    RESOLVE(zx_vmo_get_size); RESOLVE(zx_vmo_write); RESOLVE(zx_vmo_replace_as_executable);
    RESOLVE(zx_vmar_map); RESOLVE(zx_vmar_unmap); RESOLVE(zx_vmar_allocate);
    RESOLVE(zx_job_create);
    RESOLVE(zx_process_create); RESOLVE(zx_thread_create); RESOLVE(zx_process_start);
    RESOLVE(zx_object_wait_one); RESOLVE(zx_task_kill);
    RESOLVE(zx_port_create); RESOLVE(zx_port_wait); RESOLVE(zx_object_wait_async);
    RESOLVE(zx_system_powerctl); RESOLVE(zx_nanosleep); RESOLVE(zx_deadline_after);
    RESOLVE(zx_debug_send_command);
    RESOLVE(zx_vmo_create_physical); RESOLVE(zx_iommu_create); RESOLVE(zx_bti_create);
    RESOLVE(zx_resource_create);
    RESOLVE(zx_object_get_info);
    RESOLVE(zx_framebuffer_get_info);
#if defined(__x86_64__)
    RESOLVE(zx_ioports_request);
#endif
    RESOLVE(zx_clock_adjust);
    RESOLVE(zx_clock_get_monotonic);
    #undef RESOLVE
}

static zx_time_t iris_deadline_after(zx_duration_t n) {
    if (g_zx_deadline_after) return g_zx_deadline_after(n);
    return ZX_TIME_INFINITE;
}

/* ==============================================================================
 * Freestanding String & Buffered Formatting Helpers
 * ============================================================================== */

static void* iris_memcpy(void* d, const void* s, size_t n) {
    uint8_t* dp = (uint8_t*)d; const uint8_t* sp = (const uint8_t*)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}

static void* iris_memset(void* s, int c, size_t n) {
    uint8_t* p = (uint8_t*)s; for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
    return s;
}

static int iris_memcmp(const void* s1, const void* s2, size_t n) {
    const uint8_t *p1 = (const uint8_t*)s1, *p2 = (const uint8_t*)s2;
    for (size_t i = 0; i < n; i++) if (p1[i] != p2[i]) return (int)p1[i] - (int)p2[i];
    return 0;
}

static size_t iris_strlen(const char* s) {
    size_t len = 0; while (s && s[len]) len++;
    return len;
}

static int iris_strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) { s1++; s2++; }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

static bool iris_starts_with(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s != *prefix) return false;
        s++;
        prefix++;
    }
    return true;
}

static bool iris_contains(const char* s, const char* sub) {
    if (!s || !sub || *sub == '\0') return false;
    for (; *s; s++) {
        const char* a = s;
        const char* b = sub;
        while (*a && *b && *a == *b) {
            a++;
            b++;
        }
        if (*b == '\0') return true;
    }
    return false;
}

static bool cmdline_get_val(const char* env_buf, size_t env_len, uint32_t env_num,
                            const char* key, char* out, size_t out_sz) {
    if (!env_buf || !key || !out || out_sz == 0 || env_len == 0) return false;
    size_t key_len = iris_strlen(key);
    size_t cursor = 0;
    uint32_t count = 0;

    while (cursor < env_len && (env_num == 0 || count < env_num)) {
        size_t str_len = 0;
        while ((cursor + str_len < env_len) && (env_buf[cursor + str_len] != '\0')) {
            str_len++;
        }
        if (str_len > key_len && env_buf[cursor + key_len] == '=') {
            if (iris_memcmp(&env_buf[cursor], key, key_len) == 0) {
                const char* val = &env_buf[cursor + key_len + 1];
                size_t val_len = str_len - (key_len + 1);
                if (val_len >= out_sz) val_len = out_sz - 1;
                iris_memcpy(out, val, val_len);
                out[val_len] = '\0';
                return true;
            }
        }
        cursor += str_len + 1;
        count++;
    }
    return false;
}

static void parse_kernel_cmdline(const char* env_buf, size_t env_len, uint32_t env_num) {
    cmdline_get_val(env_buf, env_len, env_num, "iris.mode", g_iris_mode, sizeof(g_iris_mode));
    cmdline_get_val(env_buf, env_len, env_num, "iris.slot", g_iris_slot, sizeof(g_iris_slot));
    char kp[8] = "";
    if (cmdline_get_val(env_buf, env_len, env_num, "iris.kpanic", kp, sizeof(kp))) {
        g_kpanic_enabled = (kp[0] == '1');
    }
}

static void buf_putc(char* buf, size_t size, size_t* idx, char c) {
    if (size > 0 && *idx + 1 < size) buf[*idx] = c;
    (*idx)++;
}

static int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap) {
    size_t idx = 0;
    if (!fmt) { if (size > 0) buf[0] = '\0'; return 0; }
    while (*fmt) {
        if (*fmt != '%') { buf_putc(buf, size, &idx, *fmt++); continue; }
        fmt++;
        char pad = (*fmt == '0') ? (fmt++, '0') : ' ';
        int width = 0; while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        int is_long = 0;
        if (*fmt == 'z') { is_long = 2; fmt++; }
        else { while (*fmt == 'l') { is_long++; fmt++; } }
        char spec = *fmt ? *fmt++ : '\0';
        if (spec == 's') {
            const char* s = va_arg(ap, const char*); if (!s) s = "(null)";
            while (*s) buf_putc(buf, size, &idx, *s++);
        } else if (spec == 'c') {
            buf_putc(buf, size, &idx, (char)va_arg(ap, int));
        } else if (spec == 'd' || spec == 'i') {
            int64_t v = (is_long >= 1) ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
            uint64_t uv = (v < 0) ? (buf_putc(buf, size, &idx, '-'), (uint64_t)(-(v + 1)) + 1u) : (uint64_t)v;
            char tmp[24]; int n = 0;
            do { tmp[n++] = (char)('0' + (uv % 10u)); uv /= 10u; } while (uv > 0);
            while (n < width--) buf_putc(buf, size, &idx, pad);
            while (n > 0) buf_putc(buf, size, &idx, tmp[--n]);
        } else if (spec == 'u' || spec == 'x' || spec == 'X') {
            uint64_t uv = (is_long >= 1) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            const char* d = (spec == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            uint32_t b = (spec == 'u') ? 10u : 16u;
            char tmp[24]; int n = 0;
            do { tmp[n++] = d[uv % b]; uv /= b; } while (uv > 0);
            while (n < width--) buf_putc(buf, size, &idx, pad);
            while (n > 0) buf_putc(buf, size, &idx, tmp[--n]);
        } else if (spec == '%') {
            buf_putc(buf, size, &idx, '%');
        }
    }
    if (size > 0) buf[idx < size ? idx : size - 1] = '\0';
    return (int)idx;
}

static int snprintf(char* buf, size_t size, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int ret = vsnprintf(buf, size, fmt, ap);
    va_end(ap); return ret;
}

static void log_line(const char* str) {
    if (!str) return;
    size_t len = iris_strlen(str);
    if (g_debuglog_handle != ZX_HANDLE_INVALID && g_zx_debuglog_write) {
        g_zx_debuglog_write(g_debuglog_handle, 0, str, len);
    } else if (g_zx_debug_write) {
        const char* p = str;
        while (len > 0) {
            size_t n = (len > 256) ? 256 : len;
            g_zx_debug_write(p, n);
            p += n;
            len -= n;
        }
        g_zx_debug_write("\r\n", 2);
    }
}

static void log_status(const char* status, const char* unit, const char* fmt, ...) {
    char desc[192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(desc, sizeof(desc), fmt, ap);
    va_end(ap);

    char line[256];
    int len = snprintf(line, sizeof(line), "[%s] %s - %s", status, unit, desc);
    if (len > 0) {
        size_t total = (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1;
        if (g_debuglog_handle != ZX_HANDLE_INVALID && g_zx_debuglog_write) {
            g_zx_debuglog_write(g_debuglog_handle, 0, line, total);
        } else if (g_zx_debug_write) {
            const char* p = line;
            while (total > 0) {
                size_t n = (total > 256) ? 256 : total;
                g_zx_debug_write(p, n);
                p += n;
                total -= n;
            }
            g_zx_debug_write("\r\n", 2);
        }
    }
}

/* ==============================================================================
 * BOOTFS Loader & Process Spawner
 * ============================================================================== */

typedef struct { uint32_t magic, dirsize, reserved0, reserved1; } bootfs_header_t;
typedef struct { uint32_t name_len, data_len, data_off; char name[]; } bootfs_entry_t;
typedef struct { zx_handle_t handle; uint32_t info; } spawn_handle_t;

static bool find_bootfs_entry(const char* path, uint32_t* out_off, uint32_t* out_len) __attribute__((noinline));
static bool find_bootfs_entry(const char* path, uint32_t* out_off, uint32_t* out_len) {
    if (!g_bootfs_data || !path) return false;
    while (*path == '/') path++;
    const bootfs_header_t* hdr = (const bootfs_header_t*)g_bootfs_data;
    if (hdr->magic != BOOTFS_MAGIC) return false;

    const char* targets[2] = { path, NULL };
    if (iris_strcmp(path, "System/Bin/toybox") == 0 || iris_strcmp(path, "bin/sh") == 0) {
        targets[1] = "bin/toybox";
    }

    for (int t = 0; t < 2; t++) {
        if (!targets[t]) continue;
        const char* target = targets[t];
        size_t target_len = iris_strlen(target) + 1;
        const uint8_t *p = (const uint8_t*)(hdr + 1), *end = p + hdr->dirsize;
        while (p < end) {
            const bootfs_entry_t* e = (const bootfs_entry_t*)p;
            size_t recsize = sizeof(bootfs_entry_t) + ((e->name_len + 3u) & ~3u);
            if (e->name_len == target_len && iris_memcmp(e->name, target, target_len) == 0) {
                *out_off = e->data_off; *out_len = e->data_len; return true;
            }
            p += recsize;
        }
    }
    return false;
}

static void add_handle(zx_handle_t* hnds, uint32_t* infos, uint32_t* count, zx_handle_t h, uint32_t info, bool dup) {
    if (h == ZX_HANDLE_INVALID) return;
    if (dup) g_zx_handle_duplicate(h, ZX_RIGHT_SAME_RIGHTS, &hnds[*count]);
    else hnds[*count] = h;
    infos[(*count)++] = info;
}

static void close_spawn_handles(const spawn_handle_t* extra, size_t num_extra) {
    if (!extra || !g_zx_handle_close) return;
    for (size_t i = 0; i < num_extra; ++i) {
        if (extra[i].handle != ZX_HANDLE_INVALID) {
            g_zx_handle_close(extra[i].handle);
        }
    }
}

static zx_status_t spawn_process_from_elf(zx_handle_t job, const char* name, const uint8_t* elf, size_t elf_len,
                                          int argc, const char* argv[],
                                          const spawn_handle_t* extra, size_t num_extra,
                                          zx_handle_t* out_proc) __attribute__((noinline));
/* Forward declaration for dynamic shared library loading from VFS */
static zx_status_t vfs_read_file_to_vmo(zx_handle_t fs_ch, const char* path,
                                        zx_handle_t* out_vmo, uint64_t* out_size,
                                        const uint8_t** out_data);

#define DYN_MAX_MODS 16u
#define DYN_MAX_WSEG 4u

typedef struct {
    char             soname[64];
    const uint8_t*   file_data;
    size_t           file_size;
    zx_handle_t      file_vmo;
    bool             owns_file_vmo;
    bool             is_vdso;
    uint16_t         e_type;
    zx_handle_t      prog_vmar;
    zx_vaddr_t       load_bias;
    uint64_t         min_va;
    const Elf64_Sym* symtab;
    const char*      strtab;
    size_t           strsz;
    uint32_t         sym_count;
    const Elf64_Dyn* dyn;
    const Elf64_Rela* rela;
    size_t           rela_count;
    const Elf64_Rela* jmprel;
    size_t           jmprel_count;
    /* Writable PT_LOAD segments kept mapped RW in init until relocations complete */
    uint8_t*         w_local[DYN_MAX_WSEG];
    zx_handle_t      w_vmo[DYN_MAX_WSEG];
    uint64_t         w_map_va[DYN_MAX_WSEG];
    uint64_t         w_size[DYN_MAX_WSEG];
    uint64_t         w_rel_off[DYN_MAX_WSEG];
    uint32_t         w_flags[DYN_MAX_WSEG];
    size_t           w_count;
} dyn_mod_t;

static const void* elf_va_to_ptr(const uint8_t* elf, size_t elf_len,
                                 const Elf64_Phdr* ph, uint16_t phnum, uint64_t va) {
    for (uint16_t i = 0; i < phnum; ++i) {
        if (ph[i].p_type != 1 /* PT_LOAD */) continue;
        if (va >= ph[i].p_vaddr && va < ph[i].p_vaddr + ph[i].p_filesz) {
            uint64_t off = ph[i].p_offset + (va - ph[i].p_vaddr);
            if (off < elf_len) return elf + off;
        }
    }
    return NULL;
}

static bool elf_has_dt_needed(const uint8_t* elf, size_t elf_len) {
    if (!elf || elf_len < sizeof(Elf64_Ehdr)) return false;
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)elf;
    if (eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > elf_len) return false;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(elf + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == 2 /* PT_DYNAMIC */ && ph[i].p_offset + ph[i].p_filesz <= elf_len) {
            const Elf64_Dyn* dyn = (const Elf64_Dyn*)(elf + ph[i].p_offset);
            for (const Elf64_Dyn* d = dyn; d->d_tag != 0; ++d) {
                if (d->d_tag == 1 /* DT_NEEDED */) return true;
            }
        }
    }
    return false;
}

static void dyn_parse_dynamic(dyn_mod_t* m) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)m->file_data;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(m->file_data + eh->e_phoff);
    const Elf64_Dyn* dyn = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == 2 /* PT_DYNAMIC */) {
            if (m->is_vdso) dyn = (const Elf64_Dyn*)(m->file_data + ph[i].p_vaddr);
            else if (ph[i].p_offset + ph[i].p_filesz <= m->file_size) dyn = (const Elf64_Dyn*)(m->file_data + ph[i].p_offset);
            break;
        }
    }
    m->dyn = dyn;
    if (!dyn) return;

    uint64_t sym_va = 0, str_va = 0, rela_va = 0, jmprel_va = 0, hash_va = 0, gnuhash_va = 0;
    size_t rela_sz = 0, jmprel_sz = 0;
    for (const Elf64_Dyn* d = dyn; d->d_tag != 0; ++d) {
        switch (d->d_tag) {
            case 4:  hash_va    = d->d_un.d_ptr; break;
            case 5:  str_va     = d->d_un.d_ptr; break;
            case 6:  sym_va     = d->d_un.d_ptr; break;
            case 7:  rela_va    = d->d_un.d_ptr; break;
            case 8:  rela_sz    = d->d_un.d_val; break;
            case 10: m->strsz   = d->d_un.d_val; break;
            case 2:  jmprel_sz  = d->d_un.d_val; break;
            case 23: jmprel_va  = d->d_un.d_ptr; break;
            case 0x6ffffef5: gnuhash_va = d->d_un.d_ptr; break;
            default: break;
        }
    }

    if (m->is_vdso) {
        m->symtab = sym_va ? (const Elf64_Sym*)(m->file_data + sym_va) : NULL;
        m->strtab = str_va ? (const char*)(m->file_data + str_va) : NULL;
    } else {
        m->symtab = sym_va    ? (const Elf64_Sym*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, sym_va) : NULL;
        m->strtab = str_va    ? (const char*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, str_va) : NULL;
        m->rela   = rela_va   ? (const Elf64_Rela*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, rela_va) : NULL;
        m->jmprel = jmprel_va ? (const Elf64_Rela*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, jmprel_va) : NULL;
        m->rela_count   = m->rela   ? (rela_sz / sizeof(Elf64_Rela)) : 0;
        m->jmprel_count = m->jmprel ? (jmprel_sz / sizeof(Elf64_Rela)) : 0;
    }

    if (hash_va) {
        const uint32_t* ht = m->is_vdso
            ? (const uint32_t*)(m->file_data + hash_va)
            : (const uint32_t*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, hash_va);
        if (ht) m->sym_count = ht[1]; /* nchain */
    }
    if (m->sym_count == 0 && gnuhash_va) {
        const uint32_t* gh = m->is_vdso
            ? (const uint32_t*)(m->file_data + gnuhash_va)
            : (const uint32_t*)elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, gnuhash_va);
        if (gh) {
            uint32_t nbuckets = gh[0], symoffset = gh[1], bloom_size = gh[2];
            const uint32_t* buckets = (const uint32_t*)((const uint64_t*)(gh + 4) + bloom_size);
            const uint32_t* chains  = buckets + nbuckets;
            uint32_t max_sym = 0;
            for (uint32_t b = 0; b < nbuckets; ++b) {
                if (buckets[b] > max_sym) max_sym = buckets[b];
            }
            if (max_sym >= symoffset) {
                while ((chains[max_sym - symoffset] & 1u) == 0u) max_sym++;
                m->sym_count = max_sym + 1u;
            } else {
                m->sym_count = symoffset;
            }
        }
    }
    if (m->sym_count == 0 && sym_va && str_va > sym_va) {
        m->sym_count = (uint32_t)((str_va - sym_va) / sizeof(Elf64_Sym));
    }
}

static zx_status_t dyn_map_module(zx_handle_t root_vmar, dyn_mod_t* m) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)m->file_data;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(m->file_data + eh->e_phoff);
    m->e_type = eh->e_type;

    uint64_t min_va = UINT64_MAX, max_va = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == 1 /* PT_LOAD */) {
            uint64_t s = ph[i].p_vaddr & PAGE_MASK;
            uint64_t e = (ph[i].p_vaddr + ph[i].p_memsz + PAGE_SIZE - 1u) & PAGE_MASK;
            if (s < min_va) min_va = s;
            if (e > max_va) max_va = e;
        }
    }
    if (min_va >= max_va) return ZX_ERR_INVALID_ARGS;
    m->min_va = min_va;
    m->prog_vmar = root_vmar;
    m->load_bias = 0;
    if (eh->e_type == 3 /* ET_DYN */) {
        zx_vaddr_t base = 0;
        zx_status_t st = g_zx_vmar_allocate(
            root_vmar,
            ZX_VM_CAN_MAP_READ | ZX_VM_CAN_MAP_WRITE | ZX_VM_CAN_MAP_EXECUTE | ZX_VM_CAN_MAP_SPECIFIC,
            0, max_va - min_va, &m->prog_vmar, &base);
        if (st != ZX_OK) return st;
        m->load_bias = base - min_va;
    }

    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != 1 || ph[i].p_memsz == 0) continue;
        uint64_t seg_va = ph[i].p_vaddr + m->load_bias;
        uint64_t map_va = seg_va & PAGE_MASK;
        uint64_t poff   = seg_va - map_va;
        uint64_t seg_sz = (ph[i].p_memsz + poff + PAGE_SIZE - 1u) & PAGE_MASK;
        uint64_t rel_off = map_va - (eh->e_type == 3 ? (m->load_bias + min_va) : 0);

        if (ph[i].p_flags & 2 /* PF_W */) {
            if (m->w_count >= DYN_MAX_WSEG) return ZX_ERR_NO_RESOURCES;
            zx_handle_t vmo = ZX_HANDLE_INVALID;
            zx_status_t st = g_zx_vmo_create(seg_sz, 0, &vmo);
            if (st != ZX_OK) return st;
            if (ph[i].p_filesz > 0) {
                g_zx_vmo_write(vmo, m->file_data + ph[i].p_offset, poff, ph[i].p_filesz);
            }
            zx_vaddr_t local_va = 0;
            st = g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, vmo, 0, seg_sz, &local_va);
            if (st != ZX_OK) { g_zx_handle_close(vmo); return st; }
            size_t wi = m->w_count++;
            m->w_local[wi]   = (uint8_t*)local_va;
            m->w_vmo[wi]     = vmo;
            m->w_map_va[wi]  = map_va;
            m->w_size[wi]    = seg_sz;
            m->w_rel_off[wi] = rel_off;
            m->w_flags[wi]   = ph[i].p_flags;
        } else {
            zx_vm_option_t p = ZX_VM_SPECIFIC | ((ph[i].p_flags & 4) ? ZX_VM_PERM_READ : 0) |
                               ((ph[i].p_flags & 1) ? ZX_VM_PERM_EXECUTE : 0);
            zx_vaddr_t act = 0;
            bool shared_ok = (m->file_vmo != ZX_HANDLE_INVALID) &&
                             (ph[i].p_memsz == ph[i].p_filesz) &&
                             ((ph[i].p_offset & (PAGE_SIZE - 1u)) == (seg_va & (PAGE_SIZE - 1u)));
            if (shared_ok) {
                zx_status_t st = g_zx_vmar_map(m->prog_vmar, p, rel_off, m->file_vmo,
                                               ph[i].p_offset & PAGE_MASK, seg_sz, &act);
                if (st == ZX_OK) continue;
            }
            zx_handle_t vmo = ZX_HANDLE_INVALID;
            zx_status_t st = g_zx_vmo_create(seg_sz, 0, &vmo);
            if (st != ZX_OK) return st;
            if (ph[i].p_filesz > 0) g_zx_vmo_write(vmo, m->file_data + ph[i].p_offset, poff, ph[i].p_filesz);
            if ((ph[i].p_flags & 1) && g_zx_vmo_replace_as_executable) {
                g_zx_vmo_replace_as_executable(vmo, ZX_HANDLE_INVALID, &vmo);
            }
            st = g_zx_vmar_map(m->prog_vmar, p, rel_off, vmo, 0, seg_sz, &act);
            g_zx_handle_close(vmo);
            if (st != ZX_OK) return st;
        }
    }
    return ZX_OK;
}

static bool dyn_lookup_sym(const dyn_mod_t* mods, size_t nmods, const char* name,
                           int skip_idx, uint64_t* out_addr, const void** out_src_ptr) {
    for (size_t mi = 0; mi < nmods; ++mi) {
        if ((int)mi == skip_idx) continue;
        const dyn_mod_t* m = &mods[mi];
        if (!m->symtab || !m->strtab) continue;
        for (uint32_t s = 1; s < m->sym_count; ++s) {
            const Elf64_Sym* sym = &m->symtab[s];
            if (sym->st_shndx == 0) continue;
            uint8_t bind = (uint8_t)(sym->st_info >> 4);
            if (bind != 1 /* STB_GLOBAL */ && bind != 2 /* STB_WEAK */) continue;
            if (sym->st_name >= m->strsz) continue;
            if (iris_strcmp(m->strtab + sym->st_name, name) == 0) {
                if (out_addr) *out_addr = m->load_bias + sym->st_value;
                if (out_src_ptr) {
                    *out_src_ptr = NULL;
                    uint64_t target_va = m->load_bias + sym->st_value;
                    for (size_t wi = 0; wi < m->w_count; ++wi) {
                        if (target_va >= m->w_map_va[wi] && target_va < m->w_map_va[wi] + m->w_size[wi]) {
                            *out_src_ptr = m->w_local[wi] + (target_va - m->w_map_va[wi]);
                            break;
                        }
                    }
                    if (!*out_src_ptr && !m->is_vdso) {
                        const Elf64_Ehdr* eh = (const Elf64_Ehdr*)m->file_data;
                        const Elf64_Phdr* ph = (const Elf64_Phdr*)(m->file_data + eh->e_phoff);
                        *out_src_ptr = elf_va_to_ptr(m->file_data, m->file_size, ph, eh->e_phnum, sym->st_value);
                    }
                }
                return true;
            }
        }
    }
    return false;
}

static uint8_t* dyn_wptr(dyn_mod_t* m, uint64_t vaddr_no_bias) {
    uint64_t va = m->load_bias + vaddr_no_bias;
    for (size_t wi = 0; wi < m->w_count; ++wi) {
        if (va >= m->w_map_va[wi] && va + 8u <= m->w_map_va[wi] + m->w_size[wi]) {
            return m->w_local[wi] + (va - m->w_map_va[wi]);
        }
    }
    return NULL;
}

static zx_status_t dyn_apply_rela_table(dyn_mod_t* mods, size_t nmods, size_t mi,
                                        const Elf64_Rela* tab, size_t count) {
    dyn_mod_t* m = &mods[mi];
    for (size_t i = 0; i < count; ++i) {
        uint32_t type = (uint32_t)(tab[i].r_info & 0xFFFFFFFFu);
        uint32_t symi = (uint32_t)(tab[i].r_info >> 32);
        uint8_t* dst  = dyn_wptr(m, tab[i].r_offset);
        if (!dst) continue;

#if defined(__x86_64__)
        if (type == 8 /* R_X86_64_RELATIVE */) {
            *(uint64_t*)dst = (uint64_t)((int64_t)m->load_bias + tab[i].r_addend);
            continue;
        }
        bool is_sym_val = (type == 6 /* GLOB_DAT */ || type == 7 /* JUMP_SLOT */ || type == 1 /* R_X86_64_64 */);
        bool is_copy    = (type == 5 /* R_X86_64_COPY */);
        bool add_addend = (type == 1);
#elif defined(__aarch64__)
        if (type == 1027 /* R_AARCH64_RELATIVE */) {
            *(uint64_t*)dst = (uint64_t)((int64_t)m->load_bias + tab[i].r_addend);
            continue;
        }
        bool is_sym_val = (type == 1025 /* GLOB_DAT */ || type == 1026 /* JUMP_SLOT */ || type == 257 /* ABS64 */);
        bool is_copy    = (type == 1024 /* R_AARCH64_COPY */);
        bool add_addend = (type == 257);
#else
        bool is_sym_val = false, is_copy = false, add_addend = false;
#endif
        if (is_sym_val || is_copy) {
            if (!m->symtab || !m->strtab || symi >= m->sym_count) return ZX_ERR_INVALID_ARGS;
            const Elf64_Sym* sym = &m->symtab[symi];
            const char* sname = (sym->st_name < m->strsz) ? (m->strtab + sym->st_name) : "";
            uint8_t bind = (uint8_t)(sym->st_info >> 4);
            uint64_t addr = 0;
            const void* src_ptr = NULL;
            bool found = dyn_lookup_sym(mods, nmods, sname, is_copy ? (int)mi : -1, &addr, &src_ptr);
            if (!found) {
                if (bind == 2 /* STB_WEAK */) {
                    if (is_sym_val) *(uint64_t*)dst = 0;
                    continue;
                }
                log_status(STATUS_FAIL, "init", "Dynamic loader: unresolved symbol '%s' in %s.", sname, m->soname);
                return ZX_ERR_NOT_FOUND;
            }
            if (is_copy) {
                if (src_ptr && sym->st_size > 0) iris_memcpy(dst, src_ptr, sym->st_size);
            } else {
                *(uint64_t*)dst = add_addend ? (uint64_t)((int64_t)addr + tab[i].r_addend) : addr;
            }
        }
    }
    return ZX_OK;
}

static void dyn_cleanup_mods(dyn_mod_t* mods, size_t nmods, bool map_to_child) {
    for (size_t mi = 0; mi < nmods; ++mi) {
        dyn_mod_t* m = &mods[mi];
        if (m->is_vdso) continue;
        for (size_t wi = 0; wi < m->w_count; ++wi) {
            if (m->w_local[wi] && g_zx_vmar_unmap) {
                g_zx_vmar_unmap(g_vmar_root_self, (zx_vaddr_t)m->w_local[wi], m->w_size[wi]);
            }
            if (map_to_child && m->w_vmo[wi] != ZX_HANDLE_INVALID) {
                zx_vm_option_t p = ZX_VM_SPECIFIC | ZX_VM_PERM_READ | ZX_VM_PERM_WRITE;
                zx_vaddr_t act = 0;
                g_zx_vmar_map(m->prog_vmar, p, m->w_rel_off[wi], m->w_vmo[wi], 0, m->w_size[wi], &act);
            }
            if (m->w_vmo[wi] != ZX_HANDLE_INVALID) g_zx_handle_close(m->w_vmo[wi]);
        }
        if (m->e_type == 3 && m->prog_vmar != ZX_HANDLE_INVALID) {
            g_zx_handle_close(m->prog_vmar);
        }
        if (m->owns_file_vmo) {
            uint64_t vsz = (m->file_size + PAGE_SIZE - 1u) & PAGE_MASK;
            if (m->file_data && g_zx_vmar_unmap) g_zx_vmar_unmap(g_vmar_root_self, (zx_vaddr_t)m->file_data, vsz);
            if (m->file_vmo != ZX_HANDLE_INVALID) g_zx_handle_close(m->file_vmo);
        }
    }
}

static zx_status_t spawn_process_from_elf_ex(zx_handle_t job, zx_handle_t fs_ch, const char* name,
                                             const uint8_t* elf, size_t elf_len, zx_handle_t elf_vmo,
                                             int argc, const char* argv[],
                                             const spawn_handle_t* extra, size_t num_extra,
                                             zx_handle_t* out_proc) {
    if (!name || !out_proc) {
        close_spawn_handles(extra, num_extra);
        return ZX_ERR_INVALID_ARGS;
    }
    *out_proc = ZX_HANDLE_INVALID;
    if (!elf || elf_len < sizeof(Elf64_Ehdr)) {
        close_spawn_handles(extra, num_extra);
        return ZX_ERR_INVALID_ARGS;
    }

    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)elf;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F') {
        close_spawn_handles(extra, num_extra);
        return ZX_ERR_NOT_FOUND;
    }
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(elf + eh->e_phoff);

    zx_handle_t target_job = (job != ZX_HANDLE_INVALID) ? job : g_root_job;
    zx_handle_t proc = ZX_HANDLE_INVALID, vmar = ZX_HANDLE_INVALID, thrd = ZX_HANDLE_INVALID;
    zx_status_t st = g_zx_process_create(target_job, name, (uint32_t)iris_strlen(name), 0, &proc, &vmar);
    if (st != ZX_OK) {
        close_spawn_handles(extra, num_extra);
        return st;
    }
    st = g_zx_thread_create(proc, name, (uint32_t)iris_strlen(name), 0, &thrd);
    if (st != ZX_OK) {
        g_zx_handle_close(proc);
        g_zx_handle_close(vmar);
        close_spawn_handles(extra, num_extra);
        return st;
    }

    /* Map vDSO VMO into child first so dynamic relocations can resolve libzircon.so */
    const Elf64_Ehdr* v_eh = (const Elf64_Ehdr*)g_vdso_base_self;
    const Elf64_Phdr* v_ph = (const Elf64_Phdr*)((const uint8_t*)g_vdso_base_self + v_eh->e_phoff);
    uint64_t v_min = UINT64_MAX, v_max = 0;
    for (uint16_t j = 0; j < v_eh->e_phnum; j++) {
        if (v_ph[j].p_type == 1) {
            uint64_t s = v_ph[j].p_vaddr & PAGE_MASK;
            uint64_t e = (v_ph[j].p_vaddr + v_ph[j].p_memsz + PAGE_SIZE - 1ULL) & PAGE_MASK;
            if (s < v_min) v_min = s; if (e > v_max) v_max = e;
        }
    }
    zx_handle_t vdso_sub = ZX_HANDLE_INVALID; zx_vaddr_t vdso_base = 0;
    g_zx_vmar_allocate(vmar, ZX_VM_CAN_MAP_READ | ZX_VM_CAN_MAP_EXECUTE | ZX_VM_CAN_MAP_SPECIFIC, 0, v_max - v_min, &vdso_sub, &vdso_base);
    for (uint16_t j = 0; j < v_eh->e_phnum; j++) {
        if (v_ph[j].p_type != 1) continue;
        zx_vm_option_t p = ZX_VM_SPECIFIC | ZX_VM_PERM_READ | ((v_ph[j].p_flags & 1) ? ZX_VM_PERM_EXECUTE : 0);
        zx_vaddr_t a = 0;
        g_zx_vmar_map(vdso_sub, p, (v_ph[j].p_vaddr & PAGE_MASK) - v_min, g_vdso_vmo, v_ph[j].p_offset & PAGE_MASK, (v_ph[j].p_memsz + PAGE_SIZE - 1ULL) & PAGE_MASK, &a);
    }
    g_zx_handle_close(vdso_sub);

    uint64_t load_bias = 0;
    if (fs_ch != ZX_HANDLE_INVALID && elf_has_dt_needed(elf, elf_len)) {
        dyn_mod_t mods[DYN_MAX_MODS];
        iris_memset(mods, 0, sizeof(mods));
        size_t nmods = 0;

        /* mods[0] = main executable */
        {
            dyn_mod_t* m0 = &mods[nmods++];
            size_t nl = iris_strlen(name);
            if (nl >= sizeof(m0->soname)) nl = sizeof(m0->soname) - 1;
            iris_memcpy(m0->soname, name, nl);
            m0->file_data = elf;
            m0->file_size = elf_len;
            m0->file_vmo  = elf_vmo;
            dyn_parse_dynamic(m0);
            st = dyn_map_module(vmar, m0);
            if (st != ZX_OK) {
                dyn_cleanup_mods(mods, nmods, false);
                g_zx_handle_close(vmar); g_zx_handle_close(thrd); g_zx_handle_close(proc);
                close_spawn_handles(extra, num_extra);
                return st;
            }
            load_bias = m0->load_bias;
        }

        /* mods[1] = vDSO (libzircon.so) */
        {
            dyn_mod_t* mv = &mods[nmods++];
            iris_memcpy(mv->soname, "libzircon.so", 13);
            mv->file_data = (const uint8_t*)g_vdso_base_self;
            mv->file_size = (size_t)(v_max - v_min);
            mv->is_vdso   = true;
            mv->load_bias = vdso_base;
            dyn_parse_dynamic(mv);
        }

        /* BFS load transitive DT_NEEDED shared libraries from /System/Libraries/ */
        for (size_t q = 0; q < nmods; ++q) {
            const dyn_mod_t* cur = &mods[q];
            if (cur->is_vdso || !cur->dyn || !cur->strtab) continue;
            for (const Elf64_Dyn* d = cur->dyn; d->d_tag != 0; ++d) {
                if (d->d_tag != 1 /* DT_NEEDED */) continue;
                if (d->d_un.d_val >= cur->strsz) continue;
                const char* needed = cur->strtab + d->d_un.d_val;
                bool already = false;
                for (size_t k = 0; k < nmods; ++k) {
                    if (iris_strcmp(mods[k].soname, needed) == 0) { already = true; break; }
                }
                if (already) continue;
                if (nmods >= DYN_MAX_MODS) { st = ZX_ERR_NO_RESOURCES; goto dyn_fail; }

                char lib_path[128];
                const char* prefix = "/System/Libraries/";
                size_t pl = iris_strlen(prefix);
                size_t sl = iris_strlen(needed);
                if (pl + sl >= sizeof(lib_path)) { st = ZX_ERR_INVALID_ARGS; goto dyn_fail; }
                iris_memcpy(lib_path, prefix, pl);
                iris_memcpy(lib_path + pl, needed, sl + 1);

                zx_handle_t lvmo = ZX_HANDLE_INVALID;
                uint64_t lsz = 0;
                const uint8_t* ldata = NULL;
                st = vfs_read_file_to_vmo(fs_ch, lib_path, &lvmo, &lsz, &ldata);
                if (st != ZX_OK) {
                    log_status(STATUS_FAIL, "init", "Dynamic loader: failed to load %s (status=%d).", lib_path, st);
                    goto dyn_fail;
                }

                dyn_mod_t* ml = &mods[nmods++];
                size_t snl = sl < sizeof(ml->soname) - 1 ? sl : sizeof(ml->soname) - 1;
                iris_memcpy(ml->soname, needed, snl);
                ml->file_data     = ldata;
                ml->file_size     = (size_t)lsz;
                ml->file_vmo      = lvmo;
                ml->owns_file_vmo = true;
                dyn_parse_dynamic(ml);
                st = dyn_map_module(vmar, ml);
                if (st != ZX_OK) goto dyn_fail;
            }
        }

        /* Apply relocations across executable and all loaded shared libraries */
        for (size_t mi = 0; mi < nmods; ++mi) {
            if (mods[mi].is_vdso) continue;
            if (mods[mi].rela && mods[mi].rela_count > 0) {
                st = dyn_apply_rela_table(mods, nmods, mi, mods[mi].rela, mods[mi].rela_count);
                if (st != ZX_OK) goto dyn_fail;
            }
            if (mods[mi].jmprel && mods[mi].jmprel_count > 0) {
                st = dyn_apply_rela_table(mods, nmods, mi, mods[mi].jmprel, mods[mi].jmprel_count);
                if (st != ZX_OK) goto dyn_fail;
            }
        }

        dyn_cleanup_mods(mods, nmods, true);
        goto elf_mapped;

    dyn_fail:
        dyn_cleanup_mods(mods, nmods, false);
        g_zx_handle_close(vmar); g_zx_handle_close(thrd); g_zx_handle_close(proc);
        close_spawn_handles(extra, num_extra);
        return st;
    }

    uint64_t min_va = UINT64_MAX, max_va = 0;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == 1 /* PT_LOAD */) {
            uint64_t s = ph[i].p_vaddr & PAGE_MASK;
            uint64_t e = (ph[i].p_vaddr + ph[i].p_memsz + PAGE_SIZE - 1u) & PAGE_MASK;
            if (s < min_va) min_va = s;
            if (e > max_va) max_va = e;
        }
    }

    zx_handle_t prog_vmar = vmar;
    if (eh->e_type == 3 /* ET_DYN (PIE) */) {
        zx_vaddr_t base = 0;
        g_zx_vmar_allocate(vmar, ZX_VM_CAN_MAP_READ | ZX_VM_CAN_MAP_WRITE | ZX_VM_CAN_MAP_EXECUTE | ZX_VM_CAN_MAP_SPECIFIC,
                           0, max_va - min_va, &prog_vmar, &base);
        load_bias = base - min_va;
    }

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != 1 || ph[i].p_memsz == 0) continue;
        uint64_t seg_va = ph[i].p_vaddr + load_bias;
        uint64_t map_va = seg_va & PAGE_MASK;
        uint64_t poff = seg_va - map_va;
        uint64_t seg_sz = (ph[i].p_memsz + poff + PAGE_SIZE - 1u) & PAGE_MASK;

        zx_handle_t vmo = ZX_HANDLE_INVALID;
        g_zx_vmo_create(seg_sz, 0, &vmo);
        if (ph[i].p_filesz > 0) g_zx_vmo_write(vmo, elf + ph[i].p_offset, poff, ph[i].p_filesz);

        zx_vm_option_t p = ZX_VM_SPECIFIC | ((ph[i].p_flags & 4) ? ZX_VM_PERM_READ : 0) |
                           ((ph[i].p_flags & 2) ? ZX_VM_PERM_WRITE : 0);
        if (ph[i].p_flags & 1) {
            p |= ZX_VM_PERM_EXECUTE;
            if (g_zx_vmo_replace_as_executable) g_zx_vmo_replace_as_executable(vmo, ZX_HANDLE_INVALID, &vmo);
        }
        zx_vaddr_t act = 0;
        g_zx_vmar_map(prog_vmar, p, map_va - (eh->e_type == 3 ? (load_bias + min_va) : 0), vmo, 0, seg_sz, &act);
        g_zx_handle_close(vmo);
    }
    if (eh->e_type == 3) g_zx_handle_close(prog_vmar);

elf_mapped: ;

    /* Stack allocation (256 KB) */
    size_t stk_sz = 256u * 1024u;
    zx_handle_t stk_vmo = ZX_HANDLE_INVALID;
    g_zx_vmo_create(stk_sz, 0, &stk_vmo);
    zx_vaddr_t stk_base = 0;
    g_zx_vmar_map(vmar, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, stk_vmo, 0, stk_sz, &stk_base);
    zx_vaddr_t sp = (stk_base + stk_sz) & ~(uintptr_t)0xF;
#if defined(__x86_64__)
    sp -= 8;
#endif

    /* Assemble Bootstrap Message */
    zx_handle_t hnds[IRIS_BOOTSTRAP_MAX_HANDLES]; uint32_t infos[IRIS_BOOTSTRAP_MAX_HANDLES]; uint32_t nh = 0;
    add_handle(hnds, infos, &nh, proc, PA_HND(PA_PROC_SELF, 0), true);
    add_handle(hnds, infos, &nh, thrd, PA_HND(PA_THREAD_SELF, 0), true);
    add_handle(hnds, infos, &nh, vmar, PA_HND(PA_VMAR_ROOT, 0), true);
    add_handle(hnds, infos, &nh, stk_vmo, PA_HND(PA_VMO_STACK, 0), true);
    add_handle(hnds, infos, &nh, g_vdso_vmo, PA_HND(PA_VMO_VDSO, 0), true);
    add_handle(hnds, infos, &nh, target_job, PA_HND(PA_JOB_DEFAULT, 0), true);
    add_handle(hnds, infos, &nh, g_debuglog_handle, PA_HND(PA_FDIO_LOGGER, 0), true);

    bool is_daemon = (iris_strcmp(name, "virtio_blk") == 0 ||
                      iris_strcmp(name, "virtio_gpu") == 0 ||
                      iris_strcmp(name, "gop_fb") == 0 ||
                      iris_strcmp(name, "iris_compositor") == 0 ||
                      iris_strcmp(name, "iris_crypt") == 0 ||
                      iris_strcmp(name, "iris_fshost") == 0 ||
                      iris_strcmp(name, "iris_pty") == 0);
    bool has_pty = false;
    if (!is_daemon) {
        for (size_t i = 0; i < num_extra; ++i) {
            if (extra[i].info == PA_HND(PA_USER0, 0) && extra[i].handle != ZX_HANDLE_INVALID) {
                has_pty = true;
                break;
            }
        }
    }
    if (!has_pty) {
        bool has_fd0 = false;
        for (size_t i = 0; i < num_extra; ++i) if (extra[i].info == PA_HND(PA_FD, 0)) has_fd0 = true;
        if (!has_fd0) add_handle(hnds, infos, &nh, g_debuglog_handle, PA_HND(PA_FD, 0), true);
        add_handle(hnds, infos, &nh, g_debuglog_handle, PA_HND(PA_FD, 1), true);
        add_handle(hnds, infos, &nh, g_debuglog_handle, PA_HND(PA_FD, 2), true);
    }
    add_handle(hnds, infos, &nh, g_bootfs_vmo, PA_HND(PA_VMO_BOOTFS, 0), true);

    for (size_t i = 0; i < num_extra; ++i) {
        if (extra[i].handle != ZX_HANDLE_INVALID) add_handle(hnds, infos, &nh, extra[i].handle, extra[i].info, false);
    }

    uint8_t msg[2048]; iris_memset(msg, 0, sizeof(msg));
    zx_proc_args_t* pa = (zx_proc_args_t*)msg;
    pa->protocol = ZX_PROCARGS_PROTOCOL; pa->version = ZX_PROCARGS_VERSION;
    pa->handle_info_off = sizeof(zx_proc_args_t);
    iris_memcpy(msg + sizeof(zx_proc_args_t), infos, nh * sizeof(uint32_t));

    const char* fallback_argv[2] = { name ? name : "iris_daemon", NULL };
    if (argc <= 0 || argv == NULL) {
        argc = 1;
        argv = fallback_argv;
    }

    uint32_t cur_off = (uint32_t)(sizeof(zx_proc_args_t) + nh * sizeof(uint32_t));
    pa->args_off = cur_off;
    pa->args_num = (uint32_t)argc;
    for (int i = 0; i < argc; i++) {
        if (argv[i] == NULL) break;
        size_t slen = iris_strlen(argv[i]) + 1;
        if (cur_off + slen < sizeof(msg)) {
            iris_memcpy(msg + cur_off, argv[i], slen);
            cur_off += (uint32_t)slen;
        }
    }

    zx_handle_t b_tx = ZX_HANDLE_INVALID, b_rx = ZX_HANDLE_INVALID;
    st = g_zx_channel_create(0, &b_tx, &b_rx);
    if (st != ZX_OK) {
        g_zx_handle_close(stk_vmo);
        g_zx_handle_close(vmar);
        g_zx_handle_close(thrd);
        g_zx_handle_close(proc);
        close_spawn_handles(extra, num_extra);
        return st;
    }
    st = g_zx_channel_write(b_tx, 0, msg, cur_off, hnds, nh);
    g_zx_handle_close(b_tx);
    if (st != ZX_OK) {
        g_zx_handle_close(b_rx);
        g_zx_handle_close(stk_vmo);
        g_zx_handle_close(vmar);
        g_zx_handle_close(thrd);
        g_zx_handle_close(proc);
        return st;
    }

    st = g_zx_process_start(proc, thrd, eh->e_entry + load_bias, sp, b_rx, vdso_base);
    g_zx_handle_close(stk_vmo); g_zx_handle_close(vmar); g_zx_handle_close(thrd);
    if (st != ZX_OK) {
        g_zx_handle_close(proc);
        return st;
    }
    if (out_proc != NULL) {
        *out_proc = proc;
    } else {
        g_zx_handle_close(proc);
    }
    return st;
}

static zx_status_t spawn_process_from_elf(zx_handle_t job, const char* name, const uint8_t* elf, size_t elf_len,
                                          int argc, const char* argv[],
                                          const spawn_handle_t* extra, size_t num_extra,
                                          zx_handle_t* out_proc) {
    return spawn_process_from_elf_ex(job, ZX_HANDLE_INVALID, name, elf, elf_len, ZX_HANDLE_INVALID,
                                     argc, argv, extra, num_extra, out_proc);
}

static zx_koid_t get_handle_koid(zx_handle_t h) {
    if (h == ZX_HANDLE_INVALID || !g_zx_object_get_info) return 0;
    zx_info_handle_basic_t bi;
    iris_memset(&bi, 0, sizeof(bi));
    if (g_zx_object_get_info(h, ZX_INFO_HANDLE_BASIC, &bi, sizeof(bi), NULL, NULL) == ZX_OK) {
        return bi.koid;
    }
    return 0;
}

#ifndef ZX_TASK_RETCODE_SYSCALL_KILL
#define ZX_TASK_RETCODE_SYSCALL_KILL   (-1024LL)
#define ZX_TASK_RETCODE_EXCEPTION_KILL (-1028LL)
#endif

static void log_proc_spawn(zx_handle_t proc, const char* path, int argc, const char* argv[]) {
    zx_koid_t pid = get_handle_koid(proc);
    char args_buf[128];
    size_t pos = 0;
    args_buf[0] = '\0';
    for (int i = 0; i < argc && argv && argv[i] && pos + 4 < sizeof(args_buf); ++i) {
        if (i > 0) args_buf[pos++] = ' ';
        const char* a = argv[i];
        for (size_t k = 0; a[k] != '\0' && pos + 2 < sizeof(args_buf); ++k) {
            args_buf[pos++] = a[k];
        }
        args_buf[pos] = '\0';
    }
    if (args_buf[0] != '\0') {
        log_status(STATUS_INFO, "init", "Started process %s (pid=%llu, args=[%s]).",
                   path ? path : "?", (unsigned long long)pid, args_buf);
    } else {
        log_status(STATUS_INFO, "init", "Started process %s (pid=%llu).",
                   path ? path : "?", (unsigned long long)pid);
    }
}

static void log_proc_exit(zx_handle_t proc, zx_koid_t known_pid, const char* path) {
    zx_koid_t pid = (known_pid != 0) ? known_pid : get_handle_koid(proc);
    zx_info_process_t pinfo;
    iris_memset(&pinfo, 0, sizeof(pinfo));
    if (proc != ZX_HANDLE_INVALID && g_zx_object_get_info) {
        g_zx_object_get_info(proc, ZX_INFO_PROCESS, &pinfo, sizeof(pinfo), NULL, NULL);
    }
    int64_t rc = pinfo.return_code;
    if (rc == ZX_TASK_RETCODE_SYSCALL_KILL) {
        log_status(STATUS_WARN, "init", "Process %s (pid=%llu) terminated by SIGKILL.",
                   path ? path : "?", (unsigned long long)pid);
    } else if (rc == ZX_TASK_RETCODE_EXCEPTION_KILL) {
        log_status(STATUS_FAIL, "init", "Process %s (pid=%llu) crashed with unhandled exception.",
                   path ? path : "?", (unsigned long long)pid);
    } else if (rc < 0) {
        log_status(STATUS_WARN, "init", "Process %s (pid=%llu) terminated by signal (code=%lld).",
                   path ? path : "?", (unsigned long long)pid, (long long)rc);
    } else if (rc != 0) {
        log_status(STATUS_WARN, "init", "Process %s (pid=%llu) exited with status %lld.",
                   path ? path : "?", (unsigned long long)pid, (long long)rc);
    } else {
        log_status(STATUS_INFO, "init", "Process %s (pid=%llu) exited cleanly.",
                   path ? path : "?", (unsigned long long)pid);
    }
}

static zx_handle_t create_sys_ctrl_client(void);

static zx_status_t spawn_bootfs_binary(zx_handle_t job, const char* name, const char* path,
                                       int argc, const char* argv[],
                                       const spawn_handle_t* extra, size_t num_extra,
                                       zx_handle_t* out_proc) __attribute__((noinline));
static zx_status_t spawn_bootfs_binary(zx_handle_t job, const char* name, const char* path,
                                       int argc, const char* argv[],
                                       const spawn_handle_t* extra, size_t num_extra,
                                       zx_handle_t* out_proc) {
    uint32_t file_off = 0, file_len = 0;
    if (!find_bootfs_entry(path, &file_off, &file_len)) {
        close_spawn_handles(extra, num_extra);
        return ZX_ERR_NOT_FOUND;
    }

    spawn_handle_t merged[16];
    size_t n_merged = 0;
    bool has_sys_ch = false;
    for (size_t i = 0; i < num_extra && n_merged < 15; ++i) {
        merged[n_merged++] = extra[i];
        if (extra[i].info == PA_HND(PA_USER2, 1)) has_sys_ch = true;
    }
    if (!has_sys_ch && n_merged < 16) {
        zx_handle_t sys_cli = create_sys_ctrl_client();
        if (sys_cli != ZX_HANDLE_INVALID) {
            merged[n_merged++] = (spawn_handle_t){ sys_cli, PA_HND(PA_USER2, 1) };
        }
    }

    zx_handle_t p = ZX_HANDLE_INVALID;
    zx_status_t st = spawn_process_from_elf(job, name, g_bootfs_data + file_off, (size_t)file_len, argc, argv, merged, n_merged, &p);
    if (st == ZX_OK) {
        log_proc_spawn(p, path, argc, argv);
        if (out_proc) {
            *out_proc = p;
        } else {
            g_zx_handle_close(p);
        }
    }
    return st;
}

static zx_status_t vfs_read_file_to_vmo(zx_handle_t fs_ch, const char* path,
                                        zx_handle_t* out_vmo, uint64_t* out_size,
                                        const uint8_t** out_data) __attribute__((noinline));
static zx_status_t vfs_read_file_to_vmo(zx_handle_t fs_ch, const char* path,
                                        zx_handle_t* out_vmo, uint64_t* out_size,
                                        const uint8_t** out_data) {
    if (fs_ch == ZX_HANDLE_INVALID || !path || !out_vmo || !out_size || !out_data) {
        return ZX_ERR_INVALID_ARGS;
    }

    static uint32_t s_fs_req_txid = 1000;

    /* Fast path: 1-IPC cached VMO lookup via IRIS_FS_OP_GET_EXEC_VMO */
    {
        iris_fs_get_exec_vmo_req_t vreq;
        iris_memset(&vreq, 0, sizeof(vreq));
        size_t vplen = iris_strlen(path);
        if (vplen >= sizeof(vreq.path)) vplen = sizeof(vreq.path) - 1;
        iris_memcpy(vreq.path, path, vplen);
        vreq.path[vplen] = '\0';

        iris_msg_hdr_t vhdr;
        iris_msg_hdr_init(&vhdr, IRIS_PROTO_FS, IRIS_FS_OP_GET_EXEC_VMO, ++s_fs_req_txid, sizeof(vreq));
        uint8_t vtx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_get_exec_vmo_req_t)];
        iris_memcpy(vtx, &vhdr, sizeof(vhdr));
        iris_memcpy(vtx + sizeof(vhdr), &vreq, sizeof(vreq));

        if (g_zx_channel_write(fs_ch, 0, vtx, sizeof(vtx), NULL, 0) == ZX_OK) {
            zx_signals_t vobs = 0;
            if (g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &vobs) == ZX_OK) {
                uint8_t vrx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_get_exec_vmo_resp_t) + 64];
                zx_handle_t exec_vmo = ZX_HANDLE_INVALID;
                uint32_t vab = 0, vah = 0;
                if (g_zx_channel_read(fs_ch, 0, vrx, &exec_vmo, sizeof(vrx), 1, &vab, &vah) == ZX_OK &&
                    vab >= sizeof(iris_msg_hdr_t) + sizeof(iris_fs_get_exec_vmo_resp_t)) {
                    const iris_msg_hdr_t* vrep = (const iris_msg_hdr_t*)vrx;
                    const iris_fs_get_exec_vmo_resp_t* eresp =
                        (const iris_fs_get_exec_vmo_resp_t*)(vrx + sizeof(iris_msg_hdr_t));
                    if (vrep->status == ZX_OK && vah >= 1 && exec_vmo != ZX_HANDLE_INVALID && eresp->size > 0) {
                        uint64_t map_sz = (eresp->size + PAGE_SIZE - 1u) & PAGE_MASK;
                        zx_vaddr_t map_va = 0;
                        if (g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ, 0, exec_vmo, 0, map_sz, &map_va) == ZX_OK &&
                            map_va != 0) {
                            *out_vmo  = exec_vmo;
                            *out_size = eresp->size;
                            *out_data = (const uint8_t*)map_va;
                            return ZX_OK;
                        }
                    }
                    if (exec_vmo != ZX_HANDLE_INVALID) g_zx_handle_close(exec_vmo);
                }
            }
        }
    }

    iris_fs_open_req_t open_req;
    iris_memset(&open_req, 0, sizeof(open_req));
    open_req.flags = 0;
    size_t plen = iris_strlen(path);
    if (plen >= sizeof(open_req.path)) plen = sizeof(open_req.path) - 1;
    iris_memcpy(open_req.path, path, plen);
    open_req.path[plen] = '\0';

    iris_msg_hdr_t hdr;
    iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_OPEN, ++s_fs_req_txid, sizeof(open_req));

    uint8_t tx_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_req_t)];
    iris_memcpy(tx_buf, &hdr, sizeof(hdr));
    iris_memcpy(tx_buf + sizeof(hdr), &open_req, sizeof(open_req));

    zx_status_t st = g_zx_channel_write(fs_ch, 0, tx_buf, sizeof(tx_buf), NULL, 0);
    if (st != ZX_OK) return st;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return st;

    uint8_t rx_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_resp_t) + 64];
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(fs_ch, 0, rx_buf, NULL, sizeof(rx_buf), 0, &act_b, &act_h);
    if (st != ZX_OK || act_b < sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_resp_t)) {
        return (st != ZX_OK) ? st : ZX_ERR_IO;
    }

    const iris_msg_hdr_t* rep_hdr = (const iris_msg_hdr_t*)rx_buf;
    if (rep_hdr->status != ZX_OK) return rep_hdr->status;

    const iris_fs_open_resp_t* open_resp = (const iris_fs_open_resp_t*)(rx_buf + sizeof(iris_msg_hdr_t));
    uint32_t vfs_handle = open_resp->vfs_handle;
    uint64_t file_size = open_resp->size;
    if (file_size == 0) return ZX_ERR_NOT_FOUND;

    uint64_t vmo_sz = (file_size + PAGE_SIZE - 1u) & PAGE_MASK;
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    st = g_zx_vmo_create(vmo_sz, 0, &vmo);
    if (st != ZX_OK) return st;

    zx_vaddr_t va = 0;
    st = g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, vmo, 0, vmo_sz, &va);
    if (st != ZX_OK) {
        g_zx_handle_close(vmo);
        return st;
    }

    uint64_t bytes_read = 0;
    uint8_t r_buf[sizeof(iris_msg_hdr_t) + 4096];
    while (bytes_read < file_size) {
        uint32_t chunk = (uint32_t)(file_size - bytes_read);
        if (chunk > 4096u) chunk = 4096u;

        iris_fs_read_req_t r_req;
        r_req.vfs_handle = vfs_handle;
        r_req.count = chunk;

        iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_READ, ++s_fs_req_txid, sizeof(r_req));
        uint8_t r_tx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_read_req_t)];
        iris_memcpy(r_tx, &hdr, sizeof(hdr));
        iris_memcpy(r_tx + sizeof(hdr), &r_req, sizeof(r_req));

        st = g_zx_channel_write(fs_ch, 0, r_tx, sizeof(r_tx), NULL, 0);
        if (st != ZX_OK) break;
        st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
        if (st != ZX_OK) break;

        st = g_zx_channel_read(fs_ch, 0, r_buf, NULL, sizeof(r_buf), 0, &act_b, &act_h);
        if (st != ZX_OK || act_b <= sizeof(iris_msg_hdr_t)) {
            st = ZX_ERR_IO;
            break;
        }

        const iris_msg_hdr_t* rd_hdr = (const iris_msg_hdr_t*)r_buf;
        if (rd_hdr->status != ZX_OK || rd_hdr->payload_len == 0) break;

        iris_memcpy((uint8_t*)(va + bytes_read), r_buf + sizeof(iris_msg_hdr_t), rd_hdr->payload_len);
        bytes_read += rd_hdr->payload_len;
    }

    /* Close file on server */
    iris_fs_close_req_t c_req;
    c_req.vfs_handle = vfs_handle;
    c_req.reserved = 0;
    iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_CLOSE, ++s_fs_req_txid, sizeof(c_req));
    uint8_t c_tx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_close_req_t)];
    iris_memcpy(c_tx, &hdr, sizeof(hdr));
    iris_memcpy(c_tx + sizeof(hdr), &c_req, sizeof(c_req));
    g_zx_channel_write(fs_ch, 0, c_tx, sizeof(c_tx), NULL, 0);
    g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(1)), &obs);
    g_zx_channel_read(fs_ch, 0, r_buf, NULL, sizeof(r_buf), 0, &act_b, &act_h);

    if (bytes_read < file_size) {
        if (g_zx_vmar_unmap) g_zx_vmar_unmap(g_vmar_root_self, va, vmo_sz);
        g_zx_handle_close(vmo);
        return ZX_ERR_IO;
    }

    *out_vmo = vmo;
    *out_size = file_size;
    *out_data = (const uint8_t*)va;
    return ZX_OK;
}

static zx_status_t vfs_write_file_from_buffer(zx_handle_t fs_ch, const char* path,
                                              const void* data, size_t len) {
    if (fs_ch == ZX_HANDLE_INVALID || !path || !data) return ZX_ERR_INVALID_ARGS;

    static uint32_t s_fs_write_txid = 2000;
    iris_fs_open_req_t open_req;
    iris_memset(&open_req, 0, sizeof(open_req));
    open_req.flags = 0x0001u | 0x0008u | 0x0200u; /* VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC */
    open_req.mode  = 0644;
    size_t plen = iris_strlen(path);
    if (plen >= sizeof(open_req.path)) plen = sizeof(open_req.path) - 1;
    iris_memcpy(open_req.path, path, plen);
    open_req.path[plen] = '\0';

    iris_msg_hdr_t hdr;
    iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_OPEN, ++s_fs_write_txid, sizeof(open_req));

    uint8_t tx_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_req_t)];
    iris_memcpy(tx_buf, &hdr, sizeof(hdr));
    iris_memcpy(tx_buf + sizeof(hdr), &open_req, sizeof(open_req));

    zx_status_t st = g_zx_channel_write(fs_ch, 0, tx_buf, sizeof(tx_buf), NULL, 0);
    if (st != ZX_OK) return st;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return st;

    uint8_t rx_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_resp_t) + 64];
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(fs_ch, 0, rx_buf, NULL, sizeof(rx_buf), 0, &act_b, &act_h);
    if (st != ZX_OK || act_b < sizeof(iris_msg_hdr_t) + sizeof(iris_fs_open_resp_t)) {
        return (st != ZX_OK) ? st : ZX_ERR_IO;
    }

    const iris_msg_hdr_t* rep_hdr = (const iris_msg_hdr_t*)rx_buf;
    if (rep_hdr->status != ZX_OK) return rep_hdr->status;

    const iris_fs_open_resp_t* open_resp = (const iris_fs_open_resp_t*)(rx_buf + sizeof(iris_msg_hdr_t));
    uint32_t vfs_handle = open_resp->vfs_handle;

    /* Write data in chunks */
    size_t bytes_written = 0;
    uint8_t w_tx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_write_req_t) + 4096];
    while (bytes_written < len) {
        uint32_t chunk = (uint32_t)(len - bytes_written);
        if (chunk > 4096u) chunk = 4096u;

        iris_fs_write_req_t w_req;
        w_req.vfs_handle = vfs_handle;
        w_req.count      = chunk;

        iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_WRITE, ++s_fs_write_txid,
                          sizeof(w_req) + chunk);
        iris_memcpy(w_tx, &hdr, sizeof(hdr));
        iris_memcpy(w_tx + sizeof(hdr), &w_req, sizeof(w_req));
        iris_memcpy(w_tx + sizeof(hdr) + sizeof(w_req), (const uint8_t*)data + bytes_written, chunk);

        st = g_zx_channel_write(fs_ch, 0, w_tx, (uint32_t)(sizeof(hdr) + sizeof(w_req) + chunk), NULL, 0);
        if (st != ZX_OK) break;

        st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
        if (st != ZX_OK) break;

        uint8_t w_rx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_write_resp_t) + 64];
        st = g_zx_channel_read(fs_ch, 0, w_rx, NULL, sizeof(w_rx), 0, &act_b, &act_h);
        if (st != ZX_OK || act_b < sizeof(iris_msg_hdr_t)) break;

        const iris_msg_hdr_t* wr_hdr = (const iris_msg_hdr_t*)w_rx;
        if (wr_hdr->status != ZX_OK) break;

        bytes_written += chunk;
    }

    /* Close file on server */
    iris_fs_close_req_t c_req;
    c_req.vfs_handle = vfs_handle;
    c_req.reserved   = 0;
    iris_msg_hdr_init(&hdr, IRIS_PROTO_FS, IRIS_FS_OP_CLOSE, ++s_fs_write_txid, sizeof(c_req));
    uint8_t c_tx[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_close_req_t)];
    iris_memcpy(c_tx, &hdr, sizeof(hdr));
    iris_memcpy(c_tx + sizeof(hdr), &c_req, sizeof(c_req));
    g_zx_channel_write(fs_ch, 0, c_tx, sizeof(c_tx), NULL, 0);
    g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(1)), &obs);
    uint8_t c_rx[sizeof(iris_msg_hdr_t) + 64];
    g_zx_channel_read(fs_ch, 0, c_rx, NULL, sizeof(c_rx), 0, &act_b, &act_h);

    return (bytes_written == len) ? ZX_OK : ZX_ERR_IO;
}

static zx_status_t spawn_vfs_binary(zx_handle_t job, zx_handle_t fs_ch, const char* name, const char* path,
                                    int argc, const char* argv[],
                                    const spawn_handle_t* extra, size_t num_extra,
                                    zx_handle_t* out_proc) __attribute__((noinline, unused));
static zx_status_t spawn_vfs_binary(zx_handle_t job, zx_handle_t fs_ch, const char* name, const char* path,
                                    int argc, const char* argv[],
                                    const spawn_handle_t* extra, size_t num_extra,
                                    zx_handle_t* out_proc) {
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    uint64_t sz = 0;
    const uint8_t* data = NULL;
    zx_status_t st = vfs_read_file_to_vmo(fs_ch, path, &vmo, &sz, &data);
    if (st != ZX_OK) {
        close_spawn_handles(extra, num_extra);
        return st;
    }

    zx_handle_t p = ZX_HANDLE_INVALID;
    st = spawn_process_from_elf_ex(job, fs_ch, name, data, (size_t)sz, vmo, argc, argv, extra, num_extra, &p);

    uint64_t vmo_sz = (sz + PAGE_SIZE - 1u) & PAGE_MASK;
    if (g_zx_vmar_unmap) g_zx_vmar_unmap(g_vmar_root_self, (zx_vaddr_t)data, vmo_sz);
    g_zx_handle_close(vmo);
    if (st == ZX_OK) {
        log_proc_spawn(p, path, argc, argv);
        if (out_proc) {
            *out_proc = p;
        } else {
            g_zx_handle_close(p);
        }
    }
    return st;
}

static void register_blk_client(zx_handle_t blk_ch, zx_handle_t new_srv) {
    iris_msg_hdr_t req; iris_msg_hdr_init(&req, IRIS_PROTO_DRIVER, IRIS_BLK_OP_GET_INFO, 1, 0);
    g_zx_channel_write(blk_ch, 0, &req, sizeof(req), &new_srv, 1);
    zx_signals_t obs = 0; g_zx_object_wait_one(blk_ch, ZX_CHANNEL_READABLE, ZX_TIME_INFINITE, &obs);
    uint8_t rep[256]; uint32_t act_b = 0, act_h = 0;
    g_zx_channel_read(blk_ch, 0, rep, NULL, sizeof(rep), 0, &act_b, &act_h);
}

static void register_gpu_client(zx_handle_t gpu_ch, zx_handle_t new_srv) {
    if (gpu_ch == ZX_HANDLE_INVALID || new_srv == ZX_HANDLE_INVALID) {
        if (new_srv != ZX_HANDLE_INVALID && g_zx_handle_close) g_zx_handle_close(new_srv);
        return;
    }
    iris_msg_hdr_t req; iris_msg_hdr_init(&req, IRIS_PROTO_DRIVER, IRIS_GPU_OP_GET_INFO, 2, 0);
    g_zx_channel_write(gpu_ch, 0, &req, sizeof(req), &new_srv, 1);
    zx_signals_t obs = 0; g_zx_object_wait_one(gpu_ch, ZX_CHANNEL_READABLE, ZX_TIME_INFINITE, &obs);
    uint8_t rep[256]; zx_handle_t ret_hnd = ZX_HANDLE_INVALID; uint32_t act_b = 0, act_h = 0;
    g_zx_channel_read(gpu_ch, 0, rep, &ret_hnd, sizeof(rep), 1, &act_b, &act_h);
    if (act_h > 0 && ret_hnd != ZX_HANDLE_INVALID) {
        g_zx_handle_close(ret_hnd);
    }
}

static zx_handle_t request_pty_client_channel(zx_handle_t pty_ch) {
    if (pty_ch == ZX_HANDLE_INVALID) return ZX_HANDLE_INVALID;
    static uint32_t s_pty_txid = 500;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_PTY, IRIS_PTY_OP_OPEN_CLIENT, ++s_pty_txid, 0);

    zx_status_t st = g_zx_channel_write(pty_ch, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(pty_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    uint8_t rep[sizeof(iris_msg_hdr_t) + 64];
    zx_handle_t cli = ZX_HANDLE_INVALID;
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(pty_ch, 0, rep, &cli, sizeof(rep), 1, &act_b, &act_h);
    if (st != ZX_OK || act_h < 1) {
        if (cli != ZX_HANDLE_INVALID) g_zx_handle_close(cli);
        return ZX_HANDLE_INVALID;
    }
    return cli;
}

static zx_handle_t request_fs_client_channel(zx_handle_t fs_ch) {
    if (fs_ch == ZX_HANDLE_INVALID) return ZX_HANDLE_INVALID;
    static uint32_t s_fs_txid = 600;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_OPEN_CLIENT, ++s_fs_txid, 0);

    zx_status_t st = g_zx_channel_write(fs_ch, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    uint8_t rep[sizeof(iris_msg_hdr_t) + 64];
    zx_handle_t cli = ZX_HANDLE_INVALID;
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(fs_ch, 0, rep, &cli, sizeof(rep), 1, &act_b, &act_h);
    if (st != ZX_OK || act_h < 1) {
        if (cli != ZX_HANDLE_INVALID) g_zx_handle_close(cli);
        return ZX_HANDLE_INVALID;
    }
    return cli;
}

static zx_handle_t request_net_client_channel(zx_handle_t net_ch) {
    if (net_ch == ZX_HANDLE_INVALID) return ZX_HANDLE_INVALID;
    static uint32_t s_net_txid = 900;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_NET, IRIS_NET_OP_OPEN_CLIENT, ++s_net_txid, 0);

    zx_status_t st = g_zx_channel_write(net_ch, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(net_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return ZX_HANDLE_INVALID;

    uint8_t rep[sizeof(iris_msg_hdr_t) + 64];
    zx_handle_t cli = ZX_HANDLE_INVALID;
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(net_ch, 0, rep, &cli, sizeof(rep), 1, &act_b, &act_h);
    if (st != ZX_OK || act_h < 1) {
        if (cli != ZX_HANDLE_INVALID) g_zx_handle_close(cli);
        return ZX_HANDLE_INVALID;
    }
    return cli;
}

static zx_status_t confirm_boot_with_fshost(zx_handle_t fs_ch) {
    if (fs_ch == ZX_HANDLE_INVALID) return ZX_ERR_BAD_HANDLE;
    static uint32_t s_confirm_txid = 700;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_CONFIRM_BOOT, ++s_confirm_txid, 0);

    zx_status_t st = g_zx_channel_write(fs_ch, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) return st;

    zx_signals_t obs = 0;
    st = g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE, iris_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK) return st;

    iris_msg_hdr_t rep;
    uint32_t act_b = 0, act_h = 0;
    st = g_zx_channel_read(fs_ch, 0, &rep, NULL, sizeof(rep), 0, &act_b, &act_h);
    if (st != ZX_OK || act_b < sizeof(iris_msg_hdr_t)) return ZX_ERR_IO;
    return rep.status;
}

#if defined(__x86_64__)
static inline void rtc_outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t rtc_inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
#endif

static void init_hardware_rtc(void) {
#if defined(__x86_64__)
    if (!g_zx_ioports_request || !g_zx_clock_adjust || g_root_resource == ZX_HANDLE_INVALID) return;
    if (g_zx_ioports_request(g_root_resource, 0x70, 2) != ZX_OK) {
        log_status(STATUS_WARN, "init", "Failed to request RTC I/O ports 0x70-0x71; using fallback UTC epoch.");
        uint64_t fallback_epoch = 1704067200ULL; /* 2024-01-01 00:00:00 UTC */
        zx_time_t monotonic = g_zx_clock_get_monotonic ? g_zx_clock_get_monotonic() : 0;
        int64_t offset = (int64_t)(fallback_epoch * 1000000000ULL) - (int64_t)monotonic;
        g_zx_clock_adjust(g_root_resource, ZX_CLOCK_UTC, offset);
        return;
    }

    /* Wait if update in progress (reg A bit 7) */
    for (int i = 0; i < 1000; i++) {
        rtc_outb(0x70, 0x0A);
        if (!(rtc_inb(0x71) & 0x80)) break;
    }

    rtc_outb(0x70, 0x00); uint8_t sec      = rtc_inb(0x71);
    rtc_outb(0x70, 0x02); uint8_t min      = rtc_inb(0x71);
    rtc_outb(0x70, 0x04); uint8_t raw_hour = rtc_inb(0x71);
    rtc_outb(0x70, 0x07); uint8_t day      = rtc_inb(0x71);
    rtc_outb(0x70, 0x08); uint8_t mon      = rtc_inb(0x71);
    rtc_outb(0x70, 0x09); uint8_t year     = rtc_inb(0x71);
    rtc_outb(0x70, 0x0B); uint8_t regb     = rtc_inb(0x71);

    bool is_24h = (regb & 0x02) != 0;
    bool bcd    = !(regb & 0x04);

    bool is_pm   = false;
    uint8_t hour = raw_hour;
    if (!is_24h) {
        is_pm = (raw_hour & 0x80) != 0;
        hour  = raw_hour & 0x7F;
    }

    if (bcd) {
        sec  = ((sec >> 4) * 10) + (sec & 0x0F);
        min  = ((min >> 4) * 10) + (min & 0x0F);
        hour = ((hour >> 4) * 10) + (hour & 0x0F);
        day  = ((day >> 4) * 10) + (day & 0x0F);
        mon  = ((mon >> 4) * 10) + (mon & 0x0F);
        year = ((year >> 4) * 10) + (year & 0x0F);
    }

    if (!is_24h) {
        if (is_pm && hour < 12) {
            hour += 12;
        } else if (!is_pm && hour == 12) {
            hour = 0;
        }
    }

    uint16_t full_year = 2000 + (uint16_t)year;
    if (full_year < 2024) full_year += 100;

    static const uint64_t days_before_month[] = {
        0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
    };
    uint64_t days = 0;
    for (uint16_t y = 1970; y < full_year; ++y) {
        bool leap = ((y % 4 == 0) && (y % 100 != 0)) || (y % 400 == 0);
        days += leap ? 366 : 365;
    }
    if (mon >= 1 && mon <= 12) {
        days += days_before_month[mon];
        bool leap = ((full_year % 4 == 0) && (full_year % 100 != 0)) || (full_year % 400 == 0);
        if (mon > 2 && leap) days++;
    }
    if (day >= 1) days += (day - 1);

    uint64_t epoch_sec = days * 86400ULL + (uint64_t)hour * 3600ULL + (uint64_t)min * 60ULL + sec;

    /* Validate sanity of decoded values; fallback to baseline if corrupted */
    if (sec > 59 || min > 59 || hour > 23 || mon < 1 || mon > 12 || day < 1 || day > 31 || full_year > 2100) {
        log_status(STATUS_WARN, "init", "Corrupt CMOS RTC values (%04u-%02u-%02u %02u:%02u:%02u); using fallback.",
                   full_year, mon, day, hour, min, sec);
        epoch_sec = 1704067200ULL;
    }

    zx_time_t monotonic = g_zx_clock_get_monotonic ? g_zx_clock_get_monotonic() : 0;
    int64_t offset = (int64_t)(epoch_sec * 1000000000ULL) - (int64_t)monotonic;
    g_zx_clock_adjust(g_root_resource, ZX_CLOCK_UTC, offset);
    log_status(STATUS_OKAY, "init", "Synchronized hardware RTC clock (UTC %04u-%02u-%02u %02u:%02u:%02u).",
               full_year, mon, day, hour, min, sec);
#elif defined(__aarch64__)
    if (!g_zx_vmo_create_physical || !g_zx_vmar_map || !g_zx_vmar_unmap || !g_zx_clock_adjust ||
        g_root_resource == ZX_HANDLE_INVALID || g_vmar_root_self == ZX_HANDLE_INVALID) {
        return;
    }
    /* QEMU ARM64 'virt' PL031 RTC MMIO base = 0x09010000, RTCDR (Unix epoch seconds) at +0x00 */
    zx_handle_t rtc_vmo = ZX_HANDLE_INVALID;
    zx_status_t st = g_zx_vmo_create_physical(g_root_resource, 0x09010000ULL, 4096, &rtc_vmo);
    uint32_t epoch_sec = 0;

    if (st == ZX_OK) {
        zx_vaddr_t rtc_va = 0;
        st = g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ | ZX_VM_MAP_RANGE, 0, rtc_vmo, 0, 4096, &rtc_va);
        if (st == ZX_OK && rtc_va != 0) {
            epoch_sec = *(volatile const uint32_t*)(rtc_va + 0x00);
            g_zx_vmar_unmap(g_vmar_root_self, rtc_va, 4096);
        } else {
            log_status(STATUS_WARN, "init", "Failed to map PL031 RTC MMIO (st=%d); using fallback UTC epoch.", st);
        }
        g_zx_handle_close(rtc_vmo);
    } else {
        log_status(STATUS_WARN, "init", "Failed to create physical VMO for PL031 RTC (st=%d); using fallback UTC epoch.", st);
    }

    if (epoch_sec == 0) {
        /* Baseline fallback: 2024-01-01 00:00:00 UTC (1704067200) */
        epoch_sec = 1704067200u;
        log_status(STATUS_WARN, "init", "Defaulting hardware clock to baseline UTC epoch %u.", epoch_sec);
    }

    zx_time_t monotonic = g_zx_clock_get_monotonic ? g_zx_clock_get_monotonic() : 0;
    int64_t offset = (int64_t)((uint64_t)epoch_sec * 1000000000ULL) - (int64_t)monotonic;
    g_zx_clock_adjust(g_root_resource, ZX_CLOCK_UTC, offset);
    if (epoch_sec != 1704067200u) {
        log_status(STATUS_OKAY, "init", "Synchronized PL031 hardware RTC clock (UTC epoch %u).", epoch_sec);
    }
#endif
}

static void send_compositor_boot_stage(zx_handle_t comp_ch, uint32_t stage, zx_handle_t fs_ch_for_comp) {
    if (comp_ch == ZX_HANDLE_INVALID) {
        if (fs_ch_for_comp != ZX_HANDLE_INVALID) g_zx_handle_close(fs_ch_for_comp);
        return;
    }
    static uint32_t txid = 800;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_compositor_boot_stage_req_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)buf;
    iris_compositor_boot_stage_req_t* req = (iris_compositor_boot_stage_req_t*)(buf + sizeof(iris_msg_hdr_t));
    iris_msg_hdr_init(hdr, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_SET_BOOT_STAGE, txid++,
                      sizeof(iris_compositor_boot_stage_req_t));
    req->stage = stage;

    uint32_t nh = (fs_ch_for_comp != ZX_HANDLE_INVALID) ? 1u : 0u;
    zx_status_t st = g_zx_channel_write(comp_ch, 0, buf, sizeof(buf),
                                        nh ? &fs_ch_for_comp : NULL, nh);
    if (st == ZX_OK) {
        zx_signals_t obs = 0;
        if (g_zx_object_wait_one(comp_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                 iris_deadline_after(5000000000ULL), &obs) == ZX_OK &&
            (obs & ZX_CHANNEL_READABLE)) {
            iris_msg_hdr_t rep;
            uint32_t ab = 0, ah = 0;
            g_zx_channel_read(comp_ch, 0, &rep, NULL, sizeof(rep), 0, &ab, &ah);
        }
    } else if (fs_ch_for_comp != ZX_HANDLE_INVALID) {
        g_zx_handle_close(fs_ch_for_comp);
    }
}

static void send_fshost_user_logout(zx_handle_t fs_ch) {
    if (fs_ch == ZX_HANDLE_INVALID) return;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_USER_LOGOUT, 704, 0);
    if (g_zx_channel_write(fs_ch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                 iris_deadline_after(3000000000ULL), &obs) == ZX_OK &&
            (obs & ZX_CHANNEL_READABLE)) {
            iris_msg_hdr_t rep;
            uint32_t ab = 0, ah = 0;
            g_zx_channel_read(fs_ch, 0, &rep, NULL, sizeof(rep), 0, &ab, &ah);
        }
    }
}

static void send_crypt_lock(zx_handle_t crypt_ch) {
    if (crypt_ch == ZX_HANDLE_INVALID) return;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_CRYPT, IRIS_CRYPT_OP_LOCK, 702, 0);
    if (g_zx_channel_write(crypt_ch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (g_zx_object_wait_one(crypt_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                 iris_deadline_after(2000000000ULL), &obs) == ZX_OK &&
            (obs & ZX_CHANNEL_READABLE)) {
            iris_msg_hdr_t rep;
            uint32_t ab = 0, ah = 0;
            g_zx_channel_read(crypt_ch, 0, &rep, NULL, sizeof(rep), 0, &ab, &ah);
        }
    }
}

static void send_fshost_sync(zx_handle_t fs_ch) {
    if (fs_ch == ZX_HANDLE_INVALID) return;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_SYNC, 703, 0);
    if (g_zx_channel_write(fs_ch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (g_zx_object_wait_one(fs_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                 iris_deadline_after(3000000000ULL), &obs) == ZX_OK &&
            (obs & ZX_CHANNEL_READABLE)) {
            iris_msg_hdr_t rep;
            uint32_t ab = 0, ah = 0;
            g_zx_channel_read(fs_ch, 0, &rep, NULL, sizeof(rep), 0, &ab, &ah);
        }
    }
}

static void stop_process_gracefully(const char* name, zx_handle_t* proc, zx_handle_t* ch, bool kill_first) {
    if (ch && *ch != ZX_HANDLE_INVALID) {
        g_zx_handle_close(*ch);
        *ch = ZX_HANDLE_INVALID;
    }
    if (proc && *proc != ZX_HANDLE_INVALID) {
        if (kill_first && g_zx_task_kill) {
            g_zx_task_kill(*proc);
        }
        zx_signals_t obs = 0;
        zx_status_t wst = g_zx_object_wait_one(*proc, ZX_PROCESS_TERMINATED,
                                               iris_deadline_after(2000000000ULL), &obs);
        if (wst != ZX_OK && !kill_first && g_zx_task_kill) {
            g_zx_task_kill(*proc);
            g_zx_object_wait_one(*proc, ZX_PROCESS_TERMINATED,
                                 iris_deadline_after(1000000000ULL), &obs);
        }
        g_zx_handle_close(*proc);
        *proc = ZX_HANDLE_INVALID;
        log_status(STATUS_OKAY, "init", "Stopped %s cleanly.", name);
    }
}

static void kill_and_wait_job(zx_handle_t* job_ptr) {
    if (!job_ptr || *job_ptr == ZX_HANDLE_INVALID) return;
    zx_handle_t job = *job_ptr;
    if (g_zx_task_kill) {
        g_zx_task_kill(job);
    }
    if (g_zx_object_wait_one) {
        zx_time_t deadline = iris_deadline_after(2000000000ULL);
        zx_signals_t obs = 0;
        zx_status_t wst = g_zx_object_wait_one(job, ZX_JOB_NO_PROCESSES, deadline, &obs);
        if (wst == ZX_OK && !(obs & ZX_JOB_NO_JOBS)) {
            g_zx_object_wait_one(job, ZX_JOB_NO_JOBS, deadline, &obs);
        }
    }
    g_zx_handle_close(job);
    *job_ptr = ZX_HANDLE_INVALID;
}

/* ==============================================================================
 * Freestanding Dynamic Array & Zircon Port Supervision Helpers (Zero Static Caps)
 * ============================================================================== */

static zx_handle_t g_init_port = ZX_HANDLE_INVALID;

static void* init_grow_array(void* old_ptr, size_t old_cap, size_t new_cap, size_t elem_size) {
    if (!g_zx_vmo_create || !g_zx_vmar_map || !g_vmar_root_self || new_cap == 0 || elem_size == 0) {
        return NULL;
    }
    size_t new_bytes = ((new_cap * elem_size) + PAGE_SIZE - 1ULL) & PAGE_MASK;
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    if (g_zx_vmo_create(new_bytes, 0, &vmo) != ZX_OK) return NULL;
    zx_vaddr_t va = 0;
    zx_status_t st = g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                                   0, vmo, 0, new_bytes, &va);
    g_zx_handle_close(vmo);
    if (st != ZX_OK) return NULL;

    void* new_ptr = (void*)va;
    iris_memset(new_ptr, 0, new_bytes);
    if (old_ptr && old_cap > 0) {
        size_t old_bytes = ((old_cap * elem_size) + PAGE_SIZE - 1ULL) & PAGE_MASK;
        iris_memcpy(new_ptr, old_ptr, old_cap * elem_size);
        if (g_zx_vmar_unmap) {
            g_zx_vmar_unmap(g_vmar_root_self, (zx_vaddr_t)old_ptr, old_bytes);
        }
    }
    return new_ptr;
}

static inline uint64_t make_port_key(uint32_t kind, uint32_t slot) {
    return ((uint64_t)kind << 32) | (uint64_t)slot;
}

static void arm_port_wait(zx_handle_t h, uint32_t kind, uint32_t slot, zx_signals_t signals) {
    if (g_init_port == ZX_HANDLE_INVALID || h == ZX_HANDLE_INVALID || !g_zx_object_wait_async) return;
    g_zx_object_wait_async(h, g_init_port, make_port_key(kind, slot), signals, 0);
}

static zx_handle_t* g_sys_ctrl_srvs = NULL;
static size_t       g_sys_ctrl_cap  = 0;

typedef struct tracked_app {
    zx_handle_t proc;
    zx_handle_t job;
    zx_koid_t   pid;
    uint32_t    session_id;
    char        name[32];
    char        path[128];
} tracked_app_t;
static tracked_app_t* g_tracked_apps = NULL;
static size_t         g_tracked_apps_cap = 0;

static void track_session_app(zx_handle_t proc, zx_handle_t job, uint32_t session_id,
                              const char* name, const char* path) {
    if (proc == ZX_HANDLE_INVALID) {
        if (job != ZX_HANDLE_INVALID) g_zx_handle_close(job);
        return;
    }
    size_t slot = g_tracked_apps_cap;
    for (size_t i = 0; i < g_tracked_apps_cap; ++i) {
        if (g_tracked_apps[i].proc == ZX_HANDLE_INVALID) {
            slot = i;
            break;
        }
    }
    if (slot == g_tracked_apps_cap) {
        size_t new_cap = (g_tracked_apps_cap == 0) ? 32 : g_tracked_apps_cap * 2;
        tracked_app_t* grown = (tracked_app_t*)init_grow_array(
            g_tracked_apps, g_tracked_apps_cap, new_cap, sizeof(tracked_app_t));
        if (!grown) {
            g_zx_handle_close(proc);
            if (job != ZX_HANDLE_INVALID) g_zx_handle_close(job);
            return;
        }
        g_tracked_apps = grown;
        g_tracked_apps_cap = new_cap;
    }
    g_tracked_apps[slot].proc       = proc;
    g_tracked_apps[slot].job        = job;
    g_tracked_apps[slot].pid        = get_handle_koid(proc);
    g_tracked_apps[slot].session_id = session_id;
    iris_memset(g_tracked_apps[slot].name, 0, sizeof(g_tracked_apps[slot].name));
    iris_memset(g_tracked_apps[slot].path, 0, sizeof(g_tracked_apps[slot].path));
    if (name) {
        for (size_t k = 0; k < sizeof(g_tracked_apps[slot].name) - 1 && name[k] != '\0'; ++k) {
            g_tracked_apps[slot].name[k] = name[k];
        }
    }
    if (path) {
        for (size_t k = 0; k < sizeof(g_tracked_apps[slot].path) - 1 && path[k] != '\0'; ++k) {
            g_tracked_apps[slot].path[k] = path[k];
        }
    }
    arm_port_wait(proc, 8, (uint32_t)slot, ZX_PROCESS_TERMINATED);
}

static zx_handle_t create_sys_ctrl_client(void) {
    if (!g_zx_channel_create) return ZX_HANDLE_INVALID;
    size_t slot = g_sys_ctrl_cap;
    for (size_t i = 0; i < g_sys_ctrl_cap; ++i) {
        if (g_sys_ctrl_srvs[i] == ZX_HANDLE_INVALID) {
            slot = i;
            break;
        }
    }
    if (slot == g_sys_ctrl_cap) {
        size_t new_cap = (g_sys_ctrl_cap == 0) ? 32 : g_sys_ctrl_cap * 2;
        zx_handle_t* grown = (zx_handle_t*)init_grow_array(
            g_sys_ctrl_srvs, g_sys_ctrl_cap, new_cap, sizeof(zx_handle_t));
        if (!grown) return ZX_HANDLE_INVALID;
        g_sys_ctrl_srvs = grown;
        g_sys_ctrl_cap = new_cap;
    }
    zx_handle_t srv = ZX_HANDLE_INVALID, cli = ZX_HANDLE_INVALID;
    if (g_zx_channel_create(0, &srv, &cli) != ZX_OK) return ZX_HANDLE_INVALID;
    g_sys_ctrl_srvs[slot] = srv;
    arm_port_wait(srv, 0, (uint32_t)slot, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED);
    return cli;
}

static bool query_kmem_stats(iris_sys_mem_stats_t* out) {
    if (!out) return false;
    iris_memset(out, 0, sizeof(*out));
    if (g_root_resource == ZX_HANDLE_INVALID || !g_zx_object_get_info) return false;
    zx_info_kmem_stats_t ks;
    iris_memset(&ks, 0, sizeof(ks));
    if (g_zx_object_get_info(g_root_resource, ZX_INFO_KMEM_STATS, &ks, sizeof(ks), NULL, NULL) != ZX_OK) {
        return false;
    }
    out->total_bytes = ks.total_bytes;
    out->free_bytes  = ks.free_bytes;
    /* Keep user-space OOM warning (~11% of RAM, ~56 MB on 512 MB) well above
     * Zircon's emergency kernel.oom.redline-mb=16 floor so the Force Quit
     * Applications dialog always prompts the user before any process is killed. */
    uint64_t thresh  = ks.total_bytes / 9ULL;
    if (thresh > (64ULL * 1024ULL * 1024ULL)) thresh = 64ULL * 1024ULL * 1024ULL;
    if (thresh < (36ULL * 1024ULL * 1024ULL)) thresh = 36ULL * 1024ULL * 1024ULL;
    out->low_mem_threshold = thresh;
    return true;
}

static void notify_compositor_oom(zx_handle_t comp_ch) {
    if (comp_ch == ZX_HANDLE_INVALID || !g_zx_channel_write) return;
    iris_msg_hdr_t oreq;
    iris_msg_hdr_init(&oreq, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_SHOW_OOM, 0x7102u, 0);
    g_zx_channel_write(comp_ch, 0, &oreq, sizeof(oreq), NULL, 0);
}

static zx_status_t spawn_compositor(zx_handle_t gpu_ch, zx_handle_t fs_ch,
                                    zx_handle_t sys_ctrl_cli,
                                    zx_handle_t pty_ch,
                                    bool boot_splash,
                                    bool show_crash_dialog,
                                    zx_handle_t* out_comp_client,
                                    zx_handle_t* out_proc_comp) {
    if (out_comp_client) *out_comp_client = ZX_HANDLE_INVALID;
    if (out_proc_comp) *out_proc_comp = ZX_HANDLE_INVALID;

    zx_handle_t gpu_for_comp = ZX_HANDLE_INVALID, gpu_srv_comp = ZX_HANDLE_INVALID;
    g_zx_channel_create(0, &gpu_for_comp, &gpu_srv_comp);
    register_gpu_client(gpu_ch, gpu_srv_comp);

    zx_handle_t comp_fs_client = (fs_ch != ZX_HANDLE_INVALID) ? request_fs_client_channel(fs_ch) : ZX_HANDLE_INVALID;

    zx_handle_t comp_client = ZX_HANDLE_INVALID, comp_server = ZX_HANDLE_INVALID;
    g_zx_channel_create(0, &comp_client, &comp_server);

    spawn_handle_t comp_hnds[8];
    size_t num_comp_hnds = 0;
    comp_hnds[num_comp_hnds++] = (spawn_handle_t){ comp_server,  PA_HND(PA_USER0, 0) };
    comp_hnds[num_comp_hnds++] = (spawn_handle_t){ gpu_for_comp, PA_HND(PA_USER1, 0) };
    if (comp_fs_client != ZX_HANDLE_INVALID) {
        comp_hnds[num_comp_hnds++] = (spawn_handle_t){ comp_fs_client, PA_HND(PA_NS_DIR, 0) };
    }
    if (g_root_resource != ZX_HANDLE_INVALID) {
        zx_handle_t root_res_comp = ZX_HANDLE_INVALID;
        if (g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_comp) == ZX_OK) {
            comp_hnds[num_comp_hnds++] = (spawn_handle_t){ root_res_comp, PA_HND(PA_RESOURCE, 0) };
        }
    }
    (void)sys_ctrl_cli;
    zx_handle_t comp_sys_cli = create_sys_ctrl_client();
    if (comp_sys_cli != ZX_HANDLE_INVALID) {
        comp_hnds[num_comp_hnds++] = (spawn_handle_t){ comp_sys_cli, PA_HND(PA_USER2, 1) };
    }
    zx_handle_t comp_pty_client = (pty_ch != ZX_HANDLE_INVALID) ? request_pty_client_channel(pty_ch) : ZX_HANDLE_INVALID;
    if (comp_pty_client != ZX_HANDLE_INVALID) {
        comp_hnds[num_comp_hnds++] = (spawn_handle_t){ comp_pty_client, PA_HND(PA_USER0, 2) };
    }

    const char* comp_argv[3];
    int comp_argc = 0;
    comp_argv[comp_argc++] = "iris_compositor";
    if (boot_splash) comp_argv[comp_argc++] = "--boot-splash";
    if (show_crash_dialog) comp_argv[comp_argc++] = "--show-crash-dialog";

    zx_handle_t proc_comp = ZX_HANDLE_INVALID;
    zx_status_t st = spawn_bootfs_binary(g_job_servers, "iris_compositor", "bin/iris_compositor",
                                         comp_argc, comp_argv, comp_hnds, num_comp_hnds, &proc_comp);

    if (st == ZX_OK) {
        if (out_comp_client) *out_comp_client = comp_client;
        if (out_proc_comp)   *out_proc_comp   = proc_comp;
    } else {
        if (comp_client != ZX_HANDLE_INVALID) g_zx_handle_close(comp_client);
    }
    return st;
}

static zx_status_t spawn_session_app(zx_handle_t term_job,
                                     zx_handle_t fshost_client,
                                     zx_handle_t pty_client,
                                     zx_handle_t comp_client,
                                     zx_handle_t sys_ctrl_cli,
                                     zx_handle_t net_client,
                                     zx_handle_t opt_comp_cli,
                                     const char* app_id,
                                     const char* bin_path,
                                     bool is_guest,
                                     const char* username,
                                     zx_handle_t* out_proc) {
    if (!app_id || app_id[0] == '\0' || !bin_path || bin_path[0] == '\0' || !out_proc) {
        if (opt_comp_cli != ZX_HANDLE_INVALID && g_zx_handle_close) g_zx_handle_close(opt_comp_cli);
        return ZX_ERR_INVALID_ARGS;
    }
    *out_proc = ZX_HANDLE_INVALID;
    if (fshost_client == ZX_HANDLE_INVALID || pty_client == ZX_HANDLE_INVALID ||
        (opt_comp_cli == ZX_HANDLE_INVALID && comp_client == ZX_HANDLE_INVALID)) {
        if (opt_comp_cli != ZX_HANDLE_INVALID && g_zx_handle_close) g_zx_handle_close(opt_comp_cli);
        return ZX_ERR_UNAVAILABLE;
    }

    if (opt_comp_cli != ZX_HANDLE_INVALID && g_zx_handle_close) {
        g_zx_handle_close(opt_comp_cli);
    }
    zx_handle_t app_fs_client   = request_fs_client_channel(fshost_client);
    zx_handle_t app_pty_client  = request_pty_client_channel(pty_client);
    zx_handle_t app_net_client  = request_net_client_channel(net_client);
    (void)comp_client;
    (void)sys_ctrl_cli;
    zx_handle_t sys_dup_app     = create_sys_ctrl_client();

    spawn_handle_t app_hnds[4];
    size_t num_app_hnds = 0;
    if (app_fs_client != ZX_HANDLE_INVALID)  app_hnds[num_app_hnds++] = (spawn_handle_t){ app_fs_client,  PA_HND(PA_NS_DIR, 0) };
    if (app_pty_client != ZX_HANDLE_INVALID) app_hnds[num_app_hnds++] = (spawn_handle_t){ app_pty_client, PA_HND(PA_USER0, 0) };
    if (sys_dup_app != ZX_HANDLE_INVALID)    app_hnds[num_app_hnds++] = (spawn_handle_t){ sys_dup_app,    PA_HND(PA_USER2, 1) };
    if (app_net_client != ZX_HANDLE_INVALID) app_hnds[num_app_hnds++] = (spawn_handle_t){ app_net_client, PA_HND(PA_USER2, 2) };

    const char* app_argv[4];
    int app_argc = 0;
    app_argv[app_argc++] = app_id;
    if (is_guest) {
        app_argv[app_argc++] = "--guest";
    } else if (username && username[0] != '\0') {
        app_argv[app_argc++] = "--user";
        app_argv[app_argc++] = username;
    }
    app_argv[app_argc] = NULL;

    return spawn_vfs_binary(term_job, fshost_client, app_id, bin_path,
                            app_argc, app_argv, app_hnds, num_app_hnds, out_proc);
}

/* ==============================================================================
 * Bootstrap Supervisor Entry Point
 * ============================================================================== */

__attribute__((noreturn)) void _start(void* start_arg, void* vdso_base) {
    if (vdso_base != NULL) {
        g_vdso_base_self = (uintptr_t)vdso_base;
        vdso_init((uintptr_t)vdso_base);
    }

    zx_handle_t bootstrap_channel = (zx_handle_t)(uintptr_t)start_arg;
    uint8_t msg_buf[IRIS_BOOTSTRAP_MSG_BYTES] __attribute__((aligned(8)));
    zx_handle_t handles[IRIS_BOOTSTRAP_MAX_HANDLES];
    uint32_t act_bytes = 0, act_handles = 0;

    zx_status_t st = g_zx_channel_read(bootstrap_channel, 0, msg_buf, handles, sizeof(msg_buf),
                                       IRIS_BOOTSTRAP_MAX_HANDLES, &act_bytes, &act_handles);

    if (st == ZX_OK && act_bytes >= sizeof(zx_proc_args_t)) {
        const zx_proc_args_t* args = (const zx_proc_args_t*)msg_buf;
        if (args->protocol == ZX_PROCARGS_PROTOCOL && args->version == ZX_PROCARGS_VERSION) {
            const uint32_t* info = (const uint32_t*)(msg_buf + args->handle_info_off);
            for (uint32_t i = 0; i < act_handles; i++) {
                if (info[i] == PA_HND(PA_RESOURCE, 0)) g_root_resource = handles[i];
                else if (info[i] == PA_HND(PA_VMO_BOOTFS, 0)) g_bootfs_vmo = handles[i];
                else if (info[i] == PA_HND(PA_JOB_DEFAULT, 0)) g_root_job = handles[i];
                else if (info[i] == PA_HND(PA_VMO_VDSO, 0)) g_vdso_vmo = handles[i];
                else if (info[i] == PA_HND(PA_VMAR_ROOT, 0)) g_vmar_root_self = handles[i];
            }

            /* Extract kernel command-line environment strings */
            if (args->environ_num > 0 && args->environ_off >= sizeof(zx_proc_args_t) &&
                args->environ_off < act_bytes) {
                const char* env_buf = (const char*)(msg_buf + args->environ_off);
                size_t env_len = (size_t)(act_bytes - args->environ_off);
                parse_kernel_cmdline(env_buf, env_len, args->environ_num);
            }
        }
    }
    if (bootstrap_channel != ZX_HANDLE_INVALID) g_zx_handle_close(bootstrap_channel);

    st = g_zx_debuglog_create(g_root_resource, 0, &g_debuglog_handle);
    if (st == ZX_OK) {
        init_hardware_rtc();

        log_line("  _      _      ____   _____ ");
        log_line(" (_)    (_)    / __ \\ / ____|");
        log_line("  _ _ __ _ ___| |  | | (___  ");
        log_line(" | | '__| / __| |  | |\\___ \\ ");
        log_line(" | | |  | \\__ \\ |__| |____) |");
        log_line(" |_|_|  |_|___/\\____/|_____/ ");

        char node_line[64];
        snprintf(node_line, sizeof(node_line), "System Node: %s (%s)", IRIS_SYSTEM_NODE, IRIS_ARCH_NAME);
        log_line(node_line);

        /* 1. Extract root capabilities from userboot */
        if (g_root_resource != ZX_HANDLE_INVALID) log_status(STATUS_OKAY, "init", "Extracted Root Resource capability.");
        if (g_bootfs_vmo != ZX_HANDLE_INVALID)    log_status(STATUS_OKAY, "init", "Extracted BOOTFS VMO capability.");
        if (g_root_job != ZX_HANDLE_INVALID) {
            log_status(STATUS_OKAY, "init", "Extracted Root Job capability.");
            if (g_zx_job_create != NULL) {
                zx_status_t sjd = g_zx_job_create(g_root_job, 0, &g_job_drivers);
                if (sjd == ZX_OK) {
                    log_status(STATUS_OKAY, "init", "Created sandboxed Drivers Job.");
                } else {
                    log_status(STATUS_FAIL, "init", "Failed to create Drivers Job (%d).", sjd);
                    g_job_drivers = g_root_job;
                }
                zx_status_t sjs = g_zx_job_create(g_root_job, 0, &g_job_servers);
                if (sjs == ZX_OK) {
                    log_status(STATUS_OKAY, "init", "Created sandboxed System Servers Job.");
                } else {
                    log_status(STATUS_FAIL, "init", "Failed to create System Servers Job (%d).", sjs);
                    g_job_servers = g_root_job;
                }
                zx_status_t sja = g_zx_job_create(g_root_job, 0, &g_job_apps);
                if (sja == ZX_OK) {
                    log_status(STATUS_OKAY, "init", "Created sandboxed Applications Job.");
                } else {
                    log_status(STATUS_FAIL, "init", "Failed to create Applications Job (%d).", sja);
                    g_job_apps = g_root_job;
                }
            } else {
                g_job_drivers = g_root_job;
                g_job_servers = g_root_job;
                g_job_apps    = g_root_job;
            }
        }
        if (g_vdso_vmo != ZX_HANDLE_INVALID)      log_status(STATUS_OKAY, "init", "Extracted vDSO VMO capability.");
        if (g_vmar_root_self != ZX_HANDLE_INVALID)log_status(STATUS_OKAY, "init", "Extracted Root VMAR capability.");
        log_status(STATUS_OKAY, "init", "Parsed kernel cmdline (iris.mode=\"%s\", iris.slot=\"%s\").",
                   g_iris_mode, g_iris_slot);

        /* Map BOOTFS VMO */
        uint64_t bsize = 0; g_zx_vmo_get_size(g_bootfs_vmo, &bsize);
        zx_vaddr_t baddr = 0; g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ, 0, g_bootfs_vmo, 0, bsize, &baddr);
        g_bootfs_data = (const uint8_t*)baddr;

        /* 2. Scan PCIe ECAM for VirtIO devices */
        uint64_t ecam_phys = pci_get_default_ecam_base();
        zx_handle_t ecam_vmo = ZX_HANDLE_INVALID; zx_vaddr_t ecam_va = 0;
        st = g_zx_vmo_create_physical(g_root_resource, ecam_phys, PCI_ECAM_SIZE_16_BUSES, &ecam_vmo);
        if (st == ZX_OK) {
            st = g_zx_vmar_map(g_vmar_root_self, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE, 0, ecam_vmo, 0, PCI_ECAM_SIZE_16_BUSES, &ecam_va);
            g_zx_handle_close(ecam_vmo);
        }
        if (st == ZX_OK) log_status(STATUS_OKAY, "init", "Mapped PCIe ECAM configuration space (base 0x%016llx).", (unsigned long long)ecam_phys);
        else log_status(STATUS_FAIL, "init", "Failed to map PCIe ECAM configuration space.");

        virtio_pci_dev_t blk_dev; iris_memset(&blk_dev, 0, sizeof(blk_dev));
        if (pci_find_virtio_device(ecam_va, 16, 0, &blk_dev)) {
            log_status(STATUS_OKAY, "init", "Discovered VirtIO Block Device at PCI %02x:%02x.%x.", blk_dev.bus, blk_dev.dev, blk_dev.func);
        } else {
            log_status(STATUS_FAIL, "init", "No VirtIO Block Device discovered on PCIe bus.");
        }

        virtio_pci_dev_t input_dev; iris_memset(&input_dev, 0, sizeof(input_dev));
        if (pci_find_virtio_device_nth(ecam_va, 16, VIRTIO_DEV_ID_INPUT, 0, &input_dev)) {
            log_status(STATUS_OKAY, "init", "Discovered VirtIO Input Device #0 at PCI %02x:%02x.%x.", input_dev.bus, input_dev.dev, input_dev.func);
        } else {
            log_status(STATUS_WARN, "init", "VirtIO Input Device not detected, using UART fallback.");
        }

        virtio_pci_dev_t tablet_dev; iris_memset(&tablet_dev, 0, sizeof(tablet_dev));
        if (pci_find_virtio_device_nth(ecam_va, 16, VIRTIO_DEV_ID_INPUT, 1, &tablet_dev)) {
            log_status(STATUS_OKAY, "init", "Discovered VirtIO Tablet Device #1 at PCI %02x:%02x.%x.", tablet_dev.bus, tablet_dev.dev, tablet_dev.func);
        }

        virtio_pci_dev_t gpu_dev; iris_memset(&gpu_dev, 0, sizeof(gpu_dev));
        bool has_gpu = pci_find_virtio_device(ecam_va, 16, VIRTIO_DEV_ID_GPU, &gpu_dev);
        if (has_gpu) {
            log_status(STATUS_OKAY, "init", "Discovered VirtIO GPU Device at PCI %02x:%02x.%x (Device: 0x%04x, IRQ: %u).",
                       gpu_dev.bus, gpu_dev.dev, gpu_dev.func, gpu_dev.device_id, gpu_dev.irq_line);
        } else {
            log_status(STATUS_WARN, "init", "VirtIO GPU Device not detected on PCIe bus.");
        }

        virtio_pci_dev_t net_dev; iris_memset(&net_dev, 0, sizeof(net_dev));
        bool has_net = pci_find_virtio_device(ecam_va, 16, 0x1041u, &net_dev) ||
                       pci_find_virtio_device(ecam_va, 16, 0x1000u, &net_dev);
        if (has_net) {
            log_status(STATUS_OKAY, "init", "Discovered VirtIO Network Device at PCI %02x:%02x.%x (Device: 0x%04x).",
                       net_dev.bus, net_dev.dev, net_dev.func, net_dev.device_id);
        } else {
            log_status(STATUS_WARN, "init", "VirtIO Network Device not detected; netstack will use loopback.");
        }

        bool has_gop = false;
        uint32_t gop_format = 0, gop_width = 0, gop_height = 0, gop_stride = 0;
        if (!has_gpu && g_zx_framebuffer_get_info != NULL) {
            zx_status_t gst = g_zx_framebuffer_get_info(g_root_resource, &gop_format, &gop_width, &gop_height, &gop_stride);
            if (gst == ZX_OK && gop_width > 0 && gop_height > 0) {
                has_gop = true;
                log_status(STATUS_OKAY, "init", "Discovered UEFI GOP Framebuffer (%ux%u, stride %u, format 0x%08x).",
                           gop_width, gop_height, gop_stride, gop_format);
            }
        }
        bool has_display = has_gpu || has_gop;

        /* 3. Spawn core system daemons in dependency order:
         *    iris_pty -> virtio_gpu/gop_fb -> iris_compositor -> virtio_blk -> iris_crypt -> iris_fshost */
        zx_handle_t blk_client = ZX_HANDLE_INVALID, blk_server = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &blk_client, &blk_server);
        zx_handle_t sys_ctrl_cli = ZX_HANDLE_INVALID;

        zx_handle_t pty_client = ZX_HANDLE_INVALID, pty_server = ZX_HANDLE_INVALID;
        zx_handle_t proc_pty = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &pty_client, &pty_server);
        if (!has_display) {
            zx_handle_t root_res_pty = ZX_HANDLE_INVALID;
            g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_pty);
            spawn_handle_t pty_hnds[] = {
                { pty_server,   PA_HND(PA_USER0, 0) },
                { root_res_pty, PA_HND(PA_RESOURCE, 0) }
            };
            spawn_bootfs_binary(g_job_servers, "iris_pty", "bin/iris_pty", 0, NULL, pty_hnds, 2, &proc_pty);
        } else {
            spawn_handle_t pty_hnds[] = {
                { pty_server, PA_HND(PA_USER0, 0) }
            };
            spawn_bootfs_binary(g_job_servers, "iris_pty", "bin/iris_pty", 0, NULL, pty_hnds, 1, &proc_pty);
        }
        log_status(STATUS_OKAY, "init", "Spawned Pseudo-Terminal Server (bin/iris_pty).");

        zx_handle_t gpu_client = ZX_HANDLE_INVALID, gpu_server = ZX_HANDLE_INVALID;
        zx_handle_t proc_gpu = ZX_HANDLE_INVALID;
        zx_handle_t comp_client = ZX_HANDLE_INVALID;
        zx_handle_t proc_comp = ZX_HANDLE_INVALID;
        if (has_gpu) {
            g_zx_channel_create(0, &gpu_client, &gpu_server);
            zx_handle_t root_res_gpu = ZX_HANDLE_INVALID;
            g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_gpu);

            zx_handle_t gpu_bti = ZX_HANDLE_INVALID;
            if (g_zx_iommu_create && g_zx_bti_create) {
                zx_iommu_desc_dummy_t dummy_desc = {0};
                zx_handle_t iommu = ZX_HANDLE_INVALID;
                if (g_zx_iommu_create(g_root_resource, ZX_IOMMU_TYPE_DUMMY, &dummy_desc, sizeof(dummy_desc), &iommu) == ZX_OK) {
                    uint64_t bti_id = ((uint64_t)gpu_dev.bus << 8) | ((uint64_t)gpu_dev.dev << 3) | gpu_dev.func;
                    g_zx_bti_create(iommu, 0, bti_id, &gpu_bti);
                    g_zx_handle_close(iommu);
                }
            }

            spawn_handle_t gpu_hnds[4];
            size_t num_gpu_hnds = 0;
            gpu_hnds[num_gpu_hnds++] = (spawn_handle_t){ gpu_server,   PA_HND(PA_USER0, 0) };
            gpu_hnds[num_gpu_hnds++] = (spawn_handle_t){ root_res_gpu, PA_HND(PA_RESOURCE, 0) };
            if (gpu_bti != ZX_HANDLE_INVALID) gpu_hnds[num_gpu_hnds++] = (spawn_handle_t){ gpu_bti, PA_HND(PA_USER1, 0) };

            spawn_bootfs_binary(g_job_drivers, "virtio_gpu", "bin/virtio_gpu", 0, NULL, gpu_hnds, num_gpu_hnds, &proc_gpu);
            log_status(STATUS_OKAY, "init", "Spawned VirtIO GPU Driver (bin/virtio_gpu).");

            if (spawn_compositor(gpu_client, ZX_HANDLE_INVALID, sys_ctrl_cli, pty_client,
                                 true, false, &comp_client, &proc_comp) == ZX_OK) {
                log_status(STATUS_OKAY, "init", "Spawned Window Compositor (--boot-splash).");
                send_compositor_boot_stage(comp_client, 1u, ZX_HANDLE_INVALID);
                send_compositor_boot_stage(comp_client, 2u, ZX_HANDLE_INVALID);
            }
        } else if (has_gop) {
            g_zx_channel_create(0, &gpu_client, &gpu_server);
            zx_handle_t root_res_gop = ZX_HANDLE_INVALID;
            g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_gop);

            spawn_handle_t gop_hnds[2];
            size_t num_gop_hnds = 0;
            gop_hnds[num_gop_hnds++] = (spawn_handle_t){ gpu_server,   PA_HND(PA_USER0, 0) };
            gop_hnds[num_gop_hnds++] = (spawn_handle_t){ root_res_gop, PA_HND(PA_RESOURCE, 0) };

            spawn_bootfs_binary(g_job_drivers, "gop_fb", "bin/gop_fb", 0, NULL, gop_hnds, num_gop_hnds, &proc_gpu);
            log_status(STATUS_OKAY, "init", "Spawned UEFI GOP Fallback Driver (bin/gop_fb).");

            if (spawn_compositor(gpu_client, ZX_HANDLE_INVALID, sys_ctrl_cli, pty_client,
                                 true, false, &comp_client, &proc_comp) == ZX_OK) {
                log_status(STATUS_OKAY, "init", "Spawned Window Compositor (--boot-splash) via GOP fallback.");
                send_compositor_boot_stage(comp_client, 1u, ZX_HANDLE_INVALID);
                send_compositor_boot_stage(comp_client, 2u, ZX_HANDLE_INVALID);
            }
        }

        /* Derive least-privilege BTI handle for virtio_blk using discovered PCI BDF */
        zx_handle_t blk_bti = ZX_HANDLE_INVALID;
        if (g_zx_iommu_create && g_zx_bti_create) {
            zx_iommu_desc_dummy_t dummy_desc = {0};
            zx_handle_t iommu = ZX_HANDLE_INVALID;
            if (g_zx_iommu_create(g_root_resource, ZX_IOMMU_TYPE_DUMMY, &dummy_desc, sizeof(dummy_desc), &iommu) == ZX_OK) {
                uint64_t bti_id = ((uint64_t)blk_dev.bus << 8) | ((uint64_t)blk_dev.dev << 3) | blk_dev.func;
                g_zx_bti_create(iommu, 0, bti_id, &blk_bti);
                g_zx_handle_close(iommu);
            }
        }

        /* Create scoped MMIO resource for virtio_blk registers (no root resource privilege) */
        zx_handle_t blk_rsrc = ZX_HANDLE_INVALID;
        if (g_zx_resource_create && g_root_resource != ZX_HANDLE_INVALID) {
            zx_status_t st = g_zx_resource_create(g_root_resource, ZX_RSRC_KIND_MMIO, 0, 0x0000FFFFFFFFF000ULL, "blk_mmio", 8, &blk_rsrc);
            if (st != ZX_OK) {
                st = g_zx_resource_create(g_root_resource, ZX_RSRC_KIND_MMIO, 0, 0x000000FFFFFFF000ULL, "blk_mmio", 8, &blk_rsrc);
            }
            if (st != ZX_OK) {
                /* On x86_64, RAM [0..512MB) is exclusively reserved by the kernel resource allocator.
                 * Request scoped MMIO window above RAM (from 512MB to 48-bit or 40-bit physical space). */
                st = g_zx_resource_create(g_root_resource, ZX_RSRC_KIND_MMIO, 0x20000000ULL,
                                          0x0000FFFFFFFFF000ULL - 0x20000000ULL, "blk_mmio", 8, &blk_rsrc);
            }
            if (st != ZX_OK) {
                st = g_zx_resource_create(g_root_resource, ZX_RSRC_KIND_MMIO, 0x20000000ULL,
                                          0x000000FFFFFFF000ULL - 0x20000000ULL, "blk_mmio", 8, &blk_rsrc);
            }
            if (st != ZX_OK) {
                log_status(STATUS_WARN, "init", "Failed to create scoped MMIO resource for virtio_blk (status %d).", st);
            }
        }

        spawn_handle_t blk_hnds[3];
        size_t num_blk_hnds = 0;
        blk_hnds[num_blk_hnds++] = (spawn_handle_t){ blk_server, PA_HND(PA_USER0, 0) };
        if (blk_rsrc != ZX_HANDLE_INVALID) {
            blk_hnds[num_blk_hnds++] = (spawn_handle_t){ blk_rsrc, PA_HND(PA_RESOURCE, 0) };
        }
        if (blk_bti != ZX_HANDLE_INVALID) {
            blk_hnds[num_blk_hnds++] = (spawn_handle_t){ blk_bti, PA_HND(PA_USER1, 0) };
        }

        zx_handle_t proc_blk = ZX_HANDLE_INVALID;
        spawn_bootfs_binary(g_job_drivers, "virtio_blk", "bin/virtio_blk", 0, NULL, blk_hnds, num_blk_hnds, &proc_blk);
        log_status(STATUS_OKAY, "init", "Spawned VirtIO Block Driver (bin/virtio_blk).");
        if (has_display) send_compositor_boot_stage(comp_client, 3u, ZX_HANDLE_INVALID);

        zx_handle_t blk_for_crypt = ZX_HANDLE_INVALID, blk_srv_crypt = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &blk_for_crypt, &blk_srv_crypt);
        register_blk_client(blk_client, blk_srv_crypt);

        zx_handle_t blk_for_fshost = ZX_HANDLE_INVALID, blk_srv_fshost = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &blk_for_fshost, &blk_srv_fshost);
        register_blk_client(blk_client, blk_srv_fshost);

        zx_handle_t crypt_client_for_its = ZX_HANDLE_INVALID, crypt_srv_for_its = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &crypt_client_for_its, &crypt_srv_for_its);
        zx_handle_t crypt_client_for_fshost = ZX_HANDLE_INVALID, crypt_srv_for_fshost = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &crypt_client_for_fshost, &crypt_srv_for_fshost);

        spawn_handle_t crypt_hnds[] = {
            { crypt_srv_for_its,    PA_HND(PA_USER0, 0) },
            { blk_for_crypt,        PA_HND(PA_USER1, 0) },
            { crypt_srv_for_fshost, PA_HND(PA_USER0, 1) }
        };
        zx_handle_t proc_crypt = ZX_HANDLE_INVALID;
        spawn_bootfs_binary(g_job_servers, "iris_crypt", "bin/iris_crypt", 0, NULL, crypt_hnds, 3, &proc_crypt);
        log_status(STATUS_OKAY, "init", "Spawned Storage Encryption Daemon (bin/iris_crypt).");

        zx_handle_t fshost_client = ZX_HANDLE_INVALID, fshost_server = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &fshost_client, &fshost_server);
        spawn_handle_t fshost_hnds[] = {
            { fshost_server,           PA_HND(PA_USER0, 0) },
            { blk_for_fshost,          PA_HND(PA_USER1, 0) },
            { crypt_client_for_fshost, PA_HND(PA_USER2, 0) }
        };
        zx_handle_t proc_fshost = ZX_HANDLE_INVALID;
        spawn_bootfs_binary(g_job_servers, "iris_fshost", "bin/iris_fshost", 0, NULL, fshost_hnds, 3, &proc_fshost);
        log_status(STATUS_OKAY, "init", "Spawned VFS Router & Filesystem Daemon (bin/iris_fshost).");

        if (has_display) {
            zx_handle_t comp_fs_ch = request_fs_client_channel(fshost_client);
            send_compositor_boot_stage(comp_client, 4u, comp_fs_ch);
            send_compositor_boot_stage(comp_client, 5u, ZX_HANDLE_INVALID);
        }

        /* Confirm active A/B GPT slot boot after compositor reaches login stage */
        if (fshost_client != ZX_HANDLE_INVALID) {
            if (confirm_boot_with_fshost(fshost_client) == ZX_OK) {
                log_status(STATUS_OKAY, "init", "Confirmed active A/B GPT slot '%s' (boot_successful=1).", g_iris_slot);
            }
        }

        /* Spawn VirtIO-Net PCIe Driver (if NIC present) & Ring 3 lwIP Network Stack (iris_netstack) */
        zx_handle_t proc_net_drv = ZX_HANDLE_INVALID;
        zx_handle_t net_drv_cli  = ZX_HANDLE_INVALID;
        if (has_net) {
            zx_handle_t net_drv_srv = ZX_HANDLE_INVALID;
            g_zx_channel_create(0, &net_drv_cli, &net_drv_srv);

            zx_handle_t net_bti = ZX_HANDLE_INVALID;
            if (g_zx_iommu_create && g_zx_bti_create) {
                zx_iommu_desc_dummy_t dummy_desc = {0};
                zx_handle_t iommu = ZX_HANDLE_INVALID;
                if (g_zx_iommu_create(g_root_resource, ZX_IOMMU_TYPE_DUMMY, &dummy_desc, sizeof(dummy_desc), &iommu) == ZX_OK) {
                    uint64_t bti_id = ((uint64_t)net_dev.bus << 8) | ((uint64_t)net_dev.dev << 3) | net_dev.func;
                    g_zx_bti_create(iommu, 0, bti_id, &net_bti);
                    g_zx_handle_close(iommu);
                }
            }
            zx_handle_t root_res_net = ZX_HANDLE_INVALID;
            g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_net);

            spawn_handle_t net_drv_hnds[3];
            size_t num_net_drv_hnds = 0;
            net_drv_hnds[num_net_drv_hnds++] = (spawn_handle_t){ net_drv_srv,  PA_HND(PA_USER0, 0) };
            net_drv_hnds[num_net_drv_hnds++] = (spawn_handle_t){ root_res_net, PA_HND(PA_RESOURCE, 0) };
            if (net_bti != ZX_HANDLE_INVALID) {
                net_drv_hnds[num_net_drv_hnds++] = (spawn_handle_t){ net_bti, PA_HND(PA_USER1, 0) };
            }
            if (spawn_bootfs_binary(g_job_drivers, "virtio_net", "bin/virtio_net", 0, NULL,
                                    net_drv_hnds, num_net_drv_hnds, &proc_net_drv) == ZX_OK) {
                log_status(STATUS_OKAY, "init", "Spawned VirtIO-Net PCIe Driver (bin/virtio_net).");
            }
        }

        zx_handle_t net_client = ZX_HANDLE_INVALID, net_server = ZX_HANDLE_INVALID;
        zx_handle_t proc_netstack = ZX_HANDLE_INVALID;
        g_zx_channel_create(0, &net_client, &net_server);
        {
            spawn_handle_t ns_hnds[2];
            size_t num_ns_hnds = 0;
            ns_hnds[num_ns_hnds++] = (spawn_handle_t){ net_server, PA_HND(PA_USER0, 0) };
            if (net_drv_cli != ZX_HANDLE_INVALID) {
                ns_hnds[num_ns_hnds++] = (spawn_handle_t){ net_drv_cli, PA_HND(PA_USER1, 0) };
                net_drv_cli = ZX_HANDLE_INVALID;
            }
            if (spawn_bootfs_binary(g_job_servers, "iris_netstack", "bin/iris_netstack", 0, NULL,
                                    ns_hnds, num_ns_hnds, &proc_netstack) == ZX_OK) {
                log_status(STATUS_OKAY, "init", "Started network stack daemon (netd).");
                if (has_display && comp_client != ZX_HANDLE_INVALID && net_client != ZX_HANDLE_INVALID) {
                    zx_handle_t comp_net_ch = request_net_client_channel(net_client);
                    if (comp_net_ch != ZX_HANDLE_INVALID) {
                        send_compositor_boot_stage(comp_client, 6u, comp_net_ch);
                    }
                }
            }
        }

        /* In headless mode (!has_display), request a PTY client channel and
         * spawn an interactive serial console shell on iris_pty. In GUI mode,
         * graphical /System/Bin/terminal owns iris_pty exclusively. */
        zx_handle_t proc_headless_shell = ZX_HANDLE_INVALID;
        if (!has_display) {
            if (fshost_client != ZX_HANDLE_INVALID && pty_client != ZX_HANDLE_INVALID) {
                zx_handle_t sh_pty_client = request_pty_client_channel(pty_client);
                zx_handle_t sh_fs_client  = request_fs_client_channel(fshost_client);
                zx_handle_t sh_net_client = request_net_client_channel(net_client);
                zx_handle_t sh_sys_client = create_sys_ctrl_client();

                spawn_handle_t sh_hnds[4];
                size_t num_sh_hnds = 0;
                if (sh_fs_client != ZX_HANDLE_INVALID)   sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_fs_client,  PA_HND(PA_NS_DIR, 0) };
                if (sh_pty_client != ZX_HANDLE_INVALID)  sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_pty_client, PA_HND(PA_USER0, 0) };
                if (sh_sys_client != ZX_HANDLE_INVALID)  sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_sys_client, PA_HND(PA_USER2, 1) };
                if (sh_net_client != ZX_HANDLE_INVALID)  sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_net_client, PA_HND(PA_USER2, 2) };

                const char* sh_argv[] = { "sh", "-i", NULL };
                zx_status_t sh_st = spawn_vfs_binary(g_job_apps, fshost_client, "sh", "/System/Bin/sh", 2, sh_argv,
                                                     sh_hnds, num_sh_hnds, &proc_headless_shell);
                if (sh_st == ZX_OK) {
                    log_status(STATUS_OKAY, "init", "Spawned interactive serial console shell (/System/Bin/sh).");
                } else {
                    log_status(STATUS_FAIL, "init", "Failed to spawn headless serial shell (status %d).", sh_st);
                }
            } else {
                log_status(STATUS_FAIL, "init", "Cannot spawn headless shell: fshost or pty unavailable.");
            }
        }

        typedef struct user_session_slot {
            bool        active;
            uint32_t    session_id;
            bool        is_guest;
            char        username[64];
            zx_handle_t job;
            zx_handle_t shell_job;
        } user_session_slot_t;
        user_session_slot_t sessions[8];
        iris_memset(sessions, 0, sizeof(sessions));
        for (size_t s = 0; s < 8; ++s) {
            sessions[s].job = ZX_HANDLE_INVALID;
            sessions[s].shell_job = ZX_HANDLE_INVALID;
        }
        int      active_session  = -1;
        uint32_t next_session_id = 1u;
        zx_handle_t proc_session_term = ZX_HANDLE_INVALID;

        /* ======================================================================
         * Service Supervision & Graceful Shutdown Loop (Zircon Port — Zero Caps)
         * ====================================================================== */
        if (g_zx_port_create && g_zx_port_create(0, &g_init_port) == ZX_OK) {
            for (size_t sc = 0; sc < g_sys_ctrl_cap; ++sc) {
                if (g_sys_ctrl_srvs[sc] != ZX_HANDLE_INVALID) {
                    arm_port_wait(g_sys_ctrl_srvs[sc], 0, (uint32_t)sc, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED);
                }
            }
            if (proc_comp != ZX_HANDLE_INVALID)           arm_port_wait(proc_comp,           1, 0, ZX_PROCESS_TERMINATED);
            if (proc_fshost != ZX_HANDLE_INVALID)         arm_port_wait(proc_fshost,         2, 0, ZX_PROCESS_TERMINATED);
            if (proc_crypt != ZX_HANDLE_INVALID)          arm_port_wait(proc_crypt,          3, 0, ZX_PROCESS_TERMINATED);
            if (proc_pty != ZX_HANDLE_INVALID)            arm_port_wait(proc_pty,            4, 0, ZX_PROCESS_TERMINATED);
            if (proc_gpu != ZX_HANDLE_INVALID)            arm_port_wait(proc_gpu,            5, 0, ZX_PROCESS_TERMINATED);
            if (proc_blk != ZX_HANDLE_INVALID)            arm_port_wait(proc_blk,            6, 0, ZX_PROCESS_TERMINATED);
            if (proc_headless_shell != ZX_HANDLE_INVALID) arm_port_wait(proc_headless_shell, 7, 0, ZX_PROCESS_TERMINATED);
            for (size_t ta = 0; ta < g_tracked_apps_cap; ++ta) {
                if (g_tracked_apps[ta].proc != ZX_HANDLE_INVALID) {
                    arm_port_wait(g_tracked_apps[ta].proc, 8, (uint32_t)ta, ZX_PROCESS_TERMINATED);
                }
            }
        }
        log_status(STATUS_OKAY, "init", "Supervising system services and process lifecycle.");
        bool do_shutdown = false;
        bool do_reboot = false;

        while (!do_shutdown && g_init_port != ZX_HANDLE_INVALID && g_zx_port_wait != NULL) {
            zx_port_packet_t pkt;
            iris_memset(&pkt, 0, sizeof(pkt));
            if (g_zx_port_wait(g_init_port, ZX_TIME_INFINITE, &pkt) != ZX_OK) break;

            uint32_t kind = (uint32_t)(pkt.key >> 32);
            uint32_t slot = (uint32_t)(pkt.key & 0xFFFFFFFFu);
            zx_signals_t pending = pkt.signal.observed;

            if (kind == 0) {
                if (slot >= g_sys_ctrl_cap || g_sys_ctrl_srvs[slot] == ZX_HANDLE_INVALID) continue;
                zx_handle_t active_srv = g_sys_ctrl_srvs[slot];
                if ((pending & ZX_CHANNEL_PEER_CLOSED) && !(pending & ZX_CHANNEL_READABLE)) {
                    g_zx_handle_close(active_srv);
                    g_sys_ctrl_srvs[slot] = ZX_HANDLE_INVALID;
                    continue;
                }
                if (pending & ZX_CHANNEL_READABLE) {
                    uint8_t msg_buf[sizeof(iris_msg_hdr_t) + 256] __attribute__((aligned(8)));
                    zx_handle_t in_hnds[4] = { ZX_HANDLE_INVALID, ZX_HANDLE_INVALID, ZX_HANDLE_INVALID, ZX_HANDLE_INVALID };
                    uint32_t ab = 0, ah = 0;
                    while (g_zx_channel_read(active_srv, 0, msg_buf, in_hnds, sizeof(msg_buf), 4, &ab, &ah) == ZX_OK) {
                        const iris_msg_hdr_t* req = (const iris_msg_hdr_t*)msg_buf;
                        if (ab < sizeof(iris_msg_hdr_t) || !iris_msg_hdr_is_valid(req, IRIS_PROTO_SYSTEM)) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            continue;
                        }
                        if (req->opcode == IRIS_SYS_OP_SHUTDOWN || req->opcode == IRIS_SYS_OP_REBOOT) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            do_shutdown = true;
                            do_reboot = (req->opcode == IRIS_SYS_OP_REBOOT);
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                            break;
                        } else if (req->opcode == IRIS_SYS_OP_OPEN_CLIENT) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            /* Channel handles are not duplicable; hand out a new client end so
                             * spawned children (shell -> crashme, ...) get their own sys channel. */
                            zx_handle_t new_cli = create_sys_ctrl_client();
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req,
                                                    new_cli != ZX_HANDLE_INVALID ? ZX_OK : ZX_ERR_NO_RESOURCES, 0);
                            zx_handle_t* rh = (new_cli != ZX_HANDLE_INVALID) ? &new_cli : NULL;
                            if (g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), rh, rh ? 1 : 0) != ZX_OK &&
                                new_cli != ZX_HANDLE_INVALID) {
                                g_zx_handle_close(new_cli);
                            }
                        } else if (req->opcode == IRIS_SYS_OP_KERNEL_PANIC) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            /* Debug-only: runs the kernel's "crash" console command via the root
                             * resource. Refused unless booted with iris.kpanic=1. */
                            zx_status_t kp_st = ZX_ERR_ACCESS_DENIED;
                            if (g_kpanic_enabled) {
                                kp_st = g_zx_debug_send_command ? ZX_OK : ZX_ERR_NOT_SUPPORTED;
                            }
                            if (kp_st != ZX_OK) {
                                iris_msg_hdr_t rep;
                                iris_msg_hdr_init_reply(&rep, req, kp_st, 0);
                                g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                            } else {
                                log_status(STATUS_WARN, "init", "Deliberate kernel panic requested (iris.kpanic=1).");
                                g_zx_debug_send_command(g_root_resource, "crash", 5);
                                /* Not reached if the kernel panics. */
                            }
                        } else if (req->opcode == IRIS_SYS_OP_SESSION_LOGIN) {
                            zx_handle_t opt_comp_cli = (ah >= 1u) ? in_hnds[0] : ZX_HANDLE_INVALID;
                            for (uint32_t hi = 1u; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                            }
                            for (uint32_t hi = 0; hi < 4u; ++hi) in_hnds[hi] = ZX_HANDLE_INVALID;
                            ah = 0;

                            bool is_guest = false;
                            char safe_username[64];
                            iris_memset(safe_username, 0, sizeof(safe_username));
                            if (ab >= sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_req_t) &&
                                req->payload_len >= sizeof(iris_sys_session_req_t)) {
                                const iris_sys_session_req_t* sreq =
                                    (const iris_sys_session_req_t*)(msg_buf + sizeof(iris_msg_hdr_t));
                                is_guest = (sreq->is_guest != 0);
                                for (size_t u = 0; u < sizeof(sreq->username) && u < sizeof(safe_username) - 1; ++u) {
                                    safe_username[u] = sreq->username[u];
                                    if (sreq->username[u] == '\0') break;
                                }
                            }
                            if (safe_username[0] == '\0' || safe_username[0] == '-' ||
                                iris_strcmp(safe_username, ".") == 0 || iris_strcmp(safe_username, "..") == 0 ||
                                iris_contains(safe_username, "/") || iris_contains(safe_username, "\\") ||
                                iris_contains(safe_username, "..")) {
                                safe_username[0] = 'a'; safe_username[1] = 'd'; safe_username[2] = 'm';
                                safe_username[3] = 'i'; safe_username[4] = 'n'; safe_username[5] = '\0';
                            }

                            /* Find existing concurrent session for this user (fast user switching) */
                            int existing_slot = -1;
                            for (int s = 0; s < 8; ++s) {
                                if (sessions[s].active && iris_strcmp(sessions[s].username, safe_username) == 0) {
                                    existing_slot = s;
                                    break;
                                }
                            }
                            uint32_t assigned_sid = 0;
                            if (existing_slot >= 0) {
                                if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                                active_session = existing_slot;
                                assigned_sid   = sessions[existing_slot].session_id;
                                log_status(STATUS_OKAY, "init", "Switched to existing concurrent session (user=%s, sid=%u).",
                                           sessions[existing_slot].username, assigned_sid);
                            } else {
                                int free_slot = -1;
                                for (int s = 0; s < 8; ++s) {
                                    if (!sessions[s].active) { free_slot = s; break; }
                                }
                                if (free_slot >= 0) {
                                    sessions[free_slot].active     = true;
                                    sessions[free_slot].session_id = next_session_id++;
                                    sessions[free_slot].is_guest   = is_guest;
                                    iris_memset(sessions[free_slot].username, 0, sizeof(sessions[free_slot].username));
                                    iris_memcpy(sessions[free_slot].username, safe_username, sizeof(sessions[free_slot].username));
                                    sessions[free_slot].job        = ZX_HANDLE_INVALID;
                                    sessions[free_slot].shell_job  = ZX_HANDLE_INVALID;
                                    if (g_zx_job_create && g_job_apps != ZX_HANDLE_INVALID) {
                                        zx_status_t jst = g_zx_job_create(g_job_apps, 0, &sessions[free_slot].job);
                                        if (jst != ZX_OK) sessions[free_slot].job = ZX_HANDLE_INVALID;
                                    }
                                    if (g_zx_job_create) {
                                        zx_handle_t sh_parent = (g_job_servers != ZX_HANDLE_INVALID) ? g_job_servers : g_root_job;
                                        zx_status_t sjst = g_zx_job_create(sh_parent, 0, &sessions[free_slot].shell_job);
                                        if (sjst != ZX_OK) sessions[free_slot].shell_job = ZX_HANDLE_INVALID;
                                    }
                                    active_session = free_slot;
                                    assigned_sid   = sessions[free_slot].session_id;
                                    zx_handle_t sh_job = (sessions[free_slot].shell_job != ZX_HANDLE_INVALID)
                                                             ? sessions[free_slot].shell_job
                                                             : ((sessions[free_slot].job != ZX_HANDLE_INVALID)
                                                                    ? sessions[free_slot].job : g_job_apps);

                                    if (has_display && pty_client != ZX_HANDLE_INVALID &&
                                        (opt_comp_cli != ZX_HANDLE_INVALID || comp_client != ZX_HANDLE_INVALID)) {
                                        if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                                        zx_handle_t sh_fs  = request_fs_client_channel(fshost_client);
                                        zx_handle_t sh_net = request_net_client_channel(net_client);
                                        zx_handle_t sh_sys = create_sys_ctrl_client();
                                        spawn_handle_t sh_hnds[3];
                                        size_t num_sh_hnds = 0;
                                        if (sh_fs  != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_fs,  PA_HND(PA_NS_DIR, 0) };
                                        if (sh_sys != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_sys, PA_HND(PA_USER2, 1) };
                                        if (sh_net != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_net, PA_HND(PA_USER2, 2) };
                                        const char* sh_argv[2] = { "shell", NULL };
                                        zx_handle_t spawned_shell = ZX_HANDLE_INVALID;
                                        zx_status_t sst = spawn_vfs_binary(sh_job, fshost_client, "shell", "/System/Bin/shell",
                                                                           1, sh_argv, sh_hnds, num_sh_hnds, &spawned_shell);
                                        if (sst == ZX_OK) {
                                            track_session_app(spawned_shell, ZX_HANDLE_INVALID,
                                                              assigned_sid, "Desktop Shell", "/System/Bin/shell");
                                            log_status(STATUS_OKAY, "init", "Started concurrent session (user=%s, sid=%u).",
                                                       sessions[free_slot].username, assigned_sid);
                                        } else {
                                            if (spawned_shell != ZX_HANDLE_INVALID) g_zx_handle_close(spawned_shell);
                                            log_status(STATUS_WARN, "init", "Standalone /System/Bin/shell unavailable (status=%d).", sst);
                                        }
                                    } else if (opt_comp_cli != ZX_HANDLE_INVALID) {
                                        g_zx_handle_close(opt_comp_cli);
                                    }
                                } else if (opt_comp_cli != ZX_HANDLE_INVALID) {
                                    g_zx_handle_close(opt_comp_cli);
                                }
                            }
                            uint8_t srep[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_login_resp_t)] __attribute__((aligned(8)));
                            iris_sys_session_login_resp_t* lrp = (iris_sys_session_login_resp_t*)(srep + sizeof(iris_msg_hdr_t));
                            lrp->session_id = assigned_sid;
                            iris_msg_hdr_init_reply((iris_msg_hdr_t*)srep, req, ZX_OK, sizeof(iris_sys_session_login_resp_t));
                            g_zx_channel_write(active_srv, 0, srep, sizeof(srep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_SPAWN_APP) {
                            zx_handle_t opt_comp_cli = (ah >= 1u) ? in_hnds[0] : ZX_HANDLE_INVALID;
                            for (uint32_t hi = 1u; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                            }
                            for (uint32_t hi = 0; hi < 4u; ++hi) in_hnds[hi] = ZX_HANDLE_INVALID;
                            ah = 0;

                            zx_status_t spawn_st = ZX_ERR_INVALID_ARGS;
                            zx_handle_t cur_sjob = (active_session >= 0 && sessions[active_session].active)
                                                       ? sessions[active_session].job
                                                       : ZX_HANDLE_INVALID;
                            uint32_t    cur_sid  = (active_session >= 0 && sessions[active_session].active)
                                                       ? sessions[active_session].session_id
                                                       : 0u;
                            bool        session_is_guest = (active_session >= 0 && sessions[active_session].active)
                                                               ? sessions[active_session].is_guest
                                                               : false;
                            const char* session_username = (active_session >= 0 && sessions[active_session].active)
                                                               ? sessions[active_session].username
                                                               : "admin";
                            zx_handle_t target_job = (cur_sjob != ZX_HANDLE_INVALID) ? cur_sjob : g_job_apps;
                            iris_sys_mem_stats_t mem_stats;
                            bool low_mem = query_kmem_stats(&mem_stats) &&
                                           (mem_stats.free_bytes < mem_stats.low_mem_threshold);

                            if (ab < sizeof(iris_msg_hdr_t) + sizeof(iris_sys_spawn_app_req_t) ||
                                req->payload_len < sizeof(iris_sys_spawn_app_req_t)) {
                                if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                            } else if (low_mem) {
                                if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                                spawn_st = ZX_ERR_NO_MEMORY;
                                log_status(STATUS_WARN, "init", "Low memory (%llu MB free) — prompting Force Quit dialog.",
                                           (unsigned long long)(mem_stats.free_bytes / (1024ULL * 1024ULL)));
                                notify_compositor_oom(comp_client);
                            } else if (target_job == ZX_HANDLE_INVALID) {
                                if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                                spawn_st = ZX_ERR_BAD_STATE;
                                log_status(STATUS_FAIL, "init", "Cannot start app: no valid session job handle.");
                            } else {
                                const iris_sys_spawn_app_req_t* sreq =
                                    (const iris_sys_spawn_app_req_t*)(msg_buf + sizeof(iris_msg_hdr_t));
                                char safe_app_id[32];
                                char safe_bin_path[128];
                                iris_memset(safe_app_id, 0, sizeof(safe_app_id));
                                iris_memset(safe_bin_path, 0, sizeof(safe_bin_path));
                                for (size_t k = 0; k < sizeof(sreq->app_id) && k < sizeof(safe_app_id) - 1; ++k) {
                                    safe_app_id[k] = sreq->app_id[k];
                                    if (sreq->app_id[k] == '\0') break;
                                }
                                for (size_t k = 0; k < sizeof(sreq->bin_path) && k < sizeof(safe_bin_path) - 1; ++k) {
                                    safe_bin_path[k] = sreq->bin_path[k];
                                    if (sreq->bin_path[k] == '\0') break;
                                }

                                bool path_ok = (safe_app_id[0] != '\0') &&
                                               (iris_starts_with(safe_bin_path, "/System/Bin/") ||
                                                iris_starts_with(safe_bin_path, "/Applications/")) &&
                                               !iris_contains(safe_bin_path, "..") &&
                                               !iris_contains(safe_bin_path, "\\");
                                if (!path_ok) {
                                    if (opt_comp_cli != ZX_HANDLE_INVALID) g_zx_handle_close(opt_comp_cli);
                                    spawn_st = ZX_ERR_INVALID_ARGS;
                                } else {
                                    /* Put each user app in its own leaf job so kernel OOM kills only one app, never the session */
                                    zx_handle_t leaf_job = ZX_HANDLE_INVALID;
                                    zx_handle_t app_target_job = target_job;
                                    if (g_zx_job_create && g_zx_job_create(target_job, 0, &leaf_job) == ZX_OK) {
                                        app_target_job = leaf_job;
                                    }
                                    zx_handle_t spawned_proc = ZX_HANDLE_INVALID;
                                    spawn_st = spawn_session_app(app_target_job, fshost_client, pty_client, comp_client,
                                                                 sys_ctrl_cli, net_client, opt_comp_cli, safe_app_id, safe_bin_path,
                                                                 session_is_guest, session_username, &spawned_proc);
                                    if (spawn_st == ZX_OK) {
                                        track_session_app(spawned_proc, leaf_job, cur_sid, safe_app_id, safe_bin_path);
                                    } else {
                                        if (spawned_proc != ZX_HANDLE_INVALID) g_zx_handle_close(spawned_proc);
                                        if (leaf_job != ZX_HANDLE_INVALID) {
                                            if (g_zx_task_kill) g_zx_task_kill(leaf_job);
                                            g_zx_handle_close(leaf_job);
                                        }
                                        if (spawn_st == ZX_ERR_NO_MEMORY) {
                                            notify_compositor_oom(comp_client);
                                        }
                                        log_status(STATUS_FAIL, "init", "Failed to start %s (%s, status=%d).",
                                                   safe_app_id, safe_bin_path, spawn_st);
                                    }
                                }
                            }
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, spawn_st, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_LIST_APPS) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
                            iris_sys_app_info_t* out_list = (iris_sys_app_info_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                            uint32_t active_sid = (active_session >= 0 && sessions[active_session].active)
                                                      ? sessions[active_session].session_id
                                                      : 0u;
                            uint32_t count = 0;
                            for (size_t ta = 0; ta < g_tracked_apps_cap && count < 32u; ++ta) {
                                if (g_tracked_apps[ta].proc != ZX_HANDLE_INVALID &&
                                    (active_sid == 0u || g_tracked_apps[ta].session_id == active_sid)) {
                                    out_list[count].pid = g_tracked_apps[ta].pid;
                                    iris_memcpy(out_list[count].name, g_tracked_apps[ta].name, sizeof(out_list[count].name));
                                    iris_memcpy(out_list[count].path, g_tracked_apps[ta].path, sizeof(out_list[count].path));
                                    count++;
                                }
                            }
                            uint32_t plen = count * (uint32_t)sizeof(iris_sys_app_info_t);
                            iris_msg_hdr_init_reply((iris_msg_hdr_t*)rep_buf, req, ZX_OK, plen);
                            g_zx_channel_write(active_srv, 0, rep_buf, (uint32_t)(sizeof(iris_msg_hdr_t) + plen), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_KILL_APP) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            zx_status_t kst = ZX_ERR_NOT_FOUND;
                            if (ab >= sizeof(iris_msg_hdr_t) + sizeof(iris_sys_kill_app_req_t)) {
                                const iris_sys_kill_app_req_t* kreq =
                                    (const iris_sys_kill_app_req_t*)(msg_buf + sizeof(iris_msg_hdr_t));
                                for (size_t ta = 0; ta < g_tracked_apps_cap; ++ta) {
                                    if (g_tracked_apps[ta].proc != ZX_HANDLE_INVALID && g_tracked_apps[ta].pid == kreq->pid) {
                                        if (g_tracked_apps[ta].job != ZX_HANDLE_INVALID && g_zx_task_kill) {
                                            kst = g_zx_task_kill(g_tracked_apps[ta].job);
                                        } else {
                                            kst = g_zx_task_kill ? g_zx_task_kill(g_tracked_apps[ta].proc) : ZX_ERR_NOT_SUPPORTED;
                                        }
                                        break;
                                    }
                                }
                            }
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, kst, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_LOG) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            if (ab >= sizeof(iris_msg_hdr_t) + sizeof(iris_sys_log_req_t)) {
                                const iris_sys_log_req_t* lreq =
                                    (const iris_sys_log_req_t*)(msg_buf + sizeof(iris_msg_hdr_t));
                                char u_buf[32];
                                char m_buf[192];
                                iris_memset(u_buf, 0, sizeof(u_buf));
                                iris_memset(m_buf, 0, sizeof(m_buf));
                                for (size_t k = 0; k < sizeof(u_buf) - 1 && lreq->unit[k] != '\0'; ++k) u_buf[k] = lreq->unit[k];
                                for (size_t k = 0; k < sizeof(m_buf) - 1 && lreq->message[k] != '\0'; ++k) m_buf[k] = lreq->message[k];
                                const char* tag = (lreq->level == IRIS_LOG_LEVEL_FAIL) ? STATUS_FAIL :
                                                  (lreq->level == IRIS_LOG_LEVEL_WARN) ? STATUS_WARN :
                                                  (lreq->level == IRIS_LOG_LEVEL_INFO) ? STATUS_INFO : STATUS_OKAY;
                                log_status(tag, u_buf[0] ? u_buf : "sys", "%s", m_buf);
                            }
                        } else if (req->opcode == IRIS_SYS_OP_GET_MEM_STATS) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_mem_stats_t)] __attribute__((aligned(8)));
                            iris_sys_mem_stats_t* ms = (iris_sys_mem_stats_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                            zx_status_t mst = query_kmem_stats(ms) ? ZX_OK : ZX_ERR_NOT_SUPPORTED;
                            iris_msg_hdr_init_reply((iris_msg_hdr_t*)rep_buf, req, mst,
                                                    (mst == ZX_OK) ? (uint32_t)sizeof(iris_sys_mem_stats_t) : 0u);
                            g_zx_channel_write(active_srv, 0, rep_buf,
                                               (uint32_t)(sizeof(iris_msg_hdr_t) + ((mst == ZX_OK) ? sizeof(iris_sys_mem_stats_t) : 0u)),
                                               NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_GET_CPU_STATS) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_cpu_stats_t)] __attribute__((aligned(8)));
                            iris_sys_cpu_stats_t* cs = (iris_sys_cpu_stats_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                            iris_memset(cs, 0, sizeof(*cs));
                            cs->monotonic_ns = (uint64_t)(g_zx_clock_get_monotonic ? g_zx_clock_get_monotonic() : 0);
                            if (g_zx_object_get_info && g_root_resource != ZX_HANDLE_INVALID) {
                                static zx_info_cpu_stats_t s_cpu_raw[32];
                                size_t actual = 0, avail = 0;
                                zx_status_t qst = g_zx_object_get_info(g_root_resource, ZX_INFO_CPU_STATS,
                                                                       s_cpu_raw, sizeof(s_cpu_raw), &actual, &avail);
                                if (qst == ZX_OK && actual > 0) {
                                    uint32_t online = 0;
                                    for (size_t ci = 0; ci < actual && ci < 32u; ++ci) {
                                        bool active = (s_cpu_raw[ci].flags & ZX_INFO_CPU_STATS_FLAG_ONLINE) != 0 ||
                                                      s_cpu_raw[ci].context_switches > 0 ||
                                                      s_cpu_raw[ci].idle_time > 0;
                                        if (!active) continue;
                                        online++;
                                        cs->total_idle_ns    += (uint64_t)s_cpu_raw[ci].idle_time;
                                        cs->context_switches += s_cpu_raw[ci].context_switches;
                                        cs->interrupts       += s_cpu_raw[ci].ints + s_cpu_raw[ci].timer_ints;
                                    }
                                    cs->num_cpus = (online > 0) ? online : 1u;
                                } else {
                                    log_status(STATUS_WARN, "init", "ZX_INFO_CPU_STATS failed (st=%d, actual=%zu).", qst, actual);
                                    cs->num_cpus = 1u;
                                }
                            } else {
                                cs->num_cpus = 1u;
                            }
                            iris_msg_hdr_init_reply((iris_msg_hdr_t*)rep_buf, req, ZX_OK,
                                                    (uint32_t)sizeof(iris_sys_cpu_stats_t));
                            g_zx_channel_write(active_srv, 0, rep_buf,
                                               (uint32_t)(sizeof(iris_msg_hdr_t) + sizeof(iris_sys_cpu_stats_t)),
                                               NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_LIST_SESSIONS) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            uint8_t sbuf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_list_resp_t)] __attribute__((aligned(8)));
                            iris_sys_session_list_resp_t* sr = (iris_sys_session_list_resp_t*)(sbuf + sizeof(iris_msg_hdr_t));
                            iris_memset(sr, 0, sizeof(*sr));
                            sr->active_session_id = (active_session >= 0 && sessions[active_session].active)
                                                        ? sessions[active_session].session_id
                                                        : 0u;
                            for (int s = 0; s < 8; ++s) {
                                if (!sessions[s].active) continue;
                                iris_sys_session_info_t* dst = &sr->sessions[sr->count++];
                                dst->session_id = sessions[s].session_id;
                                dst->is_guest   = sessions[s].is_guest ? 1u : 0u;
                                for (size_t k = 0; k < sizeof(dst->username) - 1 && sessions[s].username[k] != '\0'; ++k) {
                                    dst->username[k] = sessions[s].username[k];
                                }
                            }
                            iris_msg_hdr_init_reply((iris_msg_hdr_t*)sbuf, req, ZX_OK, sizeof(iris_sys_session_list_resp_t));
                            g_zx_channel_write(active_srv, 0, sbuf, sizeof(sbuf), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_SWITCH_USER) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            /* Keep ALL active user sessions alive while showing login screen */
                            if (comp_client != ZX_HANDLE_INVALID && g_zx_channel_write) {
                                iris_msg_hdr_t lreq;
                                iris_msg_hdr_init(&lreq, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_SHOW_LOGIN, 0x7101u, 0);
                                g_zx_channel_write(comp_client, 0, &lreq, sizeof(lreq), NULL, 0);
                            }
                            log_status(STATUS_INFO, "init", "Switched to login screen (keeping user=%s signed in).",
                                       (active_session >= 0 && sessions[active_session].active)
                                           ? sessions[active_session].username : "none");
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_SESSION_LOGOUT) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            if (proc_session_term != ZX_HANDLE_INVALID) {
                                stop_process_gracefully("terminal", &proc_session_term, NULL, true);
                            }
                            if (active_session >= 0 && sessions[active_session].active) {
                                kill_and_wait_job(&sessions[active_session].job);
                                kill_and_wait_job(&sessions[active_session].shell_job);
                                log_status(STATUS_OKAY, "init", "Logged out user=%s (sid=%u).",
                                           sessions[active_session].username, sessions[active_session].session_id);
                                sessions[active_session].active = false;
                                sessions[active_session].username[0] = '\0';
                                active_session = -1;
                            }
                            send_fshost_user_logout(fshost_client);
                            if (comp_client != ZX_HANDLE_INVALID && g_zx_channel_write) {
                                iris_msg_hdr_t lreq;
                                iris_msg_hdr_init(&lreq, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_SHOW_LOGIN, 0x7100u, 0);
                                g_zx_channel_write(comp_client, 0, &lreq, sizeof(lreq), NULL, 0);
                            }
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_PING) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init(&rep, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_PONG, req->txid, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else if (req->opcode == IRIS_SYS_OP_GET_VERSION) {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                            iris_msg_hdr_t rep;
                            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                            g_zx_channel_write(active_srv, 0, &rep, sizeof(rep), NULL, 0);
                        } else {
                            for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                                if (in_hnds[hi] != ZX_HANDLE_INVALID) g_zx_handle_close(in_hnds[hi]);
                                in_hnds[hi] = ZX_HANDLE_INVALID;
                            }
                            ah = 0;
                        }
                    }
                }
                if (pending & ZX_CHANNEL_PEER_CLOSED) {
                    g_zx_handle_close(active_srv);
                    g_sys_ctrl_srvs[slot] = ZX_HANDLE_INVALID;
                } else if (!do_shutdown) {
                    arm_port_wait(active_srv, 0, slot, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED);
                }
            } else if (kind == 8 && (pending & ZX_PROCESS_TERMINATED)) {
                if (slot < g_tracked_apps_cap && g_tracked_apps[slot].proc != ZX_HANDLE_INVALID) {
                    bool was_shell = (iris_strcmp(g_tracked_apps[slot].path, "/System/Bin/shell") == 0);
                    uint32_t exited_sid = g_tracked_apps[slot].session_id;
                    log_proc_exit(g_tracked_apps[slot].proc, g_tracked_apps[slot].pid, g_tracked_apps[slot].path);
                    g_zx_handle_close(g_tracked_apps[slot].proc);
                    g_tracked_apps[slot].proc = ZX_HANDLE_INVALID;
                    if (g_tracked_apps[slot].job != ZX_HANDLE_INVALID) {
                        if (g_zx_task_kill) g_zx_task_kill(g_tracked_apps[slot].job);
                        g_zx_handle_close(g_tracked_apps[slot].job);
                        g_tracked_apps[slot].job = ZX_HANDLE_INVALID;
                    }
                    g_tracked_apps[slot].pid  = 0;

                    /* Self-healing desktop shell: if /System/Bin/shell was killed (e.g. OOM or crash)
                     * while its session is still active, respawn it immediately so the user is never stuck. */
                    if (was_shell && !do_shutdown && has_display) {
                        for (int s = 0; s < 8; ++s) {
                            if (sessions[s].active && sessions[s].session_id == exited_sid) {
                                zx_handle_t sh_job = (sessions[s].shell_job != ZX_HANDLE_INVALID)
                                                         ? sessions[s].shell_job
                                                         : ((sessions[s].job != ZX_HANDLE_INVALID) ? sessions[s].job : g_job_apps);
                                zx_handle_t sh_fs  = request_fs_client_channel(fshost_client);
                                zx_handle_t sh_net = request_net_client_channel(net_client);
                                zx_handle_t sh_sys = create_sys_ctrl_client();
                                spawn_handle_t sh_hnds[3];
                                size_t num_sh_hnds = 0;
                                if (sh_fs  != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_fs,  PA_HND(PA_NS_DIR, 0) };
                                if (sh_sys != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_sys, PA_HND(PA_USER2, 1) };
                                if (sh_net != ZX_HANDLE_INVALID) sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_net, PA_HND(PA_USER2, 2) };
                                const char* sh_argv[2] = { "shell", NULL };
                                zx_handle_t respawned = ZX_HANDLE_INVALID;
                                if (spawn_vfs_binary(sh_job, fshost_client, "shell", "/System/Bin/shell",
                                                     1, sh_argv, sh_hnds, num_sh_hnds, &respawned) == ZX_OK) {
                                    track_session_app(respawned, ZX_HANDLE_INVALID,
                                                      exited_sid, "Desktop Shell", "/System/Bin/shell");
                                    log_status(STATUS_OKAY, "init", "Auto-respawned Desktop Shell for user=%s (sid=%u).",
                                               sessions[s].username, exited_sid);
                                } else if (respawned != ZX_HANDLE_INVALID) {
                                    g_zx_handle_close(respawned);
                                }
                                break;
                            }
                        }
                    }
                }
            } else if (kind == 1 && (pending & ZX_PROCESS_TERMINATED)) {
                zx_info_process_t pinfo;
                iris_memset(&pinfo, 0, sizeof(pinfo));
                if (g_zx_object_get_info) {
                    g_zx_object_get_info(proc_comp, ZX_INFO_PROCESS, &pinfo, sizeof(pinfo), NULL, NULL);
                }
                g_zx_handle_close(proc_comp);
                proc_comp = ZX_HANDLE_INVALID;
                if (comp_client != ZX_HANDLE_INVALID) {
                    g_zx_handle_close(comp_client);
                    comp_client = ZX_HANDLE_INVALID;
                }

                char crash_buf[256];
                snprintf(crash_buf, sizeof(crash_buf),
                         "Process: bin/iris_compositor\n"
                         "Return code: %lld\n"
                         "Observed signals: 0x%08x\n"
                         "Supervised recovery: init respawned display server\n",
                         (long long)pinfo.return_code, (unsigned int)pending);

                log_status(STATUS_FAIL, "init",
                           "Display server terminated (exit=%lld). Respawning.",
                           (long long)pinfo.return_code);
                vfs_write_file_from_buffer(fshost_client, "/tmp/compositor_crash.log",
                                           crash_buf, iris_strlen(crash_buf));
                zx_handle_t respawn_sys = create_sys_ctrl_client();
                if (spawn_compositor(gpu_client, fshost_client, respawn_sys, pty_client,
                                     false, true, &comp_client, &proc_comp) != ZX_OK) {
                    log_status(STATUS_FAIL, "init", "Failed to respawn display server.");
                } else {
                    arm_port_wait(proc_comp, 1, 0, ZX_PROCESS_TERMINATED);
                    if (comp_client != ZX_HANDLE_INVALID && net_client != ZX_HANDLE_INVALID) {
                        zx_handle_t comp_net_ch = request_net_client_channel(net_client);
                        if (comp_net_ch != ZX_HANDLE_INVALID) {
                            send_compositor_boot_stage(comp_client, 6u, comp_net_ch);
                        }
                    }
                }
            } else if (kind == 7 && (pending & ZX_PROCESS_TERMINATED)) {
                g_zx_handle_close(proc_headless_shell);
                proc_headless_shell = ZX_HANDLE_INVALID;
                log_status(STATUS_WARN, "init", "Headless serial console shell exited.");
                if (!do_shutdown && (!has_display || iris_strcmp(g_iris_mode, "shell") == 0) &&
                    fshost_client != ZX_HANDLE_INVALID && pty_client != ZX_HANDLE_INVALID) {
                    zx_handle_t sh_pty_client = request_pty_client_channel(pty_client);
                    zx_handle_t sh_fs_client  = request_fs_client_channel(fshost_client);
                    zx_handle_t sh_sys_client = create_sys_ctrl_client();
                    spawn_handle_t sh_hnds[3];
                    size_t num_sh_hnds = 0;
                    if (sh_fs_client != ZX_HANDLE_INVALID)   sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_fs_client,  PA_HND(PA_NS_DIR, 0) };
                    if (sh_pty_client != ZX_HANDLE_INVALID)  sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_pty_client, PA_HND(PA_USER0, 0) };
                    if (sh_sys_client != ZX_HANDLE_INVALID)  sh_hnds[num_sh_hnds++] = (spawn_handle_t){ sh_sys_client, PA_HND(PA_USER2, 1) };
                    const char* sh_argv[] = { "sh", "-i", NULL };
                    if (spawn_vfs_binary(g_job_apps, fshost_client, "sh", "/System/Bin/sh", 2, sh_argv,
                                         sh_hnds, num_sh_hnds, &proc_headless_shell) == ZX_OK) {
                        arm_port_wait(proc_headless_shell, 7, 0, ZX_PROCESS_TERMINATED);
                        log_status(STATUS_OKAY, "init", "Respawned interactive serial shell (/System/Bin/sh).");
                    }
                }
            } else if (kind == 4 && (pending & ZX_PROCESS_TERMINATED)) {
                zx_info_process_t pinfo;
                iris_memset(&pinfo, 0, sizeof(pinfo));
                if (g_zx_object_get_info) {
                    g_zx_object_get_info(proc_pty, ZX_INFO_PROCESS, &pinfo, sizeof(pinfo), NULL, NULL);
                }
                g_zx_handle_close(proc_pty);
                proc_pty = ZX_HANDLE_INVALID;
                if (pty_client != ZX_HANDLE_INVALID) {
                    g_zx_handle_close(pty_client);
                    pty_client = ZX_HANDLE_INVALID;
                }
                log_status(STATUS_FAIL, "init",
                           "ptyd terminated (exit=%lld). Respawning.",
                           (long long)pinfo.return_code);
                zx_handle_t pty_srv = ZX_HANDLE_INVALID;
                g_zx_channel_create(0, &pty_client, &pty_srv);
                if (!has_display) {
                    zx_handle_t root_res_pty = ZX_HANDLE_INVALID;
                    g_zx_handle_duplicate(g_root_resource, ZX_RIGHT_SAME_RIGHTS, &root_res_pty);
                    spawn_handle_t pty_hnds[] = {
                        { pty_srv,      PA_HND(PA_USER0, 0) },
                        { root_res_pty, PA_HND(PA_RESOURCE, 0) }
                    };
                    if (spawn_bootfs_binary(g_job_servers, "iris_pty", "bin/iris_pty", 0, NULL, pty_hnds, 2, &proc_pty) == ZX_OK) {
                        arm_port_wait(proc_pty, 4, 0, ZX_PROCESS_TERMINATED);
                    }
                } else {
                    spawn_handle_t pty_hnds[] = { { pty_srv, PA_HND(PA_USER0, 0) } };
                    if (spawn_bootfs_binary(g_job_servers, "iris_pty", "bin/iris_pty", 0, NULL, pty_hnds, 1, &proc_pty) == ZX_OK) {
                        arm_port_wait(proc_pty, 4, 0, ZX_PROCESS_TERMINATED);
                    }
                }
            } else if (pending & ZX_PROCESS_TERMINATED) {
                const char* sname = (kind == 2) ? "fsd" :
                                    (kind == 3) ? "cryptd" :
                                    (kind == 4) ? "ptyd" :
                                    (kind == 5) ? (has_gpu ? "virtio_gpu" : "gop_fb") : "virtio_blk";
                zx_handle_t* ph = (kind == 2) ? &proc_fshost :
                                  (kind == 3) ? &proc_crypt :
                                  (kind == 4) ? &proc_pty :
                                  (kind == 5) ? &proc_gpu : &proc_blk;
                zx_info_process_t pinfo;
                iris_memset(&pinfo, 0, sizeof(pinfo));
                if (g_zx_object_get_info) {
                    g_zx_object_get_info(*ph, ZX_INFO_PROCESS, &pinfo, sizeof(pinfo), NULL, NULL);
                }
                log_status(STATUS_FAIL, "init", "Core service %s terminated unexpectedly (exit=%lld).",
                           sname, (long long)pinfo.return_code);
                g_zx_handle_close(*ph);
                *ph = ZX_HANDLE_INVALID;

                if (!do_shutdown && (kind == 2 || kind == 3 || kind == 6)) {
                    log_status(STATUS_FAIL, "init",
                               "Critical storage service %s crashed (exit=%lld). Showing panic screen...",
                               sname, (long long)pinfo.return_code);

                    /* Display OS X-style panic curtain with crash collection progress if displayd is alive */
                    if (comp_client != ZX_HANDLE_INVALID && g_zx_channel_write) {
                        uint8_t pbuf[sizeof(iris_msg_hdr_t) + sizeof(iris_compositor_panic_req_t)] __attribute__((aligned(8)));
                        iris_compositor_panic_req_t* preq =
                            (iris_compositor_panic_req_t*)(pbuf + sizeof(iris_msg_hdr_t));
                        iris_memset(preq, 0, sizeof(*preq));
                        snprintf(preq->service, sizeof(preq->service), "%s", sname);
                        snprintf(preq->reason, sizeof(preq->reason),
                                 "A required storage service stopped unexpectedly.");
                        preq->exit_code = pinfo.return_code;

                        const uint32_t steps[4] = { 0u, 35u, 70u, 100u };
                        for (int s = 0; s < 4; ++s) {
                            preq->progress_pct = steps[s];
                            iris_msg_hdr_init((iris_msg_hdr_t*)pbuf, IRIS_PROTO_COMPOSITOR,
                                              IRIS_COMPOSITOR_OP_SHOW_PANIC, (uint32_t)(9000 + s),
                                              sizeof(*preq));
                            g_zx_channel_write(comp_client, 0, pbuf, sizeof(pbuf), NULL, 0);
                            if (s == 1 && kind != 2 && fshost_client != ZX_HANDLE_INVALID) {
                                char plog[256];
                                snprintf(plog, sizeof(plog),
                                         "Fatal service crash: %s (exit=%lld)\n",
                                         sname, (long long)pinfo.return_code);
                                vfs_write_file_from_buffer(fshost_client, "/tmp/panic.log",
                                                           plog, iris_strlen(plog));
                            }
                            if (g_zx_nanosleep) {
                                g_zx_nanosleep(iris_deadline_after(800000000ULL)); /* 0.8s per step */
                            }
                        }
                    }

                    if (g_zx_system_powerctl && g_root_resource != ZX_HANDLE_INVALID) {
                        g_zx_system_powerctl(g_root_resource, ZX_SYSTEM_POWERCTL_REBOOT, NULL);
                    }
                    for (;;) {
                        if (g_zx_nanosleep) {
                            g_zx_nanosleep(ZX_TIME_INFINITE);
                        }
                    }
                }
            }
        }

        if (do_shutdown) {
            log_status(STATUS_OKAY, "init", "Initiating reverse-dependency graceful %s...",
                       do_reboot ? "reboot" : "poweroff");
            if (proc_headless_shell != ZX_HANDLE_INVALID) {
                stop_process_gracefully("sh", &proc_headless_shell, NULL, true);
            }
            if (proc_session_term != ZX_HANDLE_INVALID) {
                stop_process_gracefully("terminal", &proc_session_term, NULL, true);
            }
            for (int s = 0; s < 8; ++s) {
                if (sessions[s].job != ZX_HANDLE_INVALID) {
                    kill_and_wait_job(&sessions[s].job);
                }
                if (sessions[s].shell_job != ZX_HANDLE_INVALID) {
                    kill_and_wait_job(&sessions[s].shell_job);
                }
            }
            if (g_job_apps != ZX_HANDLE_INVALID && g_job_apps != g_root_job && g_zx_task_kill) {
                g_zx_task_kill(g_job_apps);
                if (g_zx_object_wait_one) {
                    zx_time_t app_deadline = iris_deadline_after(1000000000ULL);
                    zx_signals_t obs = 0;
                    zx_status_t wst = g_zx_object_wait_one(g_job_apps, ZX_JOB_NO_PROCESSES, app_deadline, &obs);
                    if (wst == ZX_OK && !(obs & ZX_JOB_NO_JOBS)) {
                        g_zx_object_wait_one(g_job_apps, ZX_JOB_NO_JOBS, app_deadline, &obs);
                    }
                }
            }
            send_fshost_user_logout(fshost_client);
            stop_process_gracefully("displayd", &proc_comp, &comp_client, false);
            stop_process_gracefully("netd", &proc_netstack, &net_client, false);
            stop_process_gracefully("virtio_net", &proc_net_drv, NULL, true);
            stop_process_gracefully("ptyd", &proc_pty, &pty_client, true);
            send_fshost_sync(fshost_client);
            stop_process_gracefully("fsd", &proc_fshost, &fshost_client, false);
            send_crypt_lock(crypt_client_for_its);
            stop_process_gracefully("cryptd", &proc_crypt, &crypt_client_for_its, false);
            stop_process_gracefully(has_gpu ? "virtio_gpu" : "gop_fb", &proc_gpu, &gpu_client, false);
            stop_process_gracefully("virtio_blk", &proc_blk, &blk_client, false);

            /* Brief pause so host UI / key-up events drain cleanly before ACPI poweroff */
            if (g_zx_nanosleep) {
                g_zx_nanosleep(iris_deadline_after(200000000ULL));
            }
            if (g_zx_system_powerctl && g_root_resource != ZX_HANDLE_INVALID) {
                zx_system_powerctl_arg_t arg;
                iris_memset(&arg, 0, sizeof(arg));
                g_zx_system_powerctl(g_root_resource,
                                     do_reboot ? ZX_SYSTEM_POWERCTL_REBOOT : ZX_SYSTEM_POWERCTL_SHUTDOWN,
                                     &arg);
            }
        }
    }

    for (;;) {
        g_zx_nanosleep(ZX_TIME_INFINITE);
    }
}
