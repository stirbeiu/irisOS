/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/mlibc-sysdeps/iris/generic/generic.cpp
 * Purpose: irisOS sysdeps implementation for mlibc (memory, console, futex, TCB, process).
 *
 * Licensing: MIT License. Permissive Zone 1 sysdeps source.
 */

#include <bits/ensure.h>
#include <mlibc/debug.hpp>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/tcb.hpp>
#include <mlibc/thread.hpp>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <netinet/in.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <termios.h>
#include <bits/winsize.h>

#include <zircon/types.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/object.h>
#include <zircon/syscalls/system.h>
#include <zircon/process.h>
#include <zircon/processargs.h>

#ifndef RB_AUTOBOOT
#define RB_AUTOBOOT    0x01234567u
#define RB_HALT_SYSTEM 0xcdef0123u
#define RB_POWER_OFF   0x4321fedcu
#endif

#ifndef PA_FD
#define PA_FD 0x30u
#endif
#ifndef PA_NS_DIR
#define PA_NS_DIR 0x20u
#endif

#include <iris/ipc.h>

/* ==============================================================================
 * Global Capability Handle Storage
 * ============================================================================== */

#define IRIS_MAX_STARTUP_HANDLES 64
static zx_handle_t g_startup_handles[IRIS_MAX_STARTUP_HANDLES];
static uint32_t g_startup_handle_info[IRIS_MAX_STARTUP_HANDLES];
static size_t g_num_startup_handles = 0;

static zx_handle_t g_process_self = ZX_HANDLE_INVALID;
static zx_handle_t g_thread_self = ZX_HANDLE_INVALID;
static zx_handle_t g_vmar_root_self = ZX_HANDLE_INVALID;
static zx_handle_t g_job_default = ZX_HANDLE_INVALID;
static zx_handle_t g_debuglog_handle = ZX_HANDLE_INVALID;

#include <iris/fd_table.h>
#include <iris/spawn.h>

static zx_handle_t g_vdso_vmo = ZX_HANDLE_INVALID;
static zx_handle_t g_bootfs_vmo = ZX_HANDLE_INVALID;
static zx_handle_t g_fshost_channel = ZX_HANDLE_INVALID;
static zx_handle_t g_pty_channel = ZX_HANDLE_INVALID;
static zx_handle_t g_compositor_channel = ZX_HANDLE_INVALID;

extern "C" zx_handle_t iris_root_resource(void);

extern "C" void iris_set_compositor_channel(zx_handle_t handle) {
    g_compositor_channel = handle;
}

extern "C" zx_handle_t iris_get_compositor_channel(void) {
    if (g_compositor_channel == ZX_HANDLE_INVALID) {
        g_compositor_channel = zx_take_startup_handle(PA_HND(PA_USER0, 1));
    }
    return g_compositor_channel;
}

extern "C" zx_handle_t iris_get_bootfs_vmo(void) {
    return g_bootfs_vmo;
}

extern "C" void iris_set_vmar_root(zx_handle_t handle) {
    g_vmar_root_self = handle;
}

extern "C" void iris_set_job_default(zx_handle_t handle) {
    g_job_default = handle;
}

extern "C" void iris_set_vdso_vmo(zx_handle_t handle) {
    g_vdso_vmo = handle;
}

extern "C" void iris_set_bootfs_vmo(zx_handle_t handle) {
    g_bootfs_vmo = handle;
}

extern "C" void iris_set_fshost_channel(zx_handle_t handle) {
    g_fshost_channel = handle;
}

extern "C" zx_handle_t iris_get_fshost_channel(void) {
    if (g_fshost_channel == ZX_HANDLE_INVALID) {
        g_fshost_channel = zx_take_startup_handle(PA_HND(PA_NS_DIR, 0));
    }
    return g_fshost_channel;
}

extern "C" zx_handle_t iris_get_fs_channel(void) {
    return iris_get_fshost_channel();
}

extern "C" void iris_set_pty_channel(zx_handle_t handle) {
    g_pty_channel = handle;
}

static zx_handle_t g_system_channel = ZX_HANDLE_INVALID;

extern "C" void iris_set_system_channel(zx_handle_t handle) {
    g_system_channel = handle;
}

extern "C" zx_handle_t iris_get_system_channel(void) {
    if (g_system_channel == ZX_HANDLE_INVALID) {
        g_system_channel = zx_take_startup_handle(PA_HND(PA_USER2, 1));
    }
    return g_system_channel;
}

static zx_handle_t g_net_channel = ZX_HANDLE_INVALID;

extern "C" void iris_set_net_channel(zx_handle_t handle) {
    g_net_channel = handle;
}

extern "C" zx_handle_t iris_get_net_channel(void) {
    if (g_net_channel == ZX_HANDLE_INVALID) {
        g_net_channel = zx_take_startup_handle(PA_HND(PA_USER2, 2));
    }
    return g_net_channel;
}

extern "C" iris_fd_entry_t* iris_fd_get(int fd);

extern "C" zx_handle_t iris_get_pty_channel(void) {
    if (g_pty_channel != ZX_HANDLE_INVALID) {
        return g_pty_channel;
    }
    iris_fd_entry_t* e0 = iris_fd_get(0);
    if (e0 && e0->type == IRIS_FD_PTY && e0->handle != ZX_HANDLE_INVALID) {
        return e0->handle;
    }
    iris_fd_entry_t* e1 = iris_fd_get(1);
    if (e1 && e1->type == IRIS_FD_PTY && e1->handle != ZX_HANDLE_INVALID) {
        return e1->handle;
    }
    return ZX_HANDLE_INVALID;
}

extern "C" zx_handle_t iris_get_debuglog(void) {
    if (g_debuglog_handle == ZX_HANDLE_INVALID) {
        g_debuglog_handle = zx_take_startup_handle(PA_HND(PA_FDIO_LOGGER, 0));
    }
    return g_debuglog_handle;
}

/* ==============================================================================
 * Client-Side File Descriptor Table (int fd -> zx_handle_t)
 * ============================================================================== */

static iris_fd_entry_t g_fd_table[IRIS_MAX_FD];
static bool g_fd_table_initialized = false;

extern "C" void iris_fd_table_init(void) {
    if (g_fd_table_initialized) {
        return;
    }
    for (int i = 0; i < IRIS_MAX_FD; i++) {
        g_fd_table[i].handle = ZX_HANDLE_INVALID;
        g_fd_table[i].flags = 0;
        g_fd_table[i].offset = 0;
        g_fd_table[i].type = IRIS_FD_CLOSED;
    }

    // Default stdio (FDs 0, 1, 2) to debuglog until channels are bound
    g_fd_table[0].handle = g_debuglog_handle;
    g_fd_table[0].flags = O_RDONLY;
    g_fd_table[0].offset = 0;
    g_fd_table[0].type = IRIS_FD_DEBUGLOG;

    g_fd_table[1].handle = g_debuglog_handle;
    g_fd_table[1].flags = O_WRONLY;
    g_fd_table[1].offset = 0;
    g_fd_table[1].type = IRIS_FD_DEBUGLOG;

    g_fd_table[2].handle = g_debuglog_handle;
    g_fd_table[2].flags = O_WRONLY;
    g_fd_table[2].offset = 0;
    g_fd_table[2].type = IRIS_FD_DEBUGLOG;

    g_fd_table_initialized = true;
}

extern "C" void iris_set_debuglog(zx_handle_t handle) {
    g_debuglog_handle = handle;
    if (!g_fd_table_initialized) {
        iris_fd_table_init();
    }
    for (int fd = 0; fd < 3; fd++) {
        if (g_fd_table[fd].type == IRIS_FD_DEBUGLOG) {
            g_fd_table[fd].handle = handle;
        }
    }
}

extern "C" int iris_fd_bind(int fd, zx_handle_t handle, iris_fd_type_t type, int flags) {
    if (!g_fd_table_initialized) {
        iris_fd_table_init();
    }
    if (fd < 0 || fd >= IRIS_MAX_FD) {
        return -1;
    }
    if (g_fd_table[fd].type == IRIS_FD_CHANNEL && g_fd_table[fd].handle != ZX_HANDLE_INVALID) {
        zx_handle_close(g_fd_table[fd].handle);
    }
    g_fd_table[fd].handle = handle;
    g_fd_table[fd].flags = flags;
    g_fd_table[fd].offset = 0;
    g_fd_table[fd].type = type;
    return 0;
}

extern "C" int iris_fd_alloc(zx_handle_t handle, iris_fd_type_t type, int flags) {
    if (!g_fd_table_initialized) {
        iris_fd_table_init();
    }
    for (int fd = 3; fd < IRIS_MAX_FD; fd++) {
        if (g_fd_table[fd].type == IRIS_FD_CLOSED) {
            g_fd_table[fd].handle = handle;
            g_fd_table[fd].flags = flags;
            g_fd_table[fd].offset = 0;
            g_fd_table[fd].type = type;
            return fd;
        }
    }
    return -1;
}

extern "C" iris_fd_entry_t* iris_fd_get(int fd) {
    if (!g_fd_table_initialized) {
        iris_fd_table_init();
    }
    if (fd < 0 || fd >= IRIS_MAX_FD) {
        return nullptr;
    }
    return &g_fd_table[fd];
}

extern "C" zx_handle_t iris_fd_get_handle(int fd) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return ZX_HANDLE_INVALID;
    }
    return entry->handle;
}

extern "C" int iris_fd_close(int fd) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return -1;
    }
    if ((entry->type == IRIS_FD_CHANNEL || entry->type == IRIS_FD_SOCKET) && entry->handle != ZX_HANDLE_INVALID) {
        zx_handle_close(entry->handle);
    }
    entry->handle = ZX_HANDLE_INVALID;
    entry->flags = 0;
    entry->offset = 0;
    entry->type = IRIS_FD_CLOSED;
    return 0;
}

extern "C" int iris_fd_count_open(void) {
    if (!g_fd_table_initialized) {
        iris_fd_table_init();
    }
    int count = 0;
    for (int i = 0; i < IRIS_MAX_FD; i++) {
        if (g_fd_table[i].type != IRIS_FD_CLOSED) {
            count++;
        }
    }
    return count;
}

extern "C" void iris_init_startup_handles(size_t nhandles, const zx_handle_t handles[], const uint32_t handle_info[]) {
    if (nhandles > IRIS_MAX_STARTUP_HANDLES) {
        nhandles = IRIS_MAX_STARTUP_HANDLES;
    }
    for (size_t i = 0; i < nhandles; ++i) {
        g_startup_handles[i] = handles[i];
        g_startup_handle_info[i] = handle_info[i];
    }
    g_num_startup_handles = nhandles;
}

extern "C" zx_handle_t zx_take_startup_handle(uint32_t hnd_info) {
    for (size_t i = 0; i < g_num_startup_handles; ++i) {
        if (g_startup_handle_info[i] == hnd_info) {
            zx_handle_t h = g_startup_handles[i];
            g_startup_handles[i] = ZX_HANDLE_INVALID;
            g_startup_handle_info[i] = 0;
            return h;
        }
    }
    return ZX_HANDLE_INVALID;
}

extern "C" [[gnu::weak]] void iris_init_runtime(zx_handle_t proc, zx_handle_t vmar, zx_handle_t job);

extern "C" void iris_set_process_handles(zx_handle_t proc, zx_handle_t thrd, zx_handle_t vmar, zx_handle_t job) {
    if (proc != ZX_HANDLE_INVALID) g_process_self = proc;
    if (thrd != ZX_HANDLE_INVALID) g_thread_self = thrd;
    if (vmar != ZX_HANDLE_INVALID) g_vmar_root_self = vmar;
    if (job != ZX_HANDLE_INVALID) g_job_default = job;
    if (iris_init_runtime) {
        iris_init_runtime(proc, vmar, job);
    }
}

extern "C" zx_handle_t zx_process_self(void) {
    if (g_process_self == ZX_HANDLE_INVALID) {
        g_process_self = zx_take_startup_handle(PA_HND(PA_PROC_SELF, 0));
    }
    return g_process_self;
}

extern "C" zx_handle_t zx_thread_self(void) {
    if (g_thread_self == ZX_HANDLE_INVALID) {
        g_thread_self = zx_take_startup_handle(PA_HND(PA_THREAD_SELF, 0));
    }
    return g_thread_self;
}

extern "C" zx_handle_t zx_vmar_root_self(void) {
    if (g_vmar_root_self == ZX_HANDLE_INVALID) {
        g_vmar_root_self = zx_take_startup_handle(PA_HND(PA_VMAR_ROOT, 0));
    }
    return g_vmar_root_self;
}

extern "C" zx_handle_t zx_job_default(void) {
    if (g_job_default == ZX_HANDLE_INVALID) {
        g_job_default = zx_take_startup_handle(PA_HND(PA_JOB_DEFAULT, 0));
    }
    return g_job_default;
}

/* ==============================================================================
 * Freestanding 64-bit ELF vDSO Dynamic Resolver
 * ============================================================================== */

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr_local;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr_local;

typedef struct {
    int64_t d_tag;
    union {
        uint64_t d_val;
        uint64_t d_ptr;
    } d_un;
} Elf64_Dyn_local;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym_local;

#define PT_DYNAMIC 2
#define DT_NULL    0
#define DT_STRTAB  5
#define DT_SYMTAB  6
#define DT_STRSZ   10

static void* vdso_sym_lookup(uintptr_t base, const char* name) {
    if (base == 0 || name == nullptr) {
        return nullptr;
    }
    const uint8_t* base_ptr = reinterpret_cast<const uint8_t*>(base);
    const Elf64_Ehdr_local* ehdr = reinterpret_cast<const Elf64_Ehdr_local*>(base_ptr);
    if (ehdr->e_ident[0] != 0x7f || ehdr->e_ident[1] != 'E' ||
        ehdr->e_ident[2] != 'L'  || ehdr->e_ident[3] != 'F') {
        return nullptr;
    }

    const Elf64_Phdr_local* phdr = reinterpret_cast<const Elf64_Phdr_local*>(base_ptr + ehdr->e_phoff);
    const Elf64_Dyn_local* dyn = nullptr;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const Elf64_Dyn_local*>(base_ptr + phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) {
        return nullptr;
    }

    const Elf64_Sym_local* symtab = nullptr;
    const char* strtab = nullptr;
    size_t strsz = 0;

    for (const Elf64_Dyn_local* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_SYMTAB) {
            symtab = reinterpret_cast<const Elf64_Sym_local*>(base_ptr + d->d_un.d_ptr);
        } else if (d->d_tag == DT_STRTAB) {
            strtab = reinterpret_cast<const char*>(base_ptr + d->d_un.d_ptr);
        } else if (d->d_tag == DT_STRSZ) {
            strsz = d->d_un.d_val;
        }
    }

    if (!symtab || !strtab) {
        return nullptr;
    }

    size_t num_syms = (reinterpret_cast<uintptr_t>(strtab) - reinterpret_cast<uintptr_t>(symtab)) / sizeof(Elf64_Sym_local);
    for (size_t i = 0; i < num_syms; i++) {
        if (symtab[i].st_name < strsz) {
            const char* s = strtab + symtab[i].st_name;
            const char* n = name;
            while (*s && *n && (*s == *n)) {
                s++;
                n++;
            }
            if (*s == '\0' && *n == '\0') {
                return const_cast<void*>(reinterpret_cast<const void*>(base_ptr + symtab[i].st_value));
            }
        }
    }
    return nullptr;
}

/* Function pointers to vDSO syscall implementations */
static zx_status_t (*pfn_zx_channel_read)(
    zx_handle_t handle, uint32_t options, void* bytes,
    zx_handle_t* handles, uint32_t num_bytes, uint32_t num_handles,
    uint32_t* actual_bytes, uint32_t* actual_handles) = nullptr;
static zx_status_t (*pfn_zx_channel_write)(
    zx_handle_t handle, uint32_t options, const void* bytes, uint32_t num_bytes,
    const zx_handle_t* handles, uint32_t num_handles) = nullptr;
static zx_status_t (*pfn_zx_channel_create)(uint32_t options, zx_handle_t* out0, zx_handle_t* out1) = nullptr;
static zx_status_t (*pfn_zx_channel_call)(
    zx_handle_t handle, uint32_t options, zx_time_t deadline,
    const zx_channel_call_args_t* args, uint32_t* actual_bytes, uint32_t* actual_handles) = nullptr;
static zx_status_t (*pfn_zx_socket_create)(uint32_t options, zx_handle_t* out0, zx_handle_t* out1) = nullptr;
static zx_status_t (*pfn_zx_socket_write)(zx_handle_t handle, uint32_t options, const void* buffer, size_t buffer_size, size_t* actual) = nullptr;
static zx_status_t (*pfn_zx_socket_read)(zx_handle_t handle, uint32_t options, void* buffer, size_t buffer_size, size_t* actual) = nullptr;

static zx_status_t (*pfn_zx_handle_close)(zx_handle_t handle) = nullptr;
static zx_status_t (*pfn_zx_handle_duplicate)(zx_handle_t handle, zx_rights_t rights, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_debuglog_write)(zx_handle_t handle, uint32_t options, const void* buffer, size_t buffer_size) = nullptr;
static zx_status_t (*pfn_zx_vmo_create)(uint64_t size, uint32_t options, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_vmo_replace_as_executable)(zx_handle_t handle, zx_handle_t vmex, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_vmo_get_size)(zx_handle_t handle, uint64_t* size) = nullptr;
static zx_status_t (*pfn_zx_vmo_set_size)(zx_handle_t handle, uint64_t size) = nullptr;
static zx_status_t (*pfn_zx_vmo_read)(zx_handle_t handle, void* data, uint64_t offset, size_t len) = nullptr;
static zx_status_t (*pfn_zx_vmo_write)(zx_handle_t handle, const void* data, uint64_t offset, size_t len) = nullptr;
static zx_status_t (*pfn_zx_vmar_map)(zx_handle_t vmar, zx_vm_option_t options, uint64_t vmar_offset,
                                      zx_handle_t vmo, uint64_t vmo_offset, uint64_t len, zx_vaddr_t* ptr) = nullptr;
static zx_status_t (*pfn_zx_vmar_unmap)(zx_handle_t vmar, zx_vaddr_t addr, uint64_t len) = nullptr;
static zx_status_t (*pfn_zx_vmar_allocate)(zx_handle_t parent_vmar, zx_vm_option_t options,
                                           uint64_t offset, uint64_t size,
                                           zx_handle_t* child_vmar, zx_vaddr_t* child_addr) = nullptr;
static zx_status_t (*pfn_zx_process_create)(zx_handle_t job, const char* name, size_t name_len,
                                            uint32_t options, zx_handle_t* proc_handle, zx_handle_t* vmar_handle) = nullptr;
static zx_status_t (*pfn_zx_process_start)(zx_handle_t handle, zx_handle_t thread,
                                           zx_vaddr_t entry, zx_vaddr_t stack,
                                           zx_handle_t arg1, uintptr_t arg2) = nullptr;
static void        (*pfn_zx_process_exit)(int64_t retcode) = nullptr;
static zx_status_t (*pfn_zx_thread_create)(zx_handle_t process, const char* name, size_t name_len,
                                           uint32_t options, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_thread_start)(zx_handle_t handle, zx_vaddr_t thread_entry,
                                          zx_vaddr_t stack, uintptr_t arg1, uintptr_t arg2) = nullptr;
static void        (*pfn_zx_thread_exit)(void) = nullptr;
static zx_status_t (*pfn_zx_object_set_property)(zx_handle_t handle, uint32_t property, const void* value, size_t size) = nullptr;
static zx_status_t (*pfn_zx_nanosleep)(zx_time_t deadline) = nullptr;
static zx_time_t   (*pfn_zx_clock_get)(zx_clock_t clock_id) = nullptr;
static zx_time_t   (*pfn_zx_clock_get_monotonic)(void) = nullptr;
static zx_status_t (*pfn_zx_futex_wait)(const zx_futex_t* value_ptr, int current_value, zx_time_t deadline) = nullptr;
static zx_status_t (*pfn_zx_futex_wake)(const zx_futex_t* value_ptr, uint32_t count) = nullptr;

static zx_status_t (*pfn_zx_vmo_create_physical)(zx_handle_t rsrc, zx_paddr_t paddr, size_t size, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_vmo_create_contiguous)(zx_handle_t bti, size_t size, uint32_t alignment_log2, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_iommu_create)(zx_handle_t rsrc, uint32_t type, const void* desc, size_t desc_len, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_bti_create)(zx_handle_t iommu, uint32_t options, uint64_t bti_id, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_bti_pin)(zx_handle_t bti, uint32_t options, zx_handle_t vmo, uint64_t offset, uint64_t size, zx_paddr_t* addrs, size_t addrs_count, zx_handle_t* pmt) = nullptr;
static zx_status_t (*pfn_zx_pmt_unpin)(zx_handle_t pmt) = nullptr;
static zx_status_t (*pfn_zx_object_wait_one)(zx_handle_t handle, zx_signals_t signals, zx_time_t deadline, zx_signals_t* observed) = nullptr;
static zx_status_t (*pfn_zx_object_wait_many)(zx_wait_item_t* items, size_t num_items, zx_time_t deadline) = nullptr;
static zx_status_t (*pfn_zx_debug_read)(zx_handle_t handle, char* buffer, size_t* buffer_size) = nullptr;
static zx_status_t (*pfn_zx_debug_write)(const char* buffer, size_t buffer_size) = nullptr;
static zx_status_t (*pfn_zx_object_get_info)(zx_handle_t handle, uint32_t topic, void* buffer, size_t buffer_size, size_t* actual, size_t* avail) = nullptr;
static zx_status_t (*pfn_zx_task_kill)(zx_handle_t handle) = nullptr;
static zx_status_t (*pfn_zx_system_powerctl)(zx_handle_t rsrc, uint32_t cmd, const zx_system_powerctl_arg_t* arg) = nullptr;
static zx_status_t (*pfn_zx_framebuffer_get_info)(zx_handle_t resource, uint32_t* format, uint32_t* width, uint32_t* height, uint32_t* stride) = nullptr;
static zx_status_t (*pfn_zx_framebuffer_set_range)(zx_handle_t resource, zx_handle_t vmo, uint32_t len, uint32_t format, uint32_t width, uint32_t height, uint32_t stride) = nullptr;
static zx_status_t (*pfn_zx_port_create)(uint32_t options, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_port_queue)(zx_handle_t handle, const zx_port_packet_t* packet) = nullptr;
static zx_status_t (*pfn_zx_port_wait)(zx_handle_t handle, zx_time_t deadline, zx_port_packet_t* packet) = nullptr;
static zx_status_t (*pfn_zx_object_wait_async)(zx_handle_t handle, zx_handle_t port, uint64_t key, zx_signals_t signals, uint32_t options) = nullptr;
static zx_status_t (*pfn_zx_fifo_create)(size_t elem_count, size_t elem_size, uint32_t options, zx_handle_t* out0, zx_handle_t* out1) = nullptr;
static zx_status_t (*pfn_zx_fifo_read)(zx_handle_t handle, size_t elem_size, void* data, size_t count, size_t* actual_count) = nullptr;
static zx_status_t (*pfn_zx_fifo_write)(zx_handle_t handle, size_t elem_size, const void* data, size_t count, size_t* actual_count) = nullptr;
static zx_status_t (*pfn_zx_interrupt_create)(zx_handle_t src_obj, uint32_t src_num, uint32_t options, zx_handle_t* out) = nullptr;
static zx_status_t (*pfn_zx_interrupt_wait)(zx_handle_t handle, zx_time_t* out_timestamp) = nullptr;
static zx_status_t (*pfn_zx_interrupt_bind)(zx_handle_t handle, zx_handle_t port, uint64_t key, uint32_t options) = nullptr;
static zx_status_t (*pfn_zx_interrupt_ack)(zx_handle_t handle) = nullptr;

static void* vdso_find(uintptr_t base, const char* name, const char* name_with_underscore) {
    void* ptr = vdso_sym_lookup(base, name_with_underscore);
    if (!ptr) {
        ptr = vdso_sym_lookup(base, name);
    }
    return ptr;
}

extern "C" void iris_vdso_init(uintptr_t base) {
    if (base == 0) return;

    pfn_zx_channel_read       = (decltype(pfn_zx_channel_read))vdso_find(base, "zx_channel_read", "_zx_channel_read");
    pfn_zx_channel_write      = (decltype(pfn_zx_channel_write))vdso_find(base, "zx_channel_write", "_zx_channel_write");
    pfn_zx_channel_create     = (decltype(pfn_zx_channel_create))vdso_find(base, "zx_channel_create", "_zx_channel_create");
    pfn_zx_channel_call       = (decltype(pfn_zx_channel_call))vdso_find(base, "zx_channel_call", "_zx_channel_call");
    pfn_zx_handle_close       = (decltype(pfn_zx_handle_close))vdso_find(base, "zx_handle_close", "_zx_handle_close");
    pfn_zx_handle_duplicate   = (decltype(pfn_zx_handle_duplicate))vdso_find(base, "zx_handle_duplicate", "_zx_handle_duplicate");
    pfn_zx_debuglog_write     = (decltype(pfn_zx_debuglog_write))vdso_find(base, "zx_debuglog_write", "_zx_debuglog_write");
    pfn_zx_vmo_create         = (decltype(pfn_zx_vmo_create))vdso_find(base, "zx_vmo_create", "_zx_vmo_create");
    pfn_zx_vmo_replace_as_executable = (decltype(pfn_zx_vmo_replace_as_executable))vdso_find(base, "zx_vmo_replace_as_executable", "_zx_vmo_replace_as_executable");
    pfn_zx_vmo_get_size       = (decltype(pfn_zx_vmo_get_size))vdso_find(base, "zx_vmo_get_size", "_zx_vmo_get_size");
    pfn_zx_vmo_set_size       = (decltype(pfn_zx_vmo_set_size))vdso_find(base, "zx_vmo_set_size", "_zx_vmo_set_size");
    pfn_zx_vmo_read           = (decltype(pfn_zx_vmo_read))vdso_find(base, "zx_vmo_read", "_zx_vmo_read");
    pfn_zx_vmo_write          = (decltype(pfn_zx_vmo_write))vdso_find(base, "zx_vmo_write", "_zx_vmo_write");
    pfn_zx_vmar_map           = (decltype(pfn_zx_vmar_map))vdso_find(base, "zx_vmar_map", "_zx_vmar_map");
    pfn_zx_vmar_unmap         = (decltype(pfn_zx_vmar_unmap))vdso_find(base, "zx_vmar_unmap", "_zx_vmar_unmap");
    pfn_zx_vmar_allocate      = (decltype(pfn_zx_vmar_allocate))vdso_find(base, "zx_vmar_allocate", "_zx_vmar_allocate");
    pfn_zx_process_create     = (decltype(pfn_zx_process_create))vdso_find(base, "zx_process_create", "_zx_process_create");
    pfn_zx_process_start      = (decltype(pfn_zx_process_start))vdso_find(base, "zx_process_start", "_zx_process_start");
    pfn_zx_process_exit       = (decltype(pfn_zx_process_exit))vdso_find(base, "zx_process_exit", "_zx_process_exit");
    pfn_zx_thread_create      = (decltype(pfn_zx_thread_create))vdso_find(base, "zx_thread_create", "_zx_thread_create");
    pfn_zx_thread_start       = (decltype(pfn_zx_thread_start))vdso_find(base, "zx_thread_start", "_zx_thread_start");
    pfn_zx_thread_exit        = (decltype(pfn_zx_thread_exit))vdso_find(base, "zx_thread_exit", "_zx_thread_exit");
    pfn_zx_object_set_property= (decltype(pfn_zx_object_set_property))vdso_find(base, "zx_object_set_property", "_zx_object_set_property");
    pfn_zx_nanosleep          = (decltype(pfn_zx_nanosleep))vdso_find(base, "zx_nanosleep", "_zx_nanosleep");
    pfn_zx_clock_get          = (decltype(pfn_zx_clock_get))vdso_find(base, "zx_clock_get", "_zx_clock_get");
    pfn_zx_clock_get_monotonic= (decltype(pfn_zx_clock_get_monotonic))vdso_find(base, "zx_clock_get_monotonic", "_zx_clock_get_monotonic");
    pfn_zx_futex_wait         = (decltype(pfn_zx_futex_wait))vdso_find(base, "zx_futex_wait", "_zx_futex_wait");
    pfn_zx_futex_wake         = (decltype(pfn_zx_futex_wake))vdso_find(base, "zx_futex_wake", "_zx_futex_wake");
    pfn_zx_vmo_create_physical   = (decltype(pfn_zx_vmo_create_physical))vdso_find(base, "zx_vmo_create_physical", "_zx_vmo_create_physical");
    pfn_zx_vmo_create_contiguous = (decltype(pfn_zx_vmo_create_contiguous))vdso_find(base, "zx_vmo_create_contiguous", "_zx_vmo_create_contiguous");
    pfn_zx_iommu_create          = (decltype(pfn_zx_iommu_create))vdso_find(base, "zx_iommu_create", "_zx_iommu_create");
    pfn_zx_bti_create            = (decltype(pfn_zx_bti_create))vdso_find(base, "zx_bti_create", "_zx_bti_create");
    pfn_zx_bti_pin               = (decltype(pfn_zx_bti_pin))vdso_find(base, "zx_bti_pin", "_zx_bti_pin");
    pfn_zx_pmt_unpin             = (decltype(pfn_zx_pmt_unpin))vdso_find(base, "zx_pmt_unpin", "_zx_pmt_unpin");
    pfn_zx_object_wait_one       = (decltype(pfn_zx_object_wait_one))vdso_find(base, "zx_object_wait_one", "_zx_object_wait_one");
    pfn_zx_object_wait_many      = (decltype(pfn_zx_object_wait_many))vdso_find(base, "zx_object_wait_many", "_zx_object_wait_many");
    pfn_zx_debug_read            = (decltype(pfn_zx_debug_read))vdso_find(base, "zx_debug_read", "_zx_debug_read");
    pfn_zx_debug_write           = (decltype(pfn_zx_debug_write))vdso_find(base, "zx_debug_write", "_zx_debug_write");
    pfn_zx_object_get_info       = (decltype(pfn_zx_object_get_info))vdso_find(base, "zx_object_get_info", "_zx_object_get_info");
    pfn_zx_socket_create         = (decltype(pfn_zx_socket_create))vdso_find(base, "zx_socket_create", "_zx_socket_create");
    pfn_zx_socket_write          = (decltype(pfn_zx_socket_write))vdso_find(base, "zx_socket_write", "_zx_socket_write");
    pfn_zx_socket_read           = (decltype(pfn_zx_socket_read))vdso_find(base, "zx_socket_read", "_zx_socket_read");
    pfn_zx_task_kill             = (decltype(pfn_zx_task_kill))vdso_find(base, "zx_task_kill", "_zx_task_kill");
    pfn_zx_system_powerctl       = (decltype(pfn_zx_system_powerctl))vdso_find(base, "zx_system_powerctl", "_zx_system_powerctl");
    pfn_zx_framebuffer_get_info  = (decltype(pfn_zx_framebuffer_get_info))vdso_find(base, "zx_framebuffer_get_info", "_zx_framebuffer_get_info");
    pfn_zx_framebuffer_set_range = (decltype(pfn_zx_framebuffer_set_range))vdso_find(base, "zx_framebuffer_set_range", "_zx_framebuffer_set_range");
    pfn_zx_port_create           = (decltype(pfn_zx_port_create))vdso_find(base, "zx_port_create", "_zx_port_create");
    pfn_zx_port_queue            = (decltype(pfn_zx_port_queue))vdso_find(base, "zx_port_queue", "_zx_port_queue");
    pfn_zx_port_wait             = (decltype(pfn_zx_port_wait))vdso_find(base, "zx_port_wait", "_zx_port_wait");
    pfn_zx_object_wait_async     = (decltype(pfn_zx_object_wait_async))vdso_find(base, "zx_object_wait_async", "_zx_object_wait_async");
    pfn_zx_fifo_create           = (decltype(pfn_zx_fifo_create))vdso_find(base, "zx_fifo_create", "_zx_fifo_create");
    pfn_zx_fifo_read             = (decltype(pfn_zx_fifo_read))vdso_find(base, "zx_fifo_read", "_zx_fifo_read");
    pfn_zx_fifo_write            = (decltype(pfn_zx_fifo_write))vdso_find(base, "zx_fifo_write", "_zx_fifo_write");
    pfn_zx_interrupt_create      = (decltype(pfn_zx_interrupt_create))vdso_find(base, "zx_interrupt_create", "_zx_interrupt_create");
    pfn_zx_interrupt_wait        = (decltype(pfn_zx_interrupt_wait))vdso_find(base, "zx_interrupt_wait", "_zx_interrupt_wait");
    pfn_zx_interrupt_bind        = (decltype(pfn_zx_interrupt_bind))vdso_find(base, "zx_interrupt_bind", "_zx_interrupt_bind");
    pfn_zx_interrupt_ack         = (decltype(pfn_zx_interrupt_ack))vdso_find(base, "zx_interrupt_ack", "_zx_interrupt_ack");
}

extern "C" zx_status_t zx_system_powerctl(zx_handle_t rsrc, uint32_t cmd, const zx_system_powerctl_arg_t* arg) {
    if (pfn_zx_system_powerctl) {
        return pfn_zx_system_powerctl(rsrc, cmd, arg);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

/* Exported ABI wrappers dispatching into kernel-registered vDSO */
extern "C" zx_status_t zx_channel_read(zx_handle_t handle, uint32_t options, void* bytes,
                                       zx_handle_t* handles, uint32_t num_bytes, uint32_t num_handles,
                                       uint32_t* actual_bytes, uint32_t* actual_handles) {
    if (pfn_zx_channel_read) {
        return pfn_zx_channel_read(handle, options, bytes, handles, num_bytes, num_handles, actual_bytes, actual_handles);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_channel_write(zx_handle_t handle, uint32_t options, const void* bytes,
                                        uint32_t num_bytes, const zx_handle_t* handles, uint32_t num_handles) {
    if (pfn_zx_channel_write) {
        return pfn_zx_channel_write(handle, options, bytes, num_bytes, handles, num_handles);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_channel_create(uint32_t options, zx_handle_t* out0, zx_handle_t* out1) {
    if (pfn_zx_channel_create) {
        return pfn_zx_channel_create(options, out0, out1);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_channel_call(zx_handle_t handle, uint32_t options, zx_time_t deadline,
                                       const zx_channel_call_args_t* args,
                                       uint32_t* actual_bytes, uint32_t* actual_handles) {
    if (pfn_zx_channel_call) {
        return pfn_zx_channel_call(handle, options, deadline, args, actual_bytes, actual_handles);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_handle_close(zx_handle_t handle) {
    if (pfn_zx_handle_close) {
        return pfn_zx_handle_close(handle);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_handle_duplicate(zx_handle_t handle, zx_rights_t rights, zx_handle_t* out) {
    if (pfn_zx_handle_duplicate) {
        return pfn_zx_handle_duplicate(handle, rights, out);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_socket_create(uint32_t options, zx_handle_t* out0, zx_handle_t* out1) {
    if (pfn_zx_socket_create) {
        return pfn_zx_socket_create(options, out0, out1);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_socket_write(zx_handle_t handle, uint32_t options, const void* buffer, size_t buffer_size, size_t* actual) {
    if (pfn_zx_socket_write) {
        return pfn_zx_socket_write(handle, options, buffer, buffer_size, actual);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_socket_read(zx_handle_t handle, uint32_t options, void* buffer, size_t buffer_size, size_t* actual) {
    if (pfn_zx_socket_read) {
        return pfn_zx_socket_read(handle, options, buffer, buffer_size, actual);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_debuglog_write(zx_handle_t handle, uint32_t options, const void* buffer, size_t buffer_size) {
    if (pfn_zx_debuglog_write) {
        return pfn_zx_debuglog_write(handle, options, buffer, buffer_size);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_create(uint64_t size, uint32_t options, zx_handle_t* out) {
    if (pfn_zx_vmo_create) {
        return pfn_zx_vmo_create(size, options, out);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_replace_as_executable(zx_handle_t handle, zx_handle_t vmex, zx_handle_t* out) {
    if (pfn_zx_vmo_replace_as_executable) {
        return pfn_zx_vmo_replace_as_executable(handle, vmex, out);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_get_size(zx_handle_t handle, uint64_t* size) {
    if (pfn_zx_vmo_get_size) {
        return pfn_zx_vmo_get_size(handle, size);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_set_size(zx_handle_t handle, uint64_t size) {
    if (pfn_zx_vmo_set_size) {
        return pfn_zx_vmo_set_size(handle, size);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_read(zx_handle_t handle, void* data, uint64_t offset, size_t len) {
    if (pfn_zx_vmo_read) {
        return pfn_zx_vmo_read(handle, data, offset, len);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_write(zx_handle_t handle, const void* data, uint64_t offset, size_t len) {
    if (pfn_zx_vmo_write) {
        return pfn_zx_vmo_write(handle, data, offset, len);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmar_map(zx_handle_t vmar, zx_vm_option_t options, uint64_t vmar_offset,
                                   zx_handle_t vmo, uint64_t vmo_offset, uint64_t len, zx_vaddr_t* ptr) {
    if (pfn_zx_vmar_map) {
        return pfn_zx_vmar_map(vmar, options, vmar_offset, vmo, vmo_offset, len, ptr);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmar_unmap(zx_handle_t vmar, zx_vaddr_t addr, uint64_t len) {
    if (pfn_zx_vmar_unmap) {
        return pfn_zx_vmar_unmap(vmar, addr, len);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmar_allocate(zx_handle_t parent_vmar, zx_vm_option_t options,
                                        uint64_t offset, uint64_t size,
                                        zx_handle_t* child_vmar, zx_vaddr_t* child_addr) {
    if (pfn_zx_vmar_allocate) {
        return pfn_zx_vmar_allocate(parent_vmar, options, offset, size, child_vmar, child_addr);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_process_create(zx_handle_t job, const char* name, size_t name_len,
                                         uint32_t options, zx_handle_t* proc_handle, zx_handle_t* vmar_handle) {
    if (pfn_zx_process_create) {
        return pfn_zx_process_create(job, name, name_len, options, proc_handle, vmar_handle);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_process_start(zx_handle_t handle, zx_handle_t thread,
                                        zx_vaddr_t entry, zx_vaddr_t stack,
                                        zx_handle_t arg1, uintptr_t arg2) {
    if (pfn_zx_process_start) {
        return pfn_zx_process_start(handle, thread, entry, stack, arg1, arg2);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" void zx_process_exit(int64_t retcode) {
    if (pfn_zx_process_exit) {
        pfn_zx_process_exit(retcode);
    }
    for (;;) {
        __builtin_trap();
    }
}

extern "C" zx_status_t zx_thread_create(zx_handle_t process, const char* name, size_t name_len,
                                        uint32_t options, zx_handle_t* out) {
    if (pfn_zx_thread_create) {
        return pfn_zx_thread_create(process, name, name_len, options, out);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_thread_start(zx_handle_t handle, zx_vaddr_t thread_entry,
                                       zx_vaddr_t stack, uintptr_t arg1, uintptr_t arg2) {
    if (pfn_zx_thread_start) {
        return pfn_zx_thread_start(handle, thread_entry, stack, arg1, arg2);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" void zx_thread_exit(void) {
    if (pfn_zx_thread_exit) {
        pfn_zx_thread_exit();
    }
    for (;;) {
        __builtin_trap();
    }
}

extern "C" zx_status_t zx_object_set_property(zx_handle_t handle, uint32_t property, const void* value, size_t size) {
    if (pfn_zx_object_set_property) {
        return pfn_zx_object_set_property(handle, property, value, size);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_nanosleep(zx_time_t deadline) {
    if (pfn_zx_nanosleep) {
        return pfn_zx_nanosleep(deadline);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_time_t zx_clock_get(zx_clock_t clock_id) {
    if (pfn_zx_clock_get) {
        return pfn_zx_clock_get(clock_id);
    }
    return 0;
}

extern "C" zx_time_t zx_clock_get_monotonic(void) {
    if (pfn_zx_clock_get_monotonic) {
        return pfn_zx_clock_get_monotonic();
    }
    if (pfn_zx_clock_get) {
        return pfn_zx_clock_get(ZX_CLOCK_MONOTONIC);
    }
    return 0;
}

extern "C" __attribute__((visibility("default"))) zx_time_t zx_deadline_after(zx_duration_t nanoseconds) {
    zx_time_t now = zx_clock_get_monotonic();
    return (nanoseconds > (ZX_TIME_INFINITE - now)) ? ZX_TIME_INFINITE : (now + nanoseconds);
}

extern "C" zx_status_t zx_futex_wait(const zx_futex_t* value_ptr, int current_value, zx_time_t deadline) {
    if (pfn_zx_futex_wait) {
        return pfn_zx_futex_wait(value_ptr, current_value, deadline);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_futex_wake(const zx_futex_t* value_ptr, uint32_t count) {
    if (pfn_zx_futex_wake) {
        return pfn_zx_futex_wake(value_ptr, count);
    }
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_create_physical(zx_handle_t rsrc, zx_paddr_t paddr, size_t size, zx_handle_t* out) {
    if (pfn_zx_vmo_create_physical) return pfn_zx_vmo_create_physical(rsrc, paddr, size, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_vmo_create_contiguous(zx_handle_t bti, size_t size, uint32_t alignment_log2, zx_handle_t* out) {
    if (pfn_zx_vmo_create_contiguous) return pfn_zx_vmo_create_contiguous(bti, size, alignment_log2, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_iommu_create(zx_handle_t rsrc, uint32_t type, const void* desc, size_t desc_len, zx_handle_t* out) {
    if (pfn_zx_iommu_create) return pfn_zx_iommu_create(rsrc, type, desc, desc_len, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_bti_create(zx_handle_t iommu, uint32_t options, uint64_t bti_id, zx_handle_t* out) {
    if (pfn_zx_bti_create) return pfn_zx_bti_create(iommu, options, bti_id, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_bti_pin(zx_handle_t bti, uint32_t options, zx_handle_t vmo, uint64_t offset, uint64_t size, zx_paddr_t* addrs, size_t addrs_count, zx_handle_t* pmt) {
    if (pfn_zx_bti_pin) return pfn_zx_bti_pin(bti, options, vmo, offset, size, addrs, addrs_count, pmt);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_pmt_unpin(zx_handle_t pmt) {
    if (pfn_zx_pmt_unpin) return pfn_zx_pmt_unpin(pmt);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" __attribute__((visibility("default"))) zx_status_t zx_object_wait_one(zx_handle_t handle, zx_signals_t signals, zx_time_t deadline, zx_signals_t* observed) {
    if (pfn_zx_object_wait_one) return pfn_zx_object_wait_one(handle, signals, deadline, observed);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_object_wait_many(zx_wait_item_t* items, size_t num_items, zx_time_t deadline) {
    if (pfn_zx_object_wait_many) return pfn_zx_object_wait_many(items, num_items, deadline);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_debug_read(zx_handle_t handle, char* buffer, size_t* buffer_size) {
    if (pfn_zx_debug_read) return pfn_zx_debug_read(handle, buffer, buffer_size);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_debug_write(const char* buffer, size_t buffer_size) {
    if (pfn_zx_debug_write) return pfn_zx_debug_write(buffer, buffer_size);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_object_get_info(zx_handle_t handle, uint32_t topic, void* buffer, size_t buffer_size, size_t* actual, size_t* avail) {
    if (pfn_zx_object_get_info) return pfn_zx_object_get_info(handle, topic, buffer, buffer_size, actual, avail);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_task_kill(zx_handle_t handle) {
    if (pfn_zx_task_kill) return pfn_zx_task_kill(handle);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_framebuffer_get_info(zx_handle_t resource, uint32_t* format, uint32_t* width, uint32_t* height, uint32_t* stride) {
    if (pfn_zx_framebuffer_get_info) return pfn_zx_framebuffer_get_info(resource, format, width, height, stride);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_framebuffer_set_range(zx_handle_t resource, zx_handle_t vmo, uint32_t len, uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
    if (pfn_zx_framebuffer_set_range) return pfn_zx_framebuffer_set_range(resource, vmo, len, format, width, height, stride);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_port_create(uint32_t options, zx_handle_t* out) {
    if (pfn_zx_port_create) return pfn_zx_port_create(options, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_port_queue(zx_handle_t handle, const zx_port_packet_t* packet) {
    if (pfn_zx_port_queue) return pfn_zx_port_queue(handle, packet);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_port_wait(zx_handle_t handle, zx_time_t deadline, zx_port_packet_t* packet) {
    if (pfn_zx_port_wait) return pfn_zx_port_wait(handle, deadline, packet);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_object_wait_async(zx_handle_t handle, zx_handle_t port, uint64_t key, zx_signals_t signals, uint32_t options) {
    if (pfn_zx_object_wait_async) return pfn_zx_object_wait_async(handle, port, key, signals, options);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_fifo_create(size_t elem_count, size_t elem_size, uint32_t options, zx_handle_t* out0, zx_handle_t* out1) {
    if (pfn_zx_fifo_create) return pfn_zx_fifo_create(elem_count, elem_size, options, out0, out1);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_fifo_read(zx_handle_t handle, size_t elem_size, void* data, size_t count, size_t* actual_count) {
    if (pfn_zx_fifo_read) return pfn_zx_fifo_read(handle, elem_size, data, count, actual_count);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_fifo_write(zx_handle_t handle, size_t elem_size, const void* data, size_t count, size_t* actual_count) {
    if (pfn_zx_fifo_write) return pfn_zx_fifo_write(handle, elem_size, data, count, actual_count);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_interrupt_create(zx_handle_t src_obj, uint32_t src_num, uint32_t options, zx_handle_t* out) {
    if (pfn_zx_interrupt_create) return pfn_zx_interrupt_create(src_obj, src_num, options, out);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_interrupt_wait(zx_handle_t handle, zx_time_t* out_timestamp) {
    if (pfn_zx_interrupt_wait) return pfn_zx_interrupt_wait(handle, out_timestamp);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_interrupt_bind(zx_handle_t handle, zx_handle_t port, uint64_t key, uint32_t options) {
    if (pfn_zx_interrupt_bind) return pfn_zx_interrupt_bind(handle, port, key, options);
    return ZX_ERR_NOT_SUPPORTED;
}

extern "C" zx_status_t zx_interrupt_ack(zx_handle_t handle) {
    if (pfn_zx_interrupt_ack) return pfn_zx_interrupt_ack(handle);
    return ZX_ERR_NOT_SUPPORTED;
}



/* ==============================================================================
 * mlibc Sysdeps Implementation
 * ============================================================================== */

namespace mlibc {

void sys_libc_log(const char *message) {
    size_t len = 0;
    while (message[len]) {
        len++;
    }
    ssize_t written = 0;
    sys_write(2, message, len, &written);
    sys_write(2, "\n", 1, &written);
}

[[noreturn]] void sys_libc_panic() {
    sys_libc_log("irisOS mlibc: unrecoverable panic!");
    sys_exit(1);
}

[[noreturn]] void sys_exit(int status) {
    zx_process_exit((int64_t)status);
    __builtin_unreachable();
}

int sys_tcb_set(void *pointer) {
#if defined(__x86_64__)
    zx_status_t status = zx_object_set_property(zx_thread_self(),
                                                ZX_PROP_REGISTER_FS,
                                                &pointer, sizeof(uintptr_t));
    if (status != ZX_OK) {
        return -1;
    }
    return 0;
#elif defined(__aarch64__)
    uintptr_t thread_data = reinterpret_cast<uintptr_t>(pointer) + sizeof(Tcb) - 0x10;
    asm volatile ("msr tpidr_el0, %0" :: "r"(thread_data) : "memory");
    return 0;
#else
    #error "Unsupported architecture for sys_tcb_set"
#endif
}

int sys_anon_allocate(size_t size, void **pointer) {
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    zx_status_t status = zx_vmo_create((uint64_t)size, 0, &vmo);
    if (status != ZX_OK) {
        return ENOMEM;
    }

    zx_vaddr_t vaddr = 0;
    status = zx_vmar_map(zx_vmar_root_self(),
                         ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                         0, vmo, 0, (uint64_t)size, &vaddr);
    zx_handle_close(vmo);
    if (status != ZX_OK) {
        return ENOMEM;
    }

    *pointer = reinterpret_cast<void*>(vaddr);
    return 0;
}

int sys_anon_free(void *pointer, size_t size) {
    if (!pointer || size == 0) {
        return EINVAL;
    }
    zx_status_t status = zx_vmar_unmap(zx_vmar_root_self(),
                                       reinterpret_cast<zx_vaddr_t>(pointer),
                                       (uint64_t)size);
    if (status != ZX_OK) {
        return EINVAL;
    }
    return 0;
}

int sys_vm_map(void *hint, size_t size, int prot, int flags,
               int fd, off_t offset, void **window) {
    if (size == 0 || !window) return EINVAL;

    zx_vm_option_t zx_options = 0;
    if (prot & PROT_READ)  zx_options |= ZX_VM_PERM_READ;
    if (prot & PROT_WRITE) zx_options |= ZX_VM_PERM_WRITE;
    if (prot & PROT_EXEC)  zx_options |= ZX_VM_PERM_EXECUTE;
    if (flags & MAP_FIXED) zx_options |= ZX_VM_SPECIFIC;

    if (fd >= 0 && !(flags & MAP_ANONYMOUS)) {
        iris_fd_entry_t* fe = iris_fd_get(fd);
        if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
        if (fe->type == IRIS_FD_SHM && fe->handle != ZX_HANDLE_INVALID) {
            zx_vaddr_t vaddr = reinterpret_cast<zx_vaddr_t>(hint);
            zx_status_t st = zx_vmar_map(zx_vmar_root_self(), zx_options,
                                         (flags & MAP_FIXED) ? vaddr : 0,
                                         fe->handle, static_cast<uint64_t>(offset),
                                         static_cast<uint64_t>(size), &vaddr);
            if (st != ZX_OK) return ENOMEM;
            *window = reinterpret_cast<void*>(vaddr);
            return 0;
        }
    }

    zx_handle_t vmo = ZX_HANDLE_INVALID;
    zx_status_t status = zx_vmo_create((uint64_t)size, 0, &vmo);
    if (status != ZX_OK) {
        return ENOMEM;
    }

    zx_vaddr_t vaddr = reinterpret_cast<zx_vaddr_t>(hint);
    status = zx_vmar_map(zx_vmar_root_self(), zx_options,
                         (flags & MAP_FIXED) ? vaddr : 0,
                         vmo, 0, (uint64_t)size, &vaddr);
    zx_handle_close(vmo);
    if (status != ZX_OK) {
        return ENOMEM;
    }

    *window = reinterpret_cast<void*>(vaddr);
    return 0;
}

int sys_vm_unmap(void *pointer, size_t size) {
    return sys_anon_free(pointer, size);
}

int sys_futex_wait(int *pointer, int expected, const struct timespec *time) {
    zx_time_t deadline = ZX_TIME_INFINITE;
    if (time) {
        zx_duration_t dur = (zx_duration_t)time->tv_sec * 1000000000ull + time->tv_nsec;
        deadline = zx_deadline_after(dur);
    }

    zx_status_t status = zx_futex_wait(reinterpret_cast<const zx_futex_t*>(pointer),
                                       expected, deadline);
    if (status == ZX_OK) {
        return 0;
    } else if (status == ZX_ERR_BAD_STATE) {
        return EAGAIN;
    } else if (status == ZX_ERR_TIMED_OUT) {
        return ETIMEDOUT;
    }
    return EINVAL;
}

int sys_futex_wake(int *pointer) {
    zx_status_t status = zx_futex_wake(reinterpret_cast<const zx_futex_t*>(pointer), UINT32_MAX);
    return (status == ZX_OK) ? 0 : -1;
}

int sys_futex_tid() {
    auto* tcb = mlibc::get_current_tcb();
    if (tcb && tcb->tid != 0) {
        return tcb->tid;
    }
    return 1;
}

[[noreturn]] void sys_thread_exit() {
    zx_thread_exit();
    __builtin_unreachable();
}

struct iris_pthread_bootstrap {
    void*       entry;
    void*       user_arg;
    void*       tcb;
    zx_handle_t thread_handle;
};

static int g_iris_next_tid = 2;

static void __iris_pthread_entry(uintptr_t arg1, uintptr_t arg2) {
    (void)arg2;
    auto* boot = reinterpret_cast<iris_pthread_bootstrap*>(arg1);
    void*       entry    = boot->entry;
    void*       user_arg = boot->user_arg;
    void*       tcb_ptr  = boot->tcb;
    zx_handle_t th       = boot->thread_handle;

#if defined(__x86_64__)
    zx_object_set_property(th, ZX_PROP_REGISTER_FS, &tcb_ptr, sizeof(uintptr_t));
#elif defined(__aarch64__)
    uintptr_t tp = reinterpret_cast<uintptr_t>(tcb_ptr) + sizeof(Tcb) - 0x10;
    asm volatile("msr tpidr_el0, %0" :: "r"(tp) : "memory");
#endif
    if (th != ZX_HANDLE_INVALID) {
        zx_handle_close(th);
    }

    auto* tcb = reinterpret_cast<Tcb*>(tcb_ptr);
    while (!__atomic_load_n(&tcb->tid, __ATOMIC_RELAXED)) {
        mlibc::sys_futex_wait(&tcb->tid, 0, nullptr);
    }

    tcb->invokeThreadFunc(entry, user_arg);

    __atomic_store_n(&tcb->didExit, 1, __ATOMIC_RELEASE);
    mlibc::sys_futex_wake(&tcb->didExit);
    mlibc::sys_thread_exit();
}

int sys_prepare_stack(void **stack, void *entry, void *user_arg, void *tcb,
                      size_t *stack_size, size_t *guard_size, void **stack_base) {
    if (!stack || !stack_size || !guard_size || !stack_base) {
        return EINVAL;
    }
    if (*stack_size == 0) {
        *stack_size = 0x200000; /* 2 MB demand-paged VMO stack */
    }
    *stack_size = (*stack_size + 4095u) & ~4095u;
    *guard_size = 0;

    void* base = *stack;
    if (!base) {
        int err = sys_anon_allocate(*stack_size, &base);
        if (err != 0 || !base) {
            return EAGAIN;
        }
    }

    *stack_base = base;
    uintptr_t top = (reinterpret_cast<uintptr_t>(base) + *stack_size) & ~15ULL;
    top -= ((sizeof(iris_pthread_bootstrap) + 15u) & ~15u);

    auto* boot = reinterpret_cast<iris_pthread_bootstrap*>(top);
    boot->entry         = entry;
    boot->user_arg      = user_arg;
    boot->tcb           = tcb;
    boot->thread_handle = ZX_HANDLE_INVALID;

    *stack = reinterpret_cast<void*>(top);
    return 0;
}

int sys_clone(void *tcb, pid_t *pid_out, void *stack) {
    if (!tcb || !pid_out || !stack) {
        return EINVAL;
    }
    auto* boot = reinterpret_cast<iris_pthread_bootstrap*>(stack);
    boot->tcb = tcb;

    zx_handle_t th = ZX_HANDLE_INVALID;
    zx_status_t st = zx_thread_create(zx_process_self(), "pthread", 7, 0, &th);
    if (st != ZX_OK || th == ZX_HANDLE_INVALID) {
        return EAGAIN;
    }
    boot->thread_handle = th;

    /* Reserve 16 bytes below bootstrap struct for clean ABI stack alignment */
    zx_vaddr_t sp = (reinterpret_cast<uintptr_t>(stack) - 16u) & ~15ULL;
    st = zx_thread_start(th, reinterpret_cast<zx_vaddr_t>(&__iris_pthread_entry),
                         sp, reinterpret_cast<uintptr_t>(boot), 0);
    if (st != ZX_OK) {
        zx_handle_close(th);
        return EAGAIN;
    }

    *pid_out = __atomic_fetch_add(&g_iris_next_tid, 1, __ATOMIC_RELAXED);
    return 0;
}

static int vfs_status_to_errno(int32_t st) {
    switch (st) {
        case ZX_OK:                  return 0;
        case IRIS_ERR_READ_ONLY:     return EROFS;
        case ZX_ERR_NOT_FOUND:       return ENOENT;
        case ZX_ERR_ACCESS_DENIED:   return EACCES;
        case ZX_ERR_ALREADY_EXISTS:  return EEXIST;
        case ZX_ERR_NOT_DIR:         return ENOTDIR;
        case ZX_ERR_NOT_FILE:        return EISDIR;
        case ZX_ERR_NO_SPACE:        return ENOSPC;
        case ZX_ERR_NO_RESOURCES:    return EMFILE;
        case ZX_ERR_NO_MEMORY:       return ENOMEM;
        case ZX_ERR_INVALID_ARGS:    return EINVAL;
        case ZX_ERR_BAD_HANDLE:      return EBADF;
        case ZX_ERR_NOT_SUPPORTED:   return ENOSYS;
        default:                     return EIO;
    }
}

static uint32_t g_sysdep_txid = 10000u;

static constexpr uint32_t IRIS_SYSDEP_STACK_LIMIT = 2048u;

static zx_status_t sysdep_temp_vmo_map(uint32_t size, zx_handle_t* out_vmo, zx_vaddr_t* out_vaddr) {
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    zx_status_t st = zx_vmo_create(size, 0, &vmo);
    if (st != ZX_OK) return st;
    zx_vaddr_t va = 0;
    st = zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, vmo, 0, size, &va);
    if (st != ZX_OK) {
        zx_handle_close(vmo);
        return st;
    }
    *out_vmo = vmo;
    *out_vaddr = va;
    return ZX_OK;
}

static void sysdep_temp_vmo_unmap(zx_handle_t vmo, zx_vaddr_t va, uint32_t size) {
    if (va != 0) zx_vmar_unmap(zx_vmar_root_self(), va, size);
    if (vmo != ZX_HANDLE_INVALID) zx_handle_close(vmo);
}

static int iris_sysdep_ipc_call(zx_handle_t ch, uint32_t protocol, uint32_t opcode,
                                const void* req_prefix, uint32_t req_prefix_len,
                                const void* req_data, uint32_t req_data_len,
                                void* rep_buf, uint32_t rep_max,
                                uint32_t* out_rep_payload_len,
                                zx_handle_t* out_handle,
                                int32_t* out_zx_status) {
    if (ch == ZX_HANDLE_INVALID) {
        return (protocol == IRIS_PROTO_FS) ? ENOENT : EBADF;
    }

    uint32_t req_len = req_prefix_len + req_data_len;
    if (req_len < req_prefix_len || req_len > IRIS_IPC_MAX_PAYLOAD) {
        return EINVAL;
    }
    uint32_t wr_size = static_cast<uint32_t>(sizeof(iris_msg_hdr_t)) + req_len;
    uint32_t txid = __atomic_add_fetch(&g_sysdep_txid, 1u, __ATOMIC_RELAXED);

    uint8_t wr_stack[IRIS_SYSDEP_STACK_LIMIT] __attribute__((aligned(8)));
    zx_handle_t wr_vmo = ZX_HANDLE_INVALID;
    zx_vaddr_t wr_va = 0;
    uint8_t* wr_ptr = wr_stack;

    if (wr_size > sizeof(wr_stack)) {
        if (sysdep_temp_vmo_map(wr_size, &wr_vmo, &wr_va) != ZX_OK) {
            return ENOMEM;
        }
        wr_ptr = reinterpret_cast<uint8_t*>(wr_va);
    }

    iris_msg_hdr_t* hdr = reinterpret_cast<iris_msg_hdr_t*>(wr_ptr);
    iris_msg_hdr_init(hdr, protocol, opcode, txid, req_len);
    uint8_t* dst = wr_ptr + sizeof(iris_msg_hdr_t);
    if (req_prefix_len > 0 && req_prefix != nullptr) {
        memcpy(dst, req_prefix, req_prefix_len);
        dst += req_prefix_len;
    }
    if (req_data_len > 0 && req_data != nullptr) {
        memcpy(dst, req_data, req_data_len);
    }

    zx_status_t st = zx_channel_write(ch, 0, wr_ptr, wr_size, nullptr, 0);
    if (wr_vmo != ZX_HANDLE_INVALID) {
        sysdep_temp_vmo_unmap(wr_vmo, wr_va, wr_size);
    }
    if (st != ZX_OK) {
        return EIO;
    }

    zx_signals_t obs = 0;
    st = zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, ZX_TIME_INFINITE, &obs);
    if (st != ZX_OK || ((obs & ZX_CHANNEL_PEER_CLOSED) && !(obs & ZX_CHANNEL_READABLE))) {
        return EIO;
    }

    uint32_t rd_size = static_cast<uint32_t>(sizeof(iris_msg_hdr_t)) + rep_max;
    if (rd_size < sizeof(iris_msg_hdr_t) || rd_size > IRIS_IPC_MAX_MSG_BYTES) {
        rd_size = IRIS_IPC_MAX_MSG_BYTES;
    }

    uint8_t rd_stack[IRIS_SYSDEP_STACK_LIMIT] __attribute__((aligned(8)));
    zx_handle_t rd_vmo = ZX_HANDLE_INVALID;
    zx_vaddr_t rd_va = 0;
    uint8_t* rd_ptr = rd_stack;

    if (rd_size > sizeof(rd_stack)) {
        if (sysdep_temp_vmo_map(rd_size, &rd_vmo, &rd_va) != ZX_OK) {
            return ENOMEM;
        }
        rd_ptr = reinterpret_cast<uint8_t*>(rd_va);
    }

    zx_handle_t rx_hnd = ZX_HANDLE_INVALID;
    uint32_t act_bytes = 0, act_handles = 0;
    st = zx_channel_read(ch, 0, rd_ptr, out_handle ? &rx_hnd : nullptr,
                         rd_size, out_handle ? 1u : 0u, &act_bytes, &act_handles);
    if (st != ZX_OK || act_bytes < sizeof(iris_msg_hdr_t)) {
        if (rx_hnd != ZX_HANDLE_INVALID) zx_handle_close(rx_hnd);
        if (rd_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rd_vmo, rd_va, rd_size);
        return EIO;
    }

    const iris_msg_hdr_t* rep_hdr = reinterpret_cast<const iris_msg_hdr_t*>(rd_ptr);
    if (!iris_msg_hdr_is_valid(rep_hdr, protocol) || rep_hdr->opcode != opcode || rep_hdr->txid != txid) {
        if (rx_hnd != ZX_HANDLE_INVALID) zx_handle_close(rx_hnd);
        if (rd_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rd_vmo, rd_va, rd_size);
        return EIO;
    }

    if (out_zx_status) {
        *out_zx_status = rep_hdr->status;
    }
    if (rep_hdr->status != ZX_OK) {
        int32_t status_code = rep_hdr->status;
        if (rx_hnd != ZX_HANDLE_INVALID) zx_handle_close(rx_hnd);
        if (rd_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rd_vmo, rd_va, rd_size);
        if (protocol == IRIS_PROTO_FS) {
            return vfs_status_to_errno(status_code);
        }
        return (status_code < 0) ? -status_code : EIO;
    }

    uint32_t plen = rep_hdr->payload_len;
    if (plen > act_bytes - static_cast<uint32_t>(sizeof(iris_msg_hdr_t))) {
        plen = act_bytes - static_cast<uint32_t>(sizeof(iris_msg_hdr_t));
    }
    if (rep_buf != nullptr && rep_max > 0) {
        uint32_t copy_len = (plen < rep_max) ? plen : rep_max;
        memcpy(rep_buf, rd_ptr + sizeof(iris_msg_hdr_t), copy_len);
    }
    if (out_rep_payload_len != nullptr) {
        *out_rep_payload_len = plen;
    }
    if (out_handle != nullptr) {
        *out_handle = (act_handles >= 1) ? rx_hnd : ZX_HANDLE_INVALID;
    }
    if (rd_vmo != ZX_HANDLE_INVALID) {
        sysdep_temp_vmo_unmap(rd_vmo, rd_va, rd_size);
    }
    return 0;
}

static int vfs_ipc_call(zx_handle_t fs_ch, uint32_t opcode,
                        const void* req_payload, uint32_t req_len,
                        void* rep_buf, uint32_t rep_max,
                        uint32_t* out_rep_payload_len) {
    return iris_sysdep_ipc_call(fs_ch, IRIS_PROTO_FS, opcode,
                                req_payload, req_len, nullptr, 0,
                                rep_buf, rep_max, out_rep_payload_len,
                                nullptr, nullptr);
}

static int pty_ipc_call(zx_handle_t pty_ch, uint32_t opcode,
                        const void* req_payload, uint32_t req_len,
                        void* rep_buf, uint32_t rep_max,
                        uint32_t* out_rep_payload_len) {
    return iris_sysdep_ipc_call(pty_ch, IRIS_PROTO_PTY, opcode,
                                req_payload, req_len, nullptr, 0,
                                rep_buf, rep_max, out_rep_payload_len,
                                nullptr, nullptr);
}

static zx_handle_t iris_pty_create_client_channel(zx_handle_t pty_ch) {
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    uint8_t dummy[64];
    if (iris_sysdep_ipc_call(pty_ch, IRIS_PROTO_PTY, IRIS_PTY_OP_OPEN_CLIENT,
                             nullptr, 0, nullptr, 0,
                             dummy, sizeof(dummy), nullptr, &child_ch, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return child_ch;
}

static zx_handle_t iris_fshost_create_client_channel(zx_handle_t fs_ch) {
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    uint8_t dummy[64];
    if (iris_sysdep_ipc_call(fs_ch, IRIS_PROTO_FS, IRIS_FS_OP_OPEN_CLIENT,
                             nullptr, 0, nullptr, 0,
                             dummy, sizeof(dummy), nullptr, &child_ch, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return child_ch;
}

static zx_handle_t iris_fshost_get_exec_vmo(zx_handle_t fs_ch, const char* path) {
    if (fs_ch == ZX_HANDLE_INVALID || !path) return ZX_HANDLE_INVALID;

    iris_fs_get_exec_vmo_req_t req;
    memset(&req, 0, sizeof(req));
    size_t plen = strlen(path);
    if (plen >= sizeof(req.path)) plen = sizeof(req.path) - 1;
    memcpy(req.path, path, plen);

    iris_fs_get_exec_vmo_resp_t resp;
    zx_handle_t exec_vmo = ZX_HANDLE_INVALID;
    if (iris_sysdep_ipc_call(fs_ch, IRIS_PROTO_FS, IRIS_FS_OP_GET_EXEC_VMO,
                             &req, sizeof(req), nullptr, 0,
                             &resp, sizeof(resp), nullptr, &exec_vmo, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return exec_vmo;
}

static zx_handle_t iris_compositor_create_client_channel(zx_handle_t comp_ch) {
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    uint8_t dummy[64];
    if (iris_sysdep_ipc_call(comp_ch, IRIS_PROTO_COMPOSITOR, IRIS_COMPOSITOR_OP_OPEN_CLIENT,
                             nullptr, 0, nullptr, 0,
                             dummy, sizeof(dummy), nullptr, &child_ch, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return child_ch;
}

static zx_handle_t iris_net_create_client_channel(zx_handle_t net_ch) {
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    uint8_t dummy[64];
    if (iris_sysdep_ipc_call(net_ch, IRIS_PROTO_NET, IRIS_NET_OP_OPEN_CLIENT,
                             nullptr, 0, nullptr, 0,
                             dummy, sizeof(dummy), nullptr, &child_ch, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return child_ch;
}

/* Ask iris_init for a new system-control client channel (channels can't be duplicated). */
static zx_handle_t iris_sys_create_client_channel(zx_handle_t sys_ch) {
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    uint8_t dummy[64];
    if (iris_sysdep_ipc_call(sys_ch, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_OPEN_CLIENT,
                             nullptr, 0, nullptr, 0,
                             dummy, sizeof(dummy), nullptr, &child_ch, nullptr) != 0) {
        return ZX_HANDLE_INVALID;
    }
    return child_ch;
}

static void raw_debug_write(const char* buf, size_t count) {
    while (count > 0) {
        size_t n = (count > 256) ? 256 : count;
        zx_debug_write(buf, n);
        buf += n;
        count -= n;
    }
}

int sys_write(int fd, const void *buf, size_t count, ssize_t *bytes_written) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }

    if (entry->type == IRIS_FD_PTY) {
        if (count == 0) {
            *bytes_written = 0;
            return 0;
        }
        uint32_t max_chunk = IRIS_IPC_MAX_PAYLOAD - static_cast<uint32_t>(sizeof(iris_pty_write_req_t));
        uint32_t chunk = (count > max_chunk) ? max_chunk : static_cast<uint32_t>(count);

        iris_pty_write_req_t req = { chunk };
        iris_pty_write_resp_t resp = {};
        int err = iris_sysdep_ipc_call(entry->handle, IRIS_PROTO_PTY, IRIS_PTY_OP_WRITE,
                                       &req, static_cast<uint32_t>(sizeof(req)),
                                       buf, chunk,
                                       &resp, sizeof(resp), nullptr,
                                       nullptr, nullptr);
        if (err != 0) {
            raw_debug_write(reinterpret_cast<const char*>(buf), count);
            *bytes_written = static_cast<ssize_t>(count);
            return 0;
        }
        *bytes_written = static_cast<ssize_t>(resp.bytes_written);
        return 0;
    }

    if (entry->type == IRIS_FD_DEBUGLOG) {
        raw_debug_write(reinterpret_cast<const char*>(buf), count);
        *bytes_written = (ssize_t)count;
        return 0;
    }

    if (entry->type == IRIS_FD_UNIX_SOCK) {
        if (entry->handle == ZX_HANDLE_INVALID || entry->vfs_handle != 2u) return ENOTCONN;
        if (count == 0) { *bytes_written = 0; return 0; }
        uint32_t chunk = (count > 65536u) ? 65536u : static_cast<uint32_t>(count);
        zx_status_t st = zx_channel_write(entry->handle, 0, buf, chunk, nullptr, 0);
        if (st == ZX_ERR_PEER_CLOSED) return EPIPE;
        if (st != ZX_OK) return EIO;
        *bytes_written = static_cast<ssize_t>(chunk);
        return 0;
    }

    if (entry->type == IRIS_FD_SHM) {
        if (entry->handle == ZX_HANDLE_INVALID) return EBADF;
        if (count == 0) { *bytes_written = 0; return 0; }
        uint64_t end_off = static_cast<uint64_t>(entry->offset) + count;
        if (end_off > entry->shm_size) {
            if (zx_vmo_set_size(entry->handle, end_off) != ZX_OK) return ENOMEM;
            entry->shm_size = end_off;
        }
        if (zx_vmo_write(entry->handle, buf, static_cast<uint64_t>(entry->offset), count) != ZX_OK) {
            return EIO;
        }
        entry->offset += static_cast<off_t>(count);
        *bytes_written = static_cast<ssize_t>(count);
        return 0;
    }

    if (entry->type == IRIS_FD_VFS) {
        if (count == 0) {
            *bytes_written = 0;
            return 0;
        }
        uint32_t max_chunk = IRIS_IPC_MAX_PAYLOAD - static_cast<uint32_t>(sizeof(iris_fs_write_req_t));
        uint32_t chunk = (count > max_chunk) ? max_chunk : static_cast<uint32_t>(count);

        iris_fs_write_req_t req = {};
        req.vfs_handle = entry->vfs_handle;
        req.count      = chunk;

        iris_fs_write_resp_t resp = {};
        int err = iris_sysdep_ipc_call(entry->handle, IRIS_PROTO_FS, IRIS_FS_OP_WRITE,
                                       &req, static_cast<uint32_t>(sizeof(req)),
                                       buf, chunk,
                                       &resp, sizeof(resp), nullptr,
                                       nullptr, nullptr);
        if (err != 0) {
            return err;
        }
        entry->offset += static_cast<off_t>(resp.bytes_written);
        *bytes_written = static_cast<ssize_t>(resp.bytes_written);
        return 0;
    }

    if (entry->type == IRIS_FD_NET_SOCKET) {
        if (count == 0) {
            *bytes_written = 0;
            return 0;
        }
        uint32_t chunk = (count > 16384u) ? 16384u : static_cast<uint32_t>(count);
        iris_net_send_req_t req = {};
        req.sock_id = entry->vfs_handle;
        req.len     = chunk;
        iris_net_send_resp_t resp = {};
        int err = iris_sysdep_ipc_call(entry->handle, IRIS_PROTO_NET, IRIS_NET_OP_SEND,
                                       &req, static_cast<uint32_t>(sizeof(req)),
                                       buf, chunk,
                                       &resp, sizeof(resp), nullptr, nullptr, nullptr);
        if (err != 0) return err;
        *bytes_written = static_cast<ssize_t>(resp.bytes_sent);
        return 0;
    }

    if (entry->type == IRIS_FD_SOCKET) {
        if (entry->handle != ZX_HANDLE_INVALID) {
            size_t actual = 0;
            zx_status_t st = zx_socket_write(entry->handle, 0, buf, count, &actual);
            if (st == ZX_OK) {
                *bytes_written = static_cast<ssize_t>(actual);
                return 0;
            } else if (st == ZX_ERR_PEER_CLOSED) {
                return EPIPE;
            } else if (st == ZX_ERR_SHOULD_WAIT) {
                zx_signals_t observed = 0;
                zx_status_t wst = zx_object_wait_one(entry->handle,
                                                     ZX_SOCKET_WRITABLE | ZX_SOCKET_PEER_CLOSED,
                                                     ZX_TIME_INFINITE, &observed);
                if (wst == ZX_OK) {
                    st = zx_socket_write(entry->handle, 0, buf, count, &actual);
                    if (st == ZX_OK) {
                        *bytes_written = static_cast<ssize_t>(actual);
                        return 0;
                    }
                }
                return (st == ZX_ERR_PEER_CLOSED) ? EPIPE : EIO;
            }
            return EIO;
        }
        return EBADF;
    }

    if (entry->type == IRIS_FD_CHANNEL) {
        if (entry->handle != ZX_HANDLE_INVALID) {
            zx_status_t st = zx_channel_write(entry->handle, 0, buf, (uint32_t)count, nullptr, 0);
            if (st != ZX_OK) {
                raw_debug_write(reinterpret_cast<const char*>(buf), count);
            }
        }
        *bytes_written = (ssize_t)count;
        return 0;
    }

    return EBADF;
}

int sys_read(int fd, void *buf, size_t count, ssize_t *bytes_read) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type == IRIS_FD_DEBUGLOG) {
        *bytes_read = 0;
        return 0;
    }
    if (entry->type == IRIS_FD_UNIX_SOCK) {
        if (entry->handle == ZX_HANDLE_INVALID || entry->vfs_handle != 2u) return ENOTCONN;
        if (count == 0) { *bytes_read = 0; return 0; }
        if (!(entry->flags & O_NONBLOCK)) {
            zx_signals_t obs = 0;
            zx_status_t wst = zx_object_wait_one(entry->handle,
                                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                                 ZX_TIME_INFINITE, &obs);
            if (wst != ZX_OK) return EIO;
            if ((obs & ZX_CHANNEL_PEER_CLOSED) && !(obs & ZX_CHANNEL_READABLE)) {
                *bytes_read = 0;
                return 0;
            }
        }
        uint32_t ab = 0, ah = 0;
        zx_handle_t drop_h[8];
        uint32_t req_len = (count > 65536u) ? 65536u : static_cast<uint32_t>(count);
        zx_status_t st = zx_channel_read(entry->handle, 0, buf, drop_h, req_len, 8, &ab, &ah);
        for (uint32_t i = 0; i < ah && i < 8u; ++i) {
            if (drop_h[i] != ZX_HANDLE_INVALID) zx_handle_close(drop_h[i]);
        }
        if (st == ZX_ERR_SHOULD_WAIT) return EAGAIN;
        if (st == ZX_ERR_PEER_CLOSED) { *bytes_read = 0; return 0; }
        if (st != ZX_OK) return EIO;
        *bytes_read = static_cast<ssize_t>(ab);
        return 0;
    }
    if (entry->type == IRIS_FD_SHM) {
        if (entry->handle == ZX_HANDLE_INVALID) return EBADF;
        if (static_cast<uint64_t>(entry->offset) >= entry->shm_size || count == 0) {
            *bytes_read = 0;
            return 0;
        }
        uint64_t avail = entry->shm_size - static_cast<uint64_t>(entry->offset);
        size_t to_read = (count > avail) ? static_cast<size_t>(avail) : count;
        if (zx_vmo_read(entry->handle, buf, static_cast<uint64_t>(entry->offset), to_read) != ZX_OK) {
            return EIO;
        }
        entry->offset += static_cast<off_t>(to_read);
        *bytes_read = static_cast<ssize_t>(to_read);
        return 0;
    }
    if (entry->type == IRIS_FD_PTY) {
        if (count == 0) {
            *bytes_read = 0;
            return 0;
        }
        uint32_t chunk = (count > IRIS_IPC_MAX_PAYLOAD - sizeof(iris_pty_read_resp_t))
                         ? (IRIS_IPC_MAX_PAYLOAD - static_cast<uint32_t>(sizeof(iris_pty_read_resp_t)))
                         : static_cast<uint32_t>(count);
        iris_pty_read_req_t req = { chunk };

        uint32_t rep_max = static_cast<uint32_t>(sizeof(iris_pty_read_resp_t)) + chunk;
        uint8_t rep_stack[IRIS_SYSDEP_STACK_LIMIT] __attribute__((aligned(8)));
        zx_handle_t rep_vmo = ZX_HANDLE_INVALID;
        zx_vaddr_t rep_va = 0;
        uint8_t* rep_buf = rep_stack;
        if (rep_max > sizeof(rep_stack)) {
            if (sysdep_temp_vmo_map(rep_max, &rep_vmo, &rep_va) != ZX_OK) {
                return ENOMEM;
            }
            rep_buf = reinterpret_cast<uint8_t*>(rep_va);
        }

        uint32_t act_payload = 0;
        int err = pty_ipc_call(entry->handle, IRIS_PTY_OP_READ,
                               &req, sizeof(req),
                               rep_buf, rep_max, &act_payload);
        if (err != 0) {
            if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
            return err;
        }
        if (act_payload >= sizeof(iris_pty_read_resp_t)) {
            const iris_pty_read_resp_t* resp = reinterpret_cast<const iris_pty_read_resp_t*>(rep_buf);
            uint32_t nbytes = resp->bytes_read;
            if (nbytes > 0 && act_payload >= sizeof(iris_pty_read_resp_t) + nbytes) {
                uint32_t to_copy = (nbytes < chunk) ? nbytes : chunk;
                memcpy(buf, rep_buf + sizeof(iris_pty_read_resp_t), to_copy);
                *bytes_read = static_cast<ssize_t>(to_copy);
                if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
                return 0;
            } else if (nbytes == 0) {
                /* EOF (Ctrl+D) */
                *bytes_read = 0;
                if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
                return 0;
            }
        }
        if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
        *bytes_read = 0;
        return 0;
    }
    if (entry->type == IRIS_FD_VFS) {
        if (count == 0) {
            *bytes_read = 0;
            return 0;
        }
        uint32_t chunk = (count > IRIS_IPC_MAX_PAYLOAD) ? IRIS_IPC_MAX_PAYLOAD : static_cast<uint32_t>(count);
        iris_fs_read_req_t req = {};
        req.vfs_handle = entry->vfs_handle;
        req.count      = chunk;

        uint32_t act_read = 0;
        int err = vfs_ipc_call(entry->handle, IRIS_FS_OP_READ,
                               &req, sizeof(req),
                               buf, chunk, &act_read);
        if (err != 0) {
            return err;
        }
        entry->offset += static_cast<off_t>(act_read);
        *bytes_read = static_cast<ssize_t>(act_read);
        return 0;
    }
    if (entry->type == IRIS_FD_NET_SOCKET) {
        if (count == 0) {
            *bytes_read = 0;
            return 0;
        }
        uint32_t chunk = (count > 16384u) ? 16384u : static_cast<uint32_t>(count);
        iris_net_recv_req_t req = { entry->vfs_handle, chunk, 0 };
        uint32_t rep_max = static_cast<uint32_t>(sizeof(iris_net_recv_resp_t)) + chunk;
        uint8_t rep_stack[IRIS_SYSDEP_STACK_LIMIT] __attribute__((aligned(8)));
        zx_handle_t rep_vmo = ZX_HANDLE_INVALID;
        zx_vaddr_t rep_va = 0;
        uint8_t* rep_buf = rep_stack;
        if (rep_max > sizeof(rep_stack)) {
            if (sysdep_temp_vmo_map(rep_max, &rep_vmo, &rep_va) != ZX_OK) return ENOMEM;
            rep_buf = reinterpret_cast<uint8_t*>(rep_va);
        }
        uint32_t act = 0;
        int err = iris_sysdep_ipc_call(entry->handle, IRIS_PROTO_NET, IRIS_NET_OP_RECV,
                                       &req, sizeof(req), nullptr, 0,
                                       rep_buf, rep_max, &act, nullptr, nullptr);
        if (err != 0) {
            if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
            return err;
        }
        ssize_t got = 0;
        if (act >= sizeof(iris_net_recv_resp_t)) {
            const iris_net_recv_resp_t* resp = reinterpret_cast<const iris_net_recv_resp_t*>(rep_buf);
            uint32_t n = resp->bytes_read;
            if (n > chunk) n = chunk;
            if (n > 0 && act >= sizeof(iris_net_recv_resp_t) + n) {
                memcpy(buf, rep_buf + sizeof(iris_net_recv_resp_t), n);
                got = static_cast<ssize_t>(n);
            }
        }
        if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
        *bytes_read = got;
        return 0;
    }

    if (entry->type == IRIS_FD_SOCKET) {
        if (entry->handle != ZX_HANDLE_INVALID) {
            if (count == 0) {
                *bytes_read = 0;
                return 0;
            }
            size_t actual = 0;
            zx_status_t st = zx_socket_read(entry->handle, 0, buf, count, &actual);
            if (st == ZX_OK) {
                *bytes_read = static_cast<ssize_t>(actual);
                return 0;
            }
            if (st == ZX_ERR_SHOULD_WAIT) {
                zx_signals_t observed = 0;
                zx_status_t wst = zx_object_wait_one(entry->handle,
                                                     ZX_SOCKET_READABLE | ZX_SOCKET_PEER_CLOSED,
                                                     ZX_TIME_INFINITE, &observed);
                if (wst == ZX_OK) {
                    st = zx_socket_read(entry->handle, 0, buf, count, &actual);
                    if (st == ZX_OK) {
                        *bytes_read = static_cast<ssize_t>(actual);
                        return 0;
                    }
                }
            }
            if (st == ZX_ERR_PEER_CLOSED) {
                *bytes_read = 0;
                return 0;
            }
        }
        *bytes_read = 0;
        return 0;
    }

    if (entry->type == IRIS_FD_CHANNEL) {
        if (entry->handle != ZX_HANDLE_INVALID) {
            uint32_t act_bytes = 0;
            uint32_t act_handles = 0;
            zx_signals_t observed = 0;
            zx_status_t wst = zx_object_wait_one(entry->handle,
                                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                                 ZX_TIME_INFINITE, &observed);
            if (wst == ZX_OK) {
                zx_status_t st = zx_channel_read(entry->handle, 0, buf, nullptr, (uint32_t)count, 0, &act_bytes, &act_handles);
                if (st == ZX_OK) {
                    *bytes_read = (ssize_t)act_bytes;
                    return 0;
                }
            }
        }
        *bytes_read = 0;
        return 0;
    }
    return EBADF;
}

static int iris_strcmp(const char *s1, const char *s2) {
    if (!s1 || !s2) return -1;
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return (int)(unsigned char)*s1 - (int)(unsigned char)*s2;
}

static char* iris_strncpy(char* dest, const char* src, size_t n) {
    size_t i = 0;
    while (i < n && src[i] != '\0') {
        dest[i] = src[i];
        i++;
    }
    while (i < n) {
        dest[i] = '\0';
        i++;
    }
    return dest;
}

static int iris_strncmp(const char* s1, const char* s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i] || s1[i] == '\0') {
            return (int)(unsigned char)s1[i] - (int)(unsigned char)s2[i];
        }
    }
    return 0;
}

static char* iris_strchr(const char* s, int c) {
    while (*s != '\0') {
        if (*s == static_cast<char>(c)) return const_cast<char*>(s);
        s++;
    }
    return (c == '\0') ? const_cast<char*>(s) : nullptr;
}

static char g_cwd[256] = "/";

static void canonicalize_path(const char* raw, char* out, size_t out_size) {
    if (!raw || !out || out_size == 0) return;

    char temp[512];
    size_t rlen = strlen(raw);
    if (rlen >= sizeof(temp)) rlen = sizeof(temp) - 1;
    memcpy(temp, raw, rlen);
    temp[rlen] = '\0';

    const char* parts[32];
    size_t num_parts = 0;

    char* p = temp;
    while (*p != '\0') {
        while (*p == '/') p++;
        if (*p == '\0') break;
        char* start = p;
        while (*p != '\0' && *p != '/') p++;
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
        if (iris_strcmp(start, ".") == 0) {
            continue;
        } else if (iris_strcmp(start, "..") == 0) {
            if (num_parts > 0) {
                num_parts--;
            }
        } else {
            if (num_parts < 32) {
                parts[num_parts++] = start;
            }
        }
    }

    if (num_parts == 0) {
        if (out_size >= 2) {
            out[0] = '/';
            out[1] = '\0';
        }
        return;
    }

    size_t o = 0;
    for (size_t i = 0; i < num_parts; i++) {
        if (o + 1 < out_size) out[o++] = '/';
        size_t plen = strlen(parts[i]);
        for (size_t k = 0; k < plen && o + 1 < out_size; k++) {
            out[o++] = parts[i][k];
        }
    }
    out[o] = '\0';
}

static void resolve_relative_path(const char* in_path, char* out_buf, size_t out_size) {
    if (!in_path || out_size == 0) return;

    if (in_path[0] == '/') {
        canonicalize_path(in_path, out_buf, out_size);
        return;
    }

    char combined[512];
    size_t clen = strlen(g_cwd);
    size_t plen = strlen(in_path);
    size_t o = 0;
    while (o < clen && o + 1 < sizeof(combined)) {
        combined[o] = g_cwd[o];
        o++;
    }
    if (o > 0 && combined[o - 1] != '/' && o + 1 < sizeof(combined)) {
        combined[o++] = '/';
    }
    size_t p = 0;
    while (p < plen && o + 1 < sizeof(combined)) {
        combined[o++] = in_path[p++];
    }
    combined[o] = '\0';

    canonicalize_path(combined, out_buf, out_size);
}

extern "C" void iris_set_cwd(const char* path) {
    if (!path || path[0] == '\0') return;
    char resolved[256];
    canonicalize_path(path, resolved, sizeof(resolved));
    size_t len = strlen(resolved);
    if (len >= sizeof(g_cwd)) len = sizeof(g_cwd) - 1;
    memcpy(g_cwd, resolved, len);
    g_cwd[len] = '\0';
}

int sys_open(const char *path, int flags, mode_t mode, int *fd) {
    if (!path || !fd) return EINVAL;

    // POSIX shared memory (/dev/shm/*) backed by resizable Zircon VMO
    if (iris_strncmp(path, "/dev/shm/", 9) == 0) {
        zx_handle_t vmo = ZX_HANDLE_INVALID;
        if (zx_vmo_create(0, 0, &vmo) != ZX_OK) return ENOMEM;
        int new_fd = iris_fd_alloc(vmo, IRIS_FD_SHM, flags);
        if (new_fd < 0) {
            zx_handle_close(vmo);
            return EMFILE;
        }
        iris_fd_entry_t* se = iris_fd_get(new_fd);
        if (se) {
            se->shm_size = 0;
            se->fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
        }
        *fd = new_fd;
        return 0;
    }

    // Standard character devices
    if (iris_strcmp(path, "/dev/null") == 0 || iris_strcmp(path, "/dev/zero") == 0) {
        int new_fd = iris_fd_alloc(g_debuglog_handle, IRIS_FD_DEBUGLOG, flags);
        if (new_fd < 0) {
            return EMFILE;
        }
        *fd = new_fd;
        return 0;
    }

    if (iris_strcmp(path, "/dev/console") == 0 || iris_strcmp(path, "/dev/tty") == 0 ||
        iris_strcmp(path, "/dev/ptmx") == 0 || iris_strcmp(path, "/dev/debuglog") == 0) {
        zx_handle_t pty_ch = iris_get_pty_channel();
        if (pty_ch != ZX_HANDLE_INVALID) {
            int new_fd = iris_fd_alloc(pty_ch, IRIS_FD_PTY, flags);
            if (new_fd < 0) {
                return EMFILE;
            }
            *fd = new_fd;
            return 0;
        }
        int new_fd = iris_fd_alloc(g_debuglog_handle, IRIS_FD_DEBUGLOG, flags);
        if (new_fd < 0) {
            return EMFILE;
        }
        *fd = new_fd;
        return 0;
    }

    // Route regular file paths through IPC to iris_fshost
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) {
        return ENOENT;
    }

    char resolved_path[256];
    resolve_relative_path(path, resolved_path, sizeof(resolved_path));

    iris_fs_open_req_t req = {};
    req.flags = static_cast<uint32_t>(flags);
    req.mode  = static_cast<uint32_t>(mode);
    size_t plen = strlen(resolved_path);
    if (plen >= sizeof(req.path)) {
        return ENAMETOOLONG;
    }
    memcpy(req.path, resolved_path, plen + 1);

    iris_fs_open_resp_t resp = {};
    int err = vfs_ipc_call(fs_ch, IRIS_FS_OP_OPEN, &req, sizeof(req), &resp, sizeof(resp), nullptr);
    if (err != 0) {
        return err;
    }

    int new_fd = iris_fd_alloc(fs_ch, IRIS_FD_VFS, flags);
    if (new_fd < 0) {
        iris_fs_close_req_t creq = { resp.vfs_handle, 0 };
        vfs_ipc_call(fs_ch, IRIS_FS_OP_CLOSE, &creq, sizeof(creq), nullptr, 0, nullptr);
        return EMFILE;
    }

    iris_fd_entry_t* entry = iris_fd_get(new_fd);
    if (entry) {
        entry->vfs_handle = resp.vfs_handle;
        entry->offset     = 0;
    }

    *fd = new_fd;
    return 0;
}

int sys_close(int fd) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type == IRIS_FD_VFS) {
        uint32_t vfs_h = entry->vfs_handle;
        zx_handle_t ch = entry->handle;
        entry->handle     = ZX_HANDLE_INVALID;
        entry->vfs_handle = 0;
        entry->flags      = 0;
        entry->offset     = 0;
        entry->type       = IRIS_FD_CLOSED;

        /* Reference counting: only send CLOSE to iris_fshost if no other open FD still references vfs_h */
        bool still_referenced = false;
        for (int i = 0; i < IRIS_MAX_FD; i++) {
            if (g_fd_table[i].type == IRIS_FD_VFS && g_fd_table[i].vfs_handle == vfs_h) {
                still_referenced = true;
                break;
            }
        }
        if (!still_referenced && ch != ZX_HANDLE_INVALID && vfs_h != 0) {
            iris_fs_close_req_t req = { vfs_h, 0 };
            vfs_ipc_call(ch, IRIS_FS_OP_CLOSE, &req, sizeof(req), nullptr, 0, nullptr);
        }
        return 0;
    }
    if (entry->type == IRIS_FD_UNIX_SOCK || entry->type == IRIS_FD_SHM) {
        if (entry->handle != ZX_HANDLE_INVALID) {
            zx_handle_close(entry->handle);
        }
        entry->handle     = ZX_HANDLE_INVALID;
        entry->vfs_handle = 0;
        entry->flags      = 0;
        entry->fd_flags   = 0;
        entry->offset     = 0;
        entry->shm_size   = 0;
        entry->type       = IRIS_FD_CLOSED;
        return 0;
    }
    if (entry->type == IRIS_FD_NET_SOCKET) {
        uint32_t sock_id = entry->vfs_handle;
        zx_handle_t ch = entry->handle;
        entry->handle     = ZX_HANDLE_INVALID;
        entry->vfs_handle = 0;
        entry->flags      = 0;
        entry->offset     = 0;
        entry->type       = IRIS_FD_CLOSED;
        if (ch != ZX_HANDLE_INVALID && sock_id != 0) {
            iris_net_sock_ctl_req_t req = { sock_id, 0 };
            iris_sysdep_ipc_call(ch, IRIS_PROTO_NET, IRIS_NET_OP_CLOSE,
                                 &req, sizeof(req), nullptr, 0,
                                 nullptr, 0, nullptr, nullptr, nullptr);
        }
        if (ch != ZX_HANDLE_INVALID && ch != iris_get_net_channel()) {
            zx_handle_close(ch);
        }
        return 0;
    }
    if (iris_fd_close(fd) != 0) {
        return EBADF;
    }
    return 0;
}

int sys_open_dir(const char *path, int *handle) {
    return sys_open(path, O_RDONLY | O_DIRECTORY, 0, handle);
}

int sys_read_entries(int handle, void *buffer, size_t max_size, size_t *bytes_read) {
    iris_fd_entry_t* entry = iris_fd_get(handle);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type != IRIS_FD_VFS) {
        return ENOTDIR;
    }
    uint32_t chunk = (max_size > IRIS_IPC_MAX_PAYLOAD) ? IRIS_IPC_MAX_PAYLOAD : static_cast<uint32_t>(max_size);
    iris_fs_readdir_req_t req = { entry->vfs_handle, chunk };
    uint32_t act_read = 0;
    int err = vfs_ipc_call(entry->handle, IRIS_FS_OP_READDIR, &req, sizeof(req), buffer, chunk, &act_read);
    if (err != 0) {
        return err;
    }
    if (bytes_read) {
        *bytes_read = act_read;
    }
    return 0;
}

int sys_mkdir(const char *path, mode_t mode) {
    if (!path) return EINVAL;
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;

    char resolved_path[256];
    resolve_relative_path(path, resolved_path, sizeof(resolved_path));

    iris_fs_mkdir_req_t req = {};
    req.mode = static_cast<uint32_t>(mode);
    size_t plen = strlen(resolved_path);
    if (plen >= sizeof(req.path)) return ENAMETOOLONG;
    memcpy(req.path, resolved_path, plen + 1);

    return vfs_ipc_call(fs_ch, IRIS_FS_OP_MKDIR, &req, sizeof(req), nullptr, 0, nullptr);
}

int sys_mkdirat(int dirfd, const char *path, mode_t mode) {
    (void)dirfd;
    return sys_mkdir(path, mode);
}

int sys_unlink(const char *path) {
    if (!path) return EINVAL;
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;

    char resolved_path[256];
    resolve_relative_path(path, resolved_path, sizeof(resolved_path));

    iris_fs_unlink_req_t req = {};
    size_t plen = strlen(resolved_path);
    if (plen >= sizeof(req.path)) return ENAMETOOLONG;
    memcpy(req.path, resolved_path, plen + 1);

    return vfs_ipc_call(fs_ch, IRIS_FS_OP_UNLINK, &req, sizeof(req), nullptr, 0, nullptr);
}

int sys_unlinkat(int fd, const char *path, int flags) {
    (void)fd;
    (void)flags;
    return sys_unlink(path);
}

int sys_rmdir(const char *path) {
    return sys_unlink(path);
}

int sys_rename(const char *path, const char *new_path) {
    if (!path || !new_path) return EINVAL;
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;

    char resolved_old[256], resolved_new[256];
    resolve_relative_path(path, resolved_old, sizeof(resolved_old));
    resolve_relative_path(new_path, resolved_new, sizeof(resolved_new));

    iris_fs_rename_req_t req = {};
    size_t olen = strlen(resolved_old);
    size_t nlen = strlen(resolved_new);
    if (olen >= sizeof(req.old_path) || nlen >= sizeof(req.new_path)) return ENAMETOOLONG;
    memcpy(req.old_path, resolved_old, olen + 1);
    memcpy(req.new_path, resolved_new, nlen + 1);

    return vfs_ipc_call(fs_ch, IRIS_FS_OP_RENAME, &req, sizeof(req), nullptr, 0, nullptr);
}

int sys_renameat(int olddirfd, const char *old_path, int newdirfd, const char *new_path) {
    (void)olddirfd;
    (void)newdirfd;
    return sys_rename(old_path, new_path);
}

int sys_ftruncate(int fd, size_t size) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type == IRIS_FD_SHM) {
        if (entry->handle == ZX_HANDLE_INVALID) return EBADF;
        if (zx_vmo_set_size(entry->handle, static_cast<uint64_t>(size)) != ZX_OK) {
            return ENOMEM;
        }
        entry->shm_size = static_cast<uint64_t>(size);
        return 0;
    }
    if (entry->type != IRIS_FD_VFS) {
        return EINVAL;
    }
    iris_fs_truncate_req_t req = {};
    req.vfs_handle = entry->vfs_handle;
    req.size       = static_cast<uint64_t>(size);
    return vfs_ipc_call(entry->handle, IRIS_FS_OP_TRUNCATE, &req, sizeof(req), nullptr, 0, nullptr);
}

int sys_memfd_create(const char *name, int flags, int *fd) {
    (void)name;
    if (!fd) return EINVAL;
    zx_handle_t vmo = ZX_HANDLE_INVALID;
    if (zx_vmo_create(0, 0, &vmo) != ZX_OK) return ENOMEM;
    int open_flags = O_RDWR | ((flags & 1 /* MFD_CLOEXEC */) ? O_CLOEXEC : 0);
    int new_fd = iris_fd_alloc(vmo, IRIS_FD_SHM, open_flags);
    if (new_fd < 0) {
        zx_handle_close(vmo);
        return EMFILE;
    }
    iris_fd_entry_t* e = iris_fd_get(new_fd);
    if (e) {
        e->shm_size = 0;
        e->fd_flags = (flags & 1 /* MFD_CLOEXEC */) ? FD_CLOEXEC : 0;
    }
    *fd = new_fd;
    return 0;
}

int sys_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    (void)dirfd;
    (void)flags;
    if (!pathname) return EINVAL;

    struct stat st;
    int err = sys_stat(fsfd_target::path, -1, pathname, 0, &st);
    if (err != 0) return err;
    if (mode == 0 /* F_OK */) return 0;

    if ((mode & 2 /* W_OK */) != 0) {
        char resolved_path[256];
        resolve_relative_path(pathname, resolved_path, sizeof(resolved_path));
        if (iris_strncmp(resolved_path, "/System", 7) == 0 ||
            iris_strncmp(resolved_path, "/bin", 4) == 0 ||
            iris_strncmp(resolved_path, "/lib", 4) == 0) {
            return EROFS;
        }
    }
    return 0;
}

int sys_seek(int fd, off_t offset, int whence, off_t *new_offset) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type == IRIS_FD_DEBUGLOG || entry->type == IRIS_FD_PTY ||
        entry->type == IRIS_FD_SOCKET || entry->type == IRIS_FD_UNIX_SOCK ||
        entry->type == IRIS_FD_NET_SOCKET) {
        return ESPIPE;
    }
    if (entry->type == IRIS_FD_SHM) {
        int64_t base = 0;
        if (whence == SEEK_SET)      base = 0;
        else if (whence == SEEK_CUR) base = static_cast<int64_t>(entry->offset);
        else if (whence == SEEK_END) base = static_cast<int64_t>(entry->shm_size);
        else return EINVAL;
        int64_t target = base + static_cast<int64_t>(offset);
        if (target < 0) return EINVAL;
        entry->offset = static_cast<off_t>(target);
        if (new_offset) *new_offset = entry->offset;
        return 0;
    }
    if (entry->type == IRIS_FD_VFS) {
        iris_fs_seek_req_t req = {};
        req.vfs_handle = entry->vfs_handle;
        req.whence     = static_cast<int32_t>(whence);
        req.offset     = static_cast<int64_t>(offset);

        iris_fs_seek_resp_t resp = {};
        int err = vfs_ipc_call(entry->handle, IRIS_FS_OP_SEEK,
                               &req, sizeof(req), &resp, sizeof(resp), nullptr);
        if (err != 0) {
            return err;
        }
        entry->offset = static_cast<off_t>(resp.new_offset);
        if (new_offset) {
            *new_offset = entry->offset;
        }
        return 0;
    }

    if (entry->type == IRIS_FD_CHANNEL) {
        if (whence == SEEK_SET) {
            entry->offset = offset;
        } else if (whence == SEEK_CUR) {
            entry->offset += offset;
        }
        if (new_offset) {
            *new_offset = entry->offset;
        }
        return 0;
    }
    return EBADF;
}

int sys_isatty(int fd) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return ENOTTY;
    }
    if (entry->type == IRIS_FD_DEBUGLOG || entry->type == IRIS_FD_PTY) {
        return 0; /* 0 in mlibc indicates isatty is true */
    }
    return ENOTTY;
}

int sys_fstat(int fd, struct stat *statbuf) {
    iris_fd_entry_t* entry = iris_fd_get(fd);
    if (!entry || entry->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (entry->type == IRIS_FD_SHM) {
        if (statbuf) {
            memset(statbuf, 0, sizeof(*statbuf));
            uint64_t sz = entry->shm_size;
            if (sz == 0 && entry->handle != ZX_HANDLE_INVALID) {
                zx_vmo_get_size(entry->handle, &sz);
            }
            statbuf->st_mode = S_IFREG | 0600;
            statbuf->st_size = static_cast<off_t>(sz);
            statbuf->st_nlink = 1;
        }
        return 0;
    }
    if (entry->type == IRIS_FD_UNIX_SOCK || entry->type == IRIS_FD_NET_SOCKET) {
        if (statbuf) {
            memset(statbuf, 0, sizeof(*statbuf));
            statbuf->st_mode = S_IFSOCK | 0666;
            statbuf->st_nlink = 1;
        }
        return 0;
    }
    if (entry->type == IRIS_FD_VFS) {
        iris_fs_stat_req_t req = {};
        req.vfs_handle = entry->vfs_handle;
        req.use_handle = 1;

        iris_fs_stat_resp_t resp = {};
        int err = vfs_ipc_call(entry->handle, IRIS_FS_OP_STAT,
                               &req, sizeof(req), &resp, sizeof(resp), nullptr);
        if (err != 0) {
            return err;
        }
        if (statbuf) {
            memset(statbuf, 0, sizeof(*statbuf));
            statbuf->st_ino   = static_cast<ino_t>(resp.ino);
            statbuf->st_size  = static_cast<off_t>(resp.size);
            statbuf->st_mode  = static_cast<mode_t>(resp.mode);
            statbuf->st_nlink = static_cast<nlink_t>(resp.nlink);
        }
        return 0;
    }
    if (statbuf) {
        memset(statbuf, 0, sizeof(*statbuf));
        if (entry->type == IRIS_FD_DEBUGLOG || entry->type == IRIS_FD_PTY) {
            statbuf->st_mode = S_IFCHR | 0666;
        } else if (entry->type == IRIS_FD_SOCKET) {
            statbuf->st_mode = S_IFIFO | 0666;
        } else {
            statbuf->st_mode = S_IFREG | 0644;
            statbuf->st_size = entry->offset;
        }
    }
    return 0;
}

int sys_uname(struct utsname *buf) {
    if (!buf) return EFAULT;
    memset(buf, 0, sizeof(*buf));
    iris_strncpy(buf->sysname, "irisOS", sizeof(buf->sysname) - 1);
    iris_strncpy(buf->nodename, "irisOS-dev", sizeof(buf->nodename) - 1);
    iris_strncpy(buf->release, "0.1.0", sizeof(buf->release) - 1);
    iris_strncpy(buf->version, "Zircon 1011 (Ring 3 userland)", sizeof(buf->version) - 1);
#if defined(__x86_64__)
    iris_strncpy(buf->machine, "x86_64", sizeof(buf->machine) - 1);
#elif defined(__aarch64__)
    iris_strncpy(buf->machine, "aarch64", sizeof(buf->machine) - 1);
#else
    iris_strncpy(buf->machine, "unknown", sizeof(buf->machine) - 1);
#endif
    iris_strncpy(buf->domainname, "local", sizeof(buf->domainname) - 1);
    return 0;
}

struct child_proc_entry {
    pid_t pid;
    zx_handle_t handle;
    bool in_use;
    int term_sig;
    char path[128];
};

#define MAX_TRACKED_CHILDREN 64
static child_proc_entry g_child_table[MAX_TRACKED_CHILDREN];

int sys_waitpid(pid_t pid, int *status, int flags, struct rusage *ru, pid_t *ret_pid) {
    (void)ru;

    zx_time_t deadline = (flags & WNOHANG) ? 0 : ZX_TIME_INFINITE;

    if (pid <= 0) {
        // Wait on ANY tracked child process (pid == -1 or pid == 0)
        zx_wait_item_t items[MAX_TRACKED_CHILDREN];
        int item_to_child_idx[MAX_TRACKED_CHILDREN];
        uint32_t active_count = 0;

        for (int i = 0; i < MAX_TRACKED_CHILDREN; i++) {
            if (g_child_table[i].in_use && g_child_table[i].handle != ZX_HANDLE_INVALID) {
                items[active_count].handle  = g_child_table[i].handle;
                items[active_count].waitfor = ZX_PROCESS_TERMINATED;
                items[active_count].pending = 0;
                item_to_child_idx[active_count] = i;
                active_count++;
            }
        }

        if (active_count == 0) {
            return ECHILD;
        }

        zx_status_t zstatus = zx_object_wait_many(items, active_count, deadline);
        if (zstatus == ZX_ERR_TIMED_OUT) {
            if (flags & WNOHANG) {
                if (ret_pid) *ret_pid = 0;
                return 0;
            }
            return ECHILD;
        }
        if (zstatus != ZX_OK) {
            return ECHILD;
        }

        for (uint32_t i = 0; i < active_count; i++) {
            if (items[i].pending & ZX_PROCESS_TERMINATED) {
                int child_idx = item_to_child_idx[i];
                zx_handle_t proc_handle = g_child_table[child_idx].handle;
                pid_t terminated_pid = g_child_table[child_idx].pid;

                zx_info_process_t info = {};
                zx_status_t istatus = zx_object_get_info(proc_handle, ZX_INFO_PROCESS, &info, sizeof(info), nullptr, nullptr);
                int term_sig = g_child_table[child_idx].term_sig;
                if (istatus == ZX_OK && info.exited) {
                    if (status) {
                        if (term_sig > 0) {
                            *status = (term_sig & 0x7f);
                        } else if (info.return_code < 0) {
                            *status = SIGKILL;
                        } else {
                            *status = static_cast<int>((info.return_code & 0xff) << 8);
                        }
                    }
                } else {
                    if (status) *status = 0;
                }

                zx_handle_close(proc_handle);
                g_child_table[child_idx].handle   = ZX_HANDLE_INVALID;
                g_child_table[child_idx].in_use   = false;
                g_child_table[child_idx].pid      = 0;
                g_child_table[child_idx].term_sig = 0;
                g_child_table[child_idx].path[0]  = '\0';

                if (ret_pid) *ret_pid = terminated_pid;
                return 0;
            }
        }

        if (flags & WNOHANG) {
            if (ret_pid) *ret_pid = 0;
            return 0;
        }
        return ECHILD;
    }

    // Specific child PID wait
    int child_idx = -1;
    for (int i = 0; i < MAX_TRACKED_CHILDREN; i++) {
        if (g_child_table[i].in_use && g_child_table[i].pid == pid) {
            child_idx = i;
            break;
        }
    }

    zx_handle_t proc_handle = ZX_HANDLE_INVALID;
    if (child_idx >= 0) {
        proc_handle = g_child_table[child_idx].handle;
    } else {
        proc_handle = static_cast<zx_handle_t>(pid);
    }

    zx_signals_t observed = 0;
    zx_status_t zstatus = zx_object_wait_one(proc_handle, ZX_PROCESS_TERMINATED, deadline, &observed);
    if (zstatus == ZX_ERR_TIMED_OUT) {
        if (flags & WNOHANG) {
            if (ret_pid) *ret_pid = 0;
            return 0;
        }
        return ECHILD;
    }
    if (zstatus != ZX_OK) {
        return ECHILD;
    }

    zx_info_process_t info = {};
    zx_status_t istatus = zx_object_get_info(proc_handle, ZX_INFO_PROCESS, &info, sizeof(info), nullptr, nullptr);
    int term_sig = (child_idx >= 0) ? g_child_table[child_idx].term_sig : 0;
    if (istatus == ZX_OK && info.exited) {
        if (status) {
            if (term_sig > 0) {
                *status = (term_sig & 0x7f);
            } else if (info.return_code < 0) {
                *status = SIGKILL;
            } else {
                *status = static_cast<int>((info.return_code & 0xff) << 8);
            }
        }
    } else {
        if (status) *status = 0;
    }

    zx_handle_close(proc_handle);
    if (child_idx >= 0) {
        g_child_table[child_idx].handle   = ZX_HANDLE_INVALID;
        g_child_table[child_idx].in_use   = false;
        g_child_table[child_idx].pid      = 0;
        g_child_table[child_idx].term_sig = 0;
        g_child_table[child_idx].path[0]  = '\0';
    }

    if (ret_pid) *ret_pid = pid;
    return 0;
}

int sys_pipe(int *fds, int flags) {
    if (!fds) return EFAULT;
    zx_handle_t s0 = ZX_HANDLE_INVALID;
    zx_handle_t s1 = ZX_HANDLE_INVALID;
    zx_status_t status = zx_socket_create(0, &s0, &s1);
    if (status != ZX_OK) {
        return ENOMEM;
    }
    int f0 = O_RDONLY | (flags & (O_NONBLOCK | O_CLOEXEC));
    int f1 = O_WRONLY | (flags & (O_NONBLOCK | O_CLOEXEC));
    int fd0 = iris_fd_alloc(s0, IRIS_FD_SOCKET, f0);
    if (fd0 < 0) {
        zx_handle_close(s0);
        zx_handle_close(s1);
        return EMFILE;
    }
    int fd1 = iris_fd_alloc(s1, IRIS_FD_SOCKET, f1);
    if (fd1 < 0) {
        iris_fd_close(fd0);
        zx_handle_close(s1);
        return EMFILE;
    }
    if (flags & O_CLOEXEC) {
        iris_fd_entry_t* e0 = iris_fd_get(fd0);
        iris_fd_entry_t* e1 = iris_fd_get(fd1);
        if (e0) e0->fd_flags = FD_CLOEXEC;
        if (e1) e1->fd_flags = FD_CLOEXEC;
    }
    fds[0] = fd0;
    fds[1] = fd1;
    return 0;
}

int sys_spawn(pid_t *__restrict res, const char *__restrict path,
              const posix_spawn_file_actions_t *file_actions,
              const posix_spawnattr_t *__restrict attrs,
              char *const argv[], char *const envp[]) {
    (void)attrs;
    if (!path) return EINVAL;

    uint32_t argc = 0;
    while (argv && argv[argc]) argc++;

    uint32_t envc = 0;
    while (envp && envp[envc]) envc++;

    // 1. Resolve executable path (search PATH if relative/name only)
    char resolved_path[256];
    const char* exec_path = path;
    if (path[0] != '/' && path[0] != '.') {
        const char* path_env = "/System/Bin:/bin";
        for (uint32_t i = 0; i < envc; i++) {
            if (envp && envp[i] && iris_strncmp(envp[i], "PATH=", 5) == 0) {
                path_env = envp[i] + 5;
                break;
            }
        }
        char path_copy[256];
        iris_strncpy(path_copy, path_env, sizeof(path_copy) - 1);
        path_copy[sizeof(path_copy) - 1] = '\0';
        const char* pcur = path_copy;
        bool found = false;
        while (*pcur != '\0') {
            while (*pcur == ':') pcur++;
            if (*pcur == '\0') break;
            const char* pend = pcur;
            while (*pend != '\0' && *pend != ':') pend++;
            size_t tlen = static_cast<size_t>(pend - pcur);
            size_t plen = strlen(path);
            if (tlen + plen + 2 < sizeof(resolved_path)) {
                memcpy(resolved_path, pcur, tlen);
                resolved_path[tlen] = '/';
                memcpy(resolved_path + tlen + 1, path, plen + 1);
                struct stat st;
                if (sys_stat(fsfd_target::path, -1, resolved_path, 0, &st) == 0) {
                    exec_path = resolved_path;
                    found = true;
                    break;
                }
            }
            pcur = pend;
        }
        if (!found) {
            size_t plen = strlen(path);
            if (12 + plen + 1 < sizeof(resolved_path)) {
                memcpy(resolved_path, "/System/Bin/", 12);
                memcpy(resolved_path + 12, path, plen + 1);
                struct stat st;
                if (sys_stat(fsfd_target::path, -1, resolved_path, 0, &st) == 0) {
                    exec_path = resolved_path;
                }
            }
        }
    }

    // 2. Fast-path: 1-IPC cached executable VMO acquisition for /System ELF binaries
    zx_handle_t exec_vmo = ZX_HANDLE_INVALID;
    zx_handle_t vmo_fs_ch = iris_get_fshost_channel();
    if (vmo_fs_ch != ZX_HANDLE_INVALID &&
        (iris_strncmp(exec_path, "/System/", 8) == 0 || iris_strncmp(exec_path, "/bin/", 5) == 0)) {
        exec_vmo = iris_fshost_get_exec_vmo(vmo_fs_ch, exec_path);
    }

    if (exec_vmo == ZX_HANDLE_INVALID) {
        // Fallback: open binary from VFS, check for shebang (#!/bin/sh), or stream into VMO
        int exec_fd = -1;
        int err = sys_open(exec_path, O_RDONLY, 0, &exec_fd);
        if (err != 0) {
            return err;
        }

        // 3. Inspect header for shebang (#!/bin/sh)
        char head[256];
        ssize_t head_read = 0;
        sys_read(exec_fd, head, sizeof(head) - 1, &head_read);
        if (head_read >= 2 && head[0] == '#' && head[1] == '!') {
            head[head_read] = '\0';
            char* line_end = iris_strchr(head, '\n');
            if (line_end) *line_end = '\0';
            char* r_end = iris_strchr(head, '\r');
            if (r_end) *r_end = '\0';

            char* p = head + 2;
            while (*p == ' ' || *p == '\t') p++;
            char* interp = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            char* interp_arg = nullptr;
            if (*p) {
                *p = '\0';
                p++;
                while (*p == ' ' || *p == '\t') p++;
                if (*p) interp_arg = p;
            }

            sys_close(exec_fd);

            // Build new argv: [interp, (interp_arg), exec_path, argv[1], ...]
            const char* new_argv[64];
            uint32_t na = 0;
            new_argv[na++] = interp;
            if (interp_arg && *interp_arg) {
                new_argv[na++] = interp_arg;
            }
            new_argv[na++] = exec_path;
            for (uint32_t i = 1; i < argc && na < 62; i++) {
                new_argv[na++] = argv[i];
            }
            new_argv[na] = nullptr;

            return sys_spawn(res, interp, file_actions, attrs, const_cast<char* const*>(new_argv), envp);
        }

        // 4. ELF Binary: determine size and load into executable VMO
        struct stat exec_stat;
        err = sys_fstat(exec_fd, &exec_stat);
        if (err != 0 || exec_stat.st_size <= 0) {
            sys_close(exec_fd);
            return (err != 0) ? err : ENOEXEC;
        }

        zx_handle_t vmo = ZX_HANDLE_INVALID;
        zx_status_t vst = zx_vmo_create(static_cast<uint64_t>(exec_stat.st_size), 0, &vmo);
        if (vst != ZX_OK) {
            sys_close(exec_fd);
            return ENOMEM;
        }

        off_t dummy_off = 0;
        sys_seek(exec_fd, 0, SEEK_SET, &dummy_off);

        uint8_t load_buf[32768];
        uint64_t cur_pos = 0;
        uint64_t total_size = static_cast<uint64_t>(exec_stat.st_size);

        while (cur_pos < total_size) {
            size_t chunk = sizeof(load_buf);
            if (cur_pos + chunk > total_size) {
                chunk = static_cast<size_t>(total_size - cur_pos);
            }
            ssize_t n_read = 0;
            int r_err = sys_read(exec_fd, load_buf, chunk, &n_read);
            if (r_err != 0 || n_read <= 0) {
                break;
            }
            zx_vmo_write(vmo, load_buf, cur_pos, static_cast<size_t>(n_read));
            cur_pos += static_cast<uint64_t>(n_read);
        }
        sys_close(exec_fd);

        if (cur_pos < total_size) {
            zx_handle_close(vmo);
            return EIO;
        }

        if (zx_vmo_replace_as_executable(vmo, ZX_HANDLE_INVALID, &exec_vmo) != ZX_OK) {
            exec_vmo = vmo;
        }
    }

    iris_spawn_action_t actions[IRIS_SPAWN_MAX_ACTIONS];
    size_t num_actions = 0;

    // Propagate open file descriptors from the client-side FD table
    for (int fd = 0; fd < IRIS_MAX_FD && num_actions < IRIS_SPAWN_MAX_ACTIONS; fd++) {
        iris_fd_entry_t* entry = iris_fd_get(fd);
        if (entry && entry->type != IRIS_FD_CLOSED && entry->type != IRIS_FD_VFS &&
            entry->handle != ZX_HANDLE_INVALID) {
            zx_handle_t child_h = ZX_HANDLE_INVALID;
            if (entry->type == IRIS_FD_PTY) {
                if (fd >= 3) {
                    child_h = iris_pty_create_client_channel(entry->handle);
                }
            } else if (zx_handle_duplicate(entry->handle, ZX_RIGHT_SAME_RIGHTS, &child_h) == ZX_OK) {
                // Sockets, debuglog, etc. duplicated successfully
            }
            if (child_h != ZX_HANDLE_INVALID) {
                actions[num_actions].type = IRIS_SPAWN_ACTION_ADD_FD;
                actions[num_actions].handle = child_h;
                actions[num_actions].target_fd = fd;
                num_actions++;
            }
        }
    }

    // Propagate iris_fshost channel as PA_NS_DIR if available
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_fs = iris_fshost_create_client_channel(fs_ch);
        if (child_fs != ZX_HANDLE_INVALID) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_fs;
            actions[num_actions].handle_info = PA_HND(PA_NS_DIR, 0);
            num_actions++;
        }
    }

    // Propagate iris_pty channel as PA_USER0 if available
    zx_handle_t pty_ch = iris_get_pty_channel();
    if (pty_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_pty = iris_pty_create_client_channel(pty_ch);
        if (child_pty != ZX_HANDLE_INVALID) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_pty;
            actions[num_actions].handle_info = PA_HND(PA_USER0, 0);
            num_actions++;
        }
    }

    // Propagate iris_compositor channel as PA_HND(PA_USER0, 1) if available
    zx_handle_t comp_ch = iris_get_compositor_channel();
    if (comp_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_comp = iris_compositor_create_client_channel(comp_ch);
        if (child_comp != ZX_HANDLE_INVALID) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_comp;
            actions[num_actions].handle_info = PA_HND(PA_USER0, 1);
            num_actions++;
        }
    }

    // Propagate debuglog handle as PA_FDIO_LOGGER if available
    zx_handle_t log_ch = iris_get_debuglog();
    if (log_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_log = ZX_HANDLE_INVALID;
        if (zx_handle_duplicate(log_ch, ZX_RIGHT_SAME_RIGHTS, &child_log) == ZX_OK) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_log;
            actions[num_actions].handle_info = PA_HND(PA_FDIO_LOGGER, 0);
            num_actions++;
        }
    }

    // Propagate root resource as PA_RESOURCE if available
    zx_handle_t rsrc = iris_root_resource();
    if (rsrc != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_rsrc = ZX_HANDLE_INVALID;
        if (zx_handle_duplicate(rsrc, ZX_RIGHT_SAME_RIGHTS, &child_rsrc) == ZX_OK) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_rsrc;
            actions[num_actions].handle_info = PA_HND(PA_RESOURCE, 0);
            num_actions++;
        }
    }

    // Propagate iris_init system control channel as PA_HND(PA_USER2, 1) if available
    zx_handle_t sys_ch = iris_get_system_channel();
    if (sys_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_sys = iris_sys_create_client_channel(sys_ch);
        if (child_sys != ZX_HANDLE_INVALID) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_sys;
            actions[num_actions].handle_info = PA_HND(PA_USER2, 1);
            num_actions++;
        }
    }

    // Propagate dedicated iris_netstack client channel as PA_HND(PA_USER2, 2) if available
    zx_handle_t net_ch = iris_get_net_channel();
    if (net_ch != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
        zx_handle_t child_net = iris_net_create_client_channel(net_ch);
        if (child_net != ZX_HANDLE_INVALID) {
            actions[num_actions].type = IRIS_SPAWN_ACTION_TRANSFER_HANDLE;
            actions[num_actions].handle = child_net;
            actions[num_actions].handle_info = PA_HND(PA_USER2, 2);
            num_actions++;
        }
    }

    // Process posix_spawn file actions if provided
    if (file_actions && file_actions->__actions) {
        #define IRIS_FDOP_CLOSE 1
        #define IRIS_FDOP_DUP2 2
        #define IRIS_FDOP_OPEN 3
        struct iris_fdop {
            struct iris_fdop *next, *prev;
            int cmd, fd, srcfd, oflag;
            mode_t mode;
            char path[];
        };
        iris_fdop* op = nullptr;
        for (op = (iris_fdop*)file_actions->__actions; op && op->next; op = op->next);
        for (; op; op = op->prev) {
            if (op->cmd == IRIS_FDOP_CLOSE) {
                for (size_t i = 0; i < num_actions; i++) {
                    if (actions[i].type == IRIS_SPAWN_ACTION_ADD_FD && actions[i].target_fd == op->fd) {
                        if (actions[i].handle != ZX_HANDLE_INVALID) {
                            zx_handle_close(actions[i].handle);
                            actions[i].handle = ZX_HANDLE_INVALID;
                        }
                    }
                }
            } else if (op->cmd == IRIS_FDOP_DUP2) {
                zx_handle_t src_h = ZX_HANDLE_INVALID;
                for (size_t i = 0; i < num_actions; i++) {
                    if (actions[i].type == IRIS_SPAWN_ACTION_ADD_FD && actions[i].target_fd == op->srcfd) {
                        src_h = actions[i].handle;
                        break;
                    }
                }
                if (src_h == ZX_HANDLE_INVALID) {
                    iris_fd_entry_t* fe = iris_fd_get(op->srcfd);
                    if (fe && fe->type != IRIS_FD_CLOSED) {
                        src_h = fe->handle;
                    }
                }
                if (src_h != ZX_HANDLE_INVALID) {
                    zx_handle_t dup_h = ZX_HANDLE_INVALID;
                    zx_status_t dst = zx_handle_duplicate(src_h, ZX_RIGHT_SAME_RIGHTS, &dup_h);
                    if (dst == ZX_OK) {
                        bool found = false;
                        for (size_t i = 0; i < num_actions; i++) {
                            if (actions[i].type == IRIS_SPAWN_ACTION_ADD_FD && actions[i].target_fd == op->fd) {
                                if (actions[i].handle != ZX_HANDLE_INVALID) {
                                    zx_handle_close(actions[i].handle);
                                }
                                actions[i].handle = dup_h;
                                found = true;
                                break;
                            }
                        }
                        if (!found && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
                            actions[num_actions].type = IRIS_SPAWN_ACTION_ADD_FD;
                            actions[num_actions].handle = dup_h;
                            actions[num_actions].target_fd = op->fd;
                            num_actions++;
                        }
                    }
                }
            } else if (op->cmd == IRIS_FDOP_OPEN) {
                int open_fd = -1;
                if (sys_open(op->path, op->oflag, op->mode, &open_fd) == 0) {
                    iris_fd_entry_t* fe = iris_fd_get(open_fd);
                    if (fe && fe->handle != ZX_HANDLE_INVALID && num_actions < IRIS_SPAWN_MAX_ACTIONS) {
                        zx_handle_t dup_h = ZX_HANDLE_INVALID;
                        if (zx_handle_duplicate(fe->handle, ZX_RIGHT_SAME_RIGHTS, &dup_h) == ZX_OK) {
                            actions[num_actions].type = IRIS_SPAWN_ACTION_ADD_FD;
                            actions[num_actions].handle = dup_h;
                            actions[num_actions].target_fd = op->fd;
                            num_actions++;
                        }
                    }
                    sys_close(open_fd);
                }
            }
        }
    }

    static const char* fallback_argv[] = { exec_path, nullptr };

    iris_spawn_args_t sargs = {};
    sargs.job = zx_job_default();
    sargs.name = exec_path;
    sargs.vmo_executable = exec_vmo;
    sargs.vmo_vdso = g_vdso_vmo;
    if (!argv || argc == 0) {
        sargs.argv = fallback_argv;
        sargs.argc = 1;
    } else {
        sargs.argv = const_cast<const char* const*>(argv);
        sargs.argc = argc;
    }
    // Pass current working directory PWD=<g_cwd> in child's environment
    char pwd_buf[256];
    pwd_buf[0] = '\0';
    size_t cwd_len = strlen(g_cwd);
    if (cwd_len + 5 < sizeof(pwd_buf)) {
        memcpy(pwd_buf, "PWD=", 4);
        memcpy(pwd_buf + 4, g_cwd, cwd_len + 1);
    }

    const char* child_env[64];
    uint32_t c_envc = 0;
    bool has_pwd = false;
    for (uint32_t i = 0; i < envc && c_envc < 62; i++) {
        if (envp && envp[i]) {
            if (iris_strncmp(envp[i], "PWD=", 4) == 0) {
                child_env[c_envc++] = pwd_buf;
                has_pwd = true;
            } else {
                child_env[c_envc++] = envp[i];
            }
        }
    }
    if (!has_pwd && pwd_buf[0] != '\0' && c_envc < 62) {
        child_env[c_envc++] = pwd_buf;
    }
    child_env[c_envc] = nullptr;

    sargs.envp = child_env;
    sargs.envc = c_envc;
    sargs.actions = actions;
    sargs.num_actions = num_actions;

    zx_handle_t child_proc = ZX_HANDLE_INVALID;
    zx_handle_t child_thread = ZX_HANDLE_INVALID;
    zx_status_t status = iris_spawn(&sargs, &child_proc, &child_thread);
    zx_handle_close(exec_vmo);

    if (status != ZX_OK) {
        for (size_t i = 0; i < num_actions; i++) {
            if (actions[i].handle != ZX_HANDLE_INVALID) {
                zx_handle_close(actions[i].handle);
            }
        }
        return (status == ZX_ERR_NO_MEMORY) ? ENOMEM :
               (status == ZX_ERR_NOT_FOUND) ? ENOENT :
               (status == ZX_ERR_INVALID_ARGS) ? EINVAL : EIO;
    }

    if (child_thread != ZX_HANDLE_INVALID) {
        zx_handle_close(child_thread);
    }

    zx_info_handle_basic_t basic_info = {};
    zx_object_get_info(child_proc, ZX_INFO_HANDLE_BASIC, &basic_info, sizeof(basic_info), nullptr, nullptr);
    pid_t child_pid = static_cast<pid_t>(basic_info.koid);

    for (int i = 0; i < MAX_TRACKED_CHILDREN; i++) {
        if (!g_child_table[i].in_use) {
            g_child_table[i].pid      = child_pid;
            g_child_table[i].handle   = child_proc;
            g_child_table[i].in_use   = true;
            g_child_table[i].term_sig = 0;
            iris_strncpy(g_child_table[i].path, exec_path ? exec_path : path, sizeof(g_child_table[i].path) - 1);
            g_child_table[i].path[sizeof(g_child_table[i].path) - 1] = '\0';
            break;
        }
    }

    if (res) {
        *res = child_pid;
    }
    return 0;
}

int sys_stat(fsfd_target fsfdt, int fd, const char *path, int flags, struct stat *statbuf) {
    (void)flags;
    if (fsfdt == fsfd_target::fd) {
        return sys_fstat(fd, statbuf);
    }
    if (!path) {
        return EINVAL;
    }
    if (iris_strcmp(path, "/dev/null") == 0 || iris_strcmp(path, "/dev/console") == 0 ||
        iris_strcmp(path, "/dev/debuglog") == 0 || iris_strcmp(path, "/dev/zero") == 0) {
        if (statbuf) {
            memset(statbuf, 0, sizeof(*statbuf));
            statbuf->st_mode = S_IFCHR | 0666;
        }
        return 0;
    }

    char resolved_path[256];
    resolve_relative_path(path, resolved_path, sizeof(resolved_path));

    if (iris_strcmp(resolved_path, "/") == 0) {
        if (statbuf) {
            memset(statbuf, 0, sizeof(*statbuf));
            statbuf->st_mode = S_IFDIR | 0755;
            statbuf->st_ino = 2;
            statbuf->st_nlink = 4;
            statbuf->st_size = 4096;
        }
        return 0;
    }

    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) {
        return ENOENT;
    }

    iris_fs_stat_req_t req = {};
    req.use_handle = 0;
    size_t plen = strlen(resolved_path);
    if (plen >= sizeof(req.path)) {
        return ENAMETOOLONG;
    }
    memcpy(req.path, resolved_path, plen + 1);

    iris_fs_stat_resp_t resp = {};
    int err = vfs_ipc_call(fs_ch, IRIS_FS_OP_STAT, &req, sizeof(req), &resp, sizeof(resp), nullptr);
    if (err != 0) {
        return err;
    }
    if (statbuf) {
        memset(statbuf, 0, sizeof(*statbuf));
        statbuf->st_ino   = static_cast<ino_t>(resp.ino);
        statbuf->st_size  = static_cast<off_t>(resp.size);
        statbuf->st_mode  = static_cast<mode_t>(resp.mode);
        statbuf->st_nlink = static_cast<nlink_t>(resp.nlink);
    }
    return 0;
}

int sys_clock_get(int clock, time_t *secs, long *nanos) {
    zx_time_t now = 0;
    if (clock == CLOCK_REALTIME && pfn_zx_clock_get) {
        now = pfn_zx_clock_get(ZX_CLOCK_UTC);
    } else {
        now = zx_clock_get_monotonic();
    }
    if (secs) {
        *secs = static_cast<time_t>(now / 1000000000ULL);
    }
    if (nanos) {
        *nanos = static_cast<long>(now % 1000000000ULL);
    }
    return 0;
}

int sys_clock_getres(int clock, time_t *secs, long *nanos) {
    (void)clock;
    if (secs) *secs = 0;
    if (nanos) *nanos = 1;
    return 0;
}

uid_t sys_getuid() {
    return 0;
}

uid_t sys_geteuid() {
    return 0;
}

gid_t sys_getgid() {
    return 0;
}

gid_t sys_getegid() {
    return 0;
}

int sys_setuid(uid_t uid) {
    return (uid == 0) ? 0 : EPERM;
}

int sys_seteuid(uid_t euid) {
    return (euid == 0) ? 0 : EPERM;
}

int sys_setgid(gid_t gid) {
    return (gid == 0) ? 0 : EPERM;
}

int sys_setegid(gid_t egid) {
    return (egid == 0) ? 0 : EPERM;
}

pid_t sys_getpid() {
    zx_handle_t self = zx_process_self();
    if (self != ZX_HANDLE_INVALID) {
        zx_info_handle_basic_t info = {};
        if (zx_object_get_info(self, ZX_INFO_HANDLE_BASIC, &info, sizeof(info), nullptr, nullptr) == ZX_OK) {
            return static_cast<pid_t>(info.koid);
        }
    }
    return 1;
}

pid_t sys_gettid() {
    zx_handle_t self = zx_thread_self();
    if (self != ZX_HANDLE_INVALID) {
        zx_info_handle_basic_t info = {};
        if (zx_object_get_info(self, ZX_INFO_HANDLE_BASIC, &info, sizeof(info), nullptr, nullptr) == ZX_OK) {
            return static_cast<pid_t>(info.koid);
        }
    }
    return sys_getpid();
}

pid_t sys_getppid() {
    return 1;
}

int sys_getpgid(pid_t pid, pid_t *pgid) {
    if (pgid) *pgid = pid ? pid : sys_getpid();
    return 0;
}

int sys_setpgid(pid_t pid, pid_t pgid) {
    (void)pid;
    (void)pgid;
    return 0;
}

int sys_getsid(pid_t pid, pid_t *sid) {
    if (sid) *sid = pid ? pid : sys_getpid();
    return 0;
}

int sys_getgroups(size_t size, gid_t *list, int *ret) {
    if (ret) *ret = 1;
    if (size > 0 && list) {
        list[0] = 0;
    }
    return 0;
}

void sys_yield() {
    zx_nanosleep(0);
}

int sys_sleep(time_t *secs, long *nanos) {
    if (!secs || !nanos) return EINVAL;
    zx_duration_t duration = static_cast<zx_duration_t>(*secs) * 1000000000ULL +
                             static_cast<zx_duration_t>(*nanos);
    zx_nanosleep(zx_deadline_after(duration));
    *secs = 0;
    *nanos = 0;
    return 0;
}

int sys_dup(int fd, int flags, int *newfd) {
    (void)flags;
    iris_fd_entry_t *src = iris_fd_get(fd);
    if (!src || src->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    zx_handle_t new_h = ZX_HANDLE_INVALID;
    if (src->handle != ZX_HANDLE_INVALID) {
        if (src->type == IRIS_FD_CHANNEL || src->type == IRIS_FD_SOCKET) {
            zx_status_t status = zx_handle_duplicate(src->handle, ZX_RIGHT_SAME_RIGHTS, &new_h);
            if (status != ZX_OK) {
                return EIO;
            }
        } else {
            new_h = src->handle;
        }
    }
    int alloc_fd = iris_fd_alloc(new_h, src->type, src->flags);
    if (alloc_fd < 0) {
        if (new_h != ZX_HANDLE_INVALID && (src->type == IRIS_FD_CHANNEL || src->type == IRIS_FD_SOCKET)) {
            zx_handle_close(new_h);
        }
        return EMFILE;
    }
    iris_fd_entry_t *dst = iris_fd_get(alloc_fd);
    if (dst) {
        dst->vfs_handle = src->vfs_handle;
        dst->offset = src->offset;
        dst->flags = src->flags;
        dst->type = src->type;
        dst->handle = new_h;
    }
    if (newfd) *newfd = alloc_fd;
    return 0;
}

int sys_dup2(int fd, int flags, int newfd) {
    if (newfd < 0 || newfd >= IRIS_MAX_FD) {
        return EBADF;
    }
    iris_fd_entry_t *src = iris_fd_get(fd);
    if (!src || src->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (fd == newfd) {
        return 0;
    }
    // Cleanly close newfd if open (invoking VFS close / channel close if needed)
    sys_close(newfd);

    bool dup_owned = (src->type == IRIS_FD_CHANNEL || src->type == IRIS_FD_SOCKET || src->type == IRIS_FD_SHM);
    zx_handle_t new_h = ZX_HANDLE_INVALID;
    if (src->handle != ZX_HANDLE_INVALID) {
        if (dup_owned) {
            zx_status_t status = zx_handle_duplicate(src->handle, ZX_RIGHT_SAME_RIGHTS, &new_h);
            if (status != ZX_OK) {
                return EIO;
            }
        } else {
            new_h = src->handle;
        }
    }
    if (iris_fd_bind(newfd, new_h, src->type, src->flags) != 0) {
        if (new_h != ZX_HANDLE_INVALID && dup_owned) {
            zx_handle_close(new_h);
        }
        return EIO;
    }
    iris_fd_entry_t *dst = iris_fd_get(newfd);
    if (dst) {
        dst->vfs_handle = src->vfs_handle;
        dst->offset     = src->offset;
        dst->shm_size   = src->shm_size;
        dst->flags      = src->flags;
        dst->fd_flags   = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
        dst->type       = src->type;
        dst->handle     = new_h;
    }
    return 0;
}

int sys_fcntl(int fd, int request, va_list args, int *result) {
    iris_fd_entry_t *src = iris_fd_get(fd);
    if (!src || src->type == IRIS_FD_CLOSED) {
        return EBADF;
    }
    if (request == F_GETFD) {
        if (result) *result = src->fd_flags;
        return 0;
    }
    if (request == F_SETFD) {
        int fl = va_arg(args, int);
        src->fd_flags = fl & FD_CLOEXEC;
        return 0;
    }
    if (request == F_GETFL) {
        if (result) *result = src->flags;
        return 0;
    }
    if (request == F_SETFL) {
        int fl = va_arg(args, int);
        src->flags = fl;
        return 0;
    }
    if (request == F_DUPFD || request == F_DUPFD_CLOEXEC) {
        int min_fd = va_arg(args, int);
        if (min_fd < 0 || min_fd >= IRIS_MAX_FD) return EINVAL;
        for (int i = min_fd; i < IRIS_MAX_FD; i++) {
            iris_fd_entry_t *e = iris_fd_get(i);
            if (!e || e->type == IRIS_FD_CLOSED) {
                int err = sys_dup2(fd, 0, i);
                if (err == 0) {
                    if (request == F_DUPFD_CLOEXEC) {
                        iris_fd_entry_t *ne = iris_fd_get(i);
                        if (ne) ne->fd_flags = FD_CLOEXEC;
                    }
                    if (result) *result = i;
                }
                return err;
            }
        }
        return EMFILE;
    }
    return EINVAL;
}

int sys_ioctl(int fd, unsigned long request, void *arg, int *result) {
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) {
        return ENOTTY;
    }
    if (request == 0x5413 /* TIOCGWINSZ */) {
        if (arg) {
            struct winsize *ws = static_cast<struct winsize *>(arg);
            ws->ws_row = 24;
            ws->ws_col = 80;
            ws->ws_xpixel = 0;
            ws->ws_ypixel = 0;
        }
        if (result) *result = 0;
        return 0;
    }
    if (result) *result = 0;
    return 0;
}

int sys_tcgetattr(int fd, struct termios *attr) {
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    if (!attr) return EINVAL;

    memset(attr, 0, sizeof(*attr));
    attr->c_iflag = ICRNL | IXON;
    attr->c_oflag = OPOST | ONLCR;
    attr->c_cflag = CS8 | CREAD;
    attr->c_lflag = ISIG;
    attr->c_cc[VEOF]   = 4;
    attr->c_cc[VINTR]  = 3;
    attr->c_cc[VERASE] = 127;

    iris_pty_mode_t mode_resp = {};
    int err = pty_ipc_call(fe->handle, IRIS_PTY_OP_GET_MODE, nullptr, 0,
                           &mode_resp, sizeof(mode_resp), nullptr);
    if (err == 0) {
        if (mode_resp.flags & IRIS_PTY_MODE_CANONICAL) {
            attr->c_lflag |= ICANON;
        }
        if (mode_resp.flags & IRIS_PTY_MODE_ECHO) {
            attr->c_lflag |= ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE;
        }
    } else {
        attr->c_lflag |= ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE;
    }
    return 0;
}

int sys_tcsetattr(int fd, int optional_actions, const struct termios *attr) {
    (void)optional_actions;
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    if (!attr) return EINVAL;

    uint32_t flags = 0;
    if (attr->c_lflag & ICANON) {
        flags |= IRIS_PTY_MODE_CANONICAL;
    }
    if (attr->c_lflag & ECHO) {
        flags |= IRIS_PTY_MODE_ECHO;
    }

    iris_pty_mode_t mode_req = { flags };
    return pty_ipc_call(fe->handle, IRIS_PTY_OP_SET_MODE,
                        &mode_req, sizeof(mode_req), nullptr, 0, nullptr);
}

int sys_tcflow(int fd, int action) {
    (void)action;
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    return 0;
}

int sys_tcflush(int fd, int queue) {
    (void)queue;
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    return 0;
}

int sys_tcdrain(int fd) {
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    return 0;
}

int sys_ttyname(int fd, char *buf, size_t size) {
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    if (fe->type != IRIS_FD_PTY) return ENOTTY;
    const char name[] = "/dev/pts/0";
    if (size < sizeof(name)) return ERANGE;
    memcpy(buf, name, sizeof(name));
    return 0;
}

int sys_getcwd(char *buffer, size_t size) {
    if (!buffer || size == 0) return EINVAL;
    size_t len = strlen(g_cwd);
    if (len + 1 > size) return ERANGE;
    memcpy(buffer, g_cwd, len + 1);
    return 0;
}

int sys_chdir(const char *path) {
    if (!path) return EINVAL;
    char resolved[256];
    resolve_relative_path(path, resolved, sizeof(resolved));
    struct stat st;
    if (sys_stat(fsfd_target::path, -1, resolved, 0, &st) != 0) {
        return ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return ENOTDIR;
    }
    size_t len = strlen(resolved);
    if (len >= sizeof(g_cwd)) return ENAMETOOLONG;
    memcpy(g_cwd, resolved, len + 1);
    return 0;
}

int sys_fchdir(int fd) {
    iris_fd_entry_t *fe = iris_fd_get(fd);
    if (!fe || fe->type == IRIS_FD_CLOSED) return EBADF;
    return 0;
}

int sys_reboot(int cmd) {
    uint32_t ucmd = static_cast<uint32_t>(cmd);
    uint32_t sys_op = IRIS_SYS_OP_REBOOT;
    uint32_t zx_cmd = ZX_SYSTEM_POWERCTL_REBOOT;
    if (ucmd == RB_POWER_OFF || ucmd == RB_HALT_SYSTEM) {
        sys_op = IRIS_SYS_OP_SHUTDOWN;
        zx_cmd = ZX_SYSTEM_POWERCTL_SHUTDOWN;
    }

    /* Route shutdown/reboot through iris_init so it performs reverse-dependency
     * teardown (fshost sync, crypt key zeroize, driver BTI/PMT unpin) first. */
    zx_handle_t sys_ch = iris_get_system_channel();
    if (sys_ch != ZX_HANDLE_INVALID) {
        iris_msg_hdr_t req = {};
        iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, sys_op, 1, 0);
        if (zx_channel_write(sys_ch, 0, &req, sizeof(req), nullptr, 0) == ZX_OK) {
            zx_signals_t obs = 0;
            zx_object_wait_one(sys_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                               zx_deadline_after(5000000000ULL), &obs);
            return 0;
        }
    }

    sys_sync();
    zx_handle_t rsrc = iris_root_resource();
    zx_system_powerctl_arg_t arg = {};
    if (pfn_zx_system_powerctl && rsrc != ZX_HANDLE_INVALID) {
        pfn_zx_system_powerctl(rsrc, zx_cmd, &arg);
    }
    return 0;
}

int sys_kill(int pid, int sig) {
    if (pid <= 0) {
        return EINVAL;
    }

    /* PID 1 (iris_init) signals for system halt / reboot */
    if (pid == 1) {
        if (sig == SIGTERM || sig == SIGINT) {
            return sys_reboot(RB_AUTOBOOT);
        } else if (sig == SIGUSR1 || sig == SIGUSR2 || sig == 30 /* SIGPWR */) {
            return sys_reboot(RB_POWER_OFF);
        }
    }

    int child_idx = -1;
    for (int i = 0; i < MAX_TRACKED_CHILDREN; i++) {
        if (g_child_table[i].in_use && g_child_table[i].pid == pid) {
            child_idx = i;
            break;
        }
    }

    zx_handle_t proc_handle = ZX_HANDLE_INVALID;
    if (child_idx >= 0) {
        proc_handle = g_child_table[child_idx].handle;
    } else if (pid == sys_getpid()) {
        proc_handle = zx_process_self();
    }

    if (proc_handle == ZX_HANDLE_INVALID) {
        return ESRCH;
    }

    if (sig == 0) {
        zx_signals_t obs = 0;
        zx_status_t st = zx_object_wait_one(proc_handle, ZX_PROCESS_TERMINATED, 0, &obs);
        if (st == ZX_OK && (obs & ZX_PROCESS_TERMINATED)) {
            return ESRCH;
        }
        return 0;
    }

    if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT || sig == SIGHUP || sig == SIGQUIT) {
        if (child_idx >= 0) {
            g_child_table[child_idx].term_sig = sig;
        }
        zx_task_kill(proc_handle);
        return 0;
    }

    return 0;
}

static mode_t g_umask = 022;

int sys_umask(mode_t mode, mode_t *old) {
    if (old) *old = g_umask;
    g_umask = mode & 0777;
    return 0;
}

static sigset_t g_proc_sigmask = {};

int sys_sigprocmask(int how, const sigset_t *__restrict set, sigset_t *__restrict retrieve) {
    if (retrieve) {
        *retrieve = g_proc_sigmask;
    }
    if (set) {
        size_t nwords = sizeof(g_proc_sigmask.sig) / sizeof(unsigned long);
        for (size_t i = 0; i < nwords; i++) {
            if (how == SIG_BLOCK) {
                g_proc_sigmask.sig[i] |= set->sig[i];
            } else if (how == SIG_UNBLOCK) {
                g_proc_sigmask.sig[i] &= ~(set->sig[i]);
            } else if (how == SIG_SETMASK) {
                g_proc_sigmask.sig[i] = set->sig[i];
            }
        }
    }
    return 0;
}

int sys_sigaction(int signum, const struct sigaction *act, struct sigaction *oldact) {
    (void)signum;
    (void)act;
    (void)oldact;
    return 0;
}

int sys_gethostname(char *buffer, size_t bufsize) {
    if (!buffer || bufsize == 0) return EINVAL;
    const char name[] = "irisOS-dev";
    if (bufsize < sizeof(name)) return ENAMETOOLONG;
    memcpy(buffer, name, sizeof(name));
    return 0;
}

int sys_readlink(const char *path, void *buffer, size_t max_size, ssize_t *length) {
    if (!path || !buffer || max_size == 0) return EINVAL;
    const char *target = nullptr;
    if (iris_strcmp(path, "/bin") == 0) {
        target = "/System/Bin";
    } else if (iris_strcmp(path, "/lib") == 0) {
        target = "/System/Libraries";
    }
    if (target) {
        size_t tlen = strlen(target);
        size_t to_copy = (tlen < max_size) ? tlen : max_size;
        memcpy(buffer, target, to_copy);
        if (length) *length = static_cast<ssize_t>(to_copy);
        return 0;
    }

    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;

    char resolved_path[256];
    resolve_relative_path(path, resolved_path, sizeof(resolved_path));

    iris_fs_readlink_req_t req = {};
    size_t plen = strlen(resolved_path);
    if (plen >= sizeof(req.path)) return ENAMETOOLONG;
    memcpy(req.path, resolved_path, plen + 1);

    iris_fs_readlink_resp_t resp = {};
    int err = vfs_ipc_call(fs_ch, IRIS_FS_OP_READLINK, &req, sizeof(req), &resp, sizeof(resp), nullptr);
    if (err != 0) return err;

    size_t tlen = resp.target_len;
    size_t to_copy = (tlen < max_size) ? tlen : max_size;
    memcpy(buffer, resp.target, to_copy);
    if (length) *length = static_cast<ssize_t>(to_copy);
    return 0;
}

int sys_readlinkat(int dirfd, const char *path, void *buffer, size_t max_size, ssize_t *length) {
    (void)dirfd;
    return sys_readlink(path, buffer, max_size, length);
}

void sys_sync() {
    zx_handle_t fs_ch = iris_get_fshost_channel();
    if (fs_ch != ZX_HANDLE_INVALID) {
        vfs_ipc_call(fs_ch, IRIS_FS_OP_SYNC, nullptr, 0, nullptr, 0, nullptr);
    }
}

int sys_fsync(int fd) {
    (void)fd;
    sys_sync();
    return 0;
}

int sys_fdatasync(int fd) {
    (void)fd;
    sys_sync();
    return 0;
}

int sys_syncfs(int fd) {
    (void)fd;
    sys_sync();
    return 0;
}

/* ==============================================================================
 * BSD Sockets Sysdeps (Routed via IRIS_PROTO_NET to Ring 3 iris_netstack)
 * ============================================================================== */

static volatile int g_net_ctrl_lock = 0;
static inline void net_ctrl_lock(void) {
    while (__sync_lock_test_and_set(&g_net_ctrl_lock, 1)) {
        zx_nanosleep(zx_deadline_after(ZX_USEC(50)));
    }
}
static inline void net_ctrl_unlock(void) {
    __sync_lock_release(&g_net_ctrl_lock);
}

static int vfs_ipc_call_with_handle(zx_handle_t ch, uint32_t opcode,
                                    const void* req_payload, uint32_t req_len,
                                    zx_handle_t send_handle) {
    if (ch == ZX_HANDLE_INVALID) {
        if (send_handle != ZX_HANDLE_INVALID) zx_handle_close(send_handle);
        return ENOENT;
    }
    static uint32_t s_unix_txid = 80000;
    uint8_t msg[sizeof(iris_msg_hdr_t) + 256] __attribute__((aligned(8)));
    if (req_len > 256) {
        if (send_handle != ZX_HANDLE_INVALID) zx_handle_close(send_handle);
        return EINVAL;
    }
    iris_msg_hdr_t* hdr = reinterpret_cast<iris_msg_hdr_t*>(msg);
    iris_msg_hdr_init(hdr, IRIS_PROTO_FS, opcode, __sync_add_and_fetch(&s_unix_txid, 1u), req_len);
    if (req_len > 0 && req_payload) memcpy(msg + sizeof(iris_msg_hdr_t), req_payload, req_len);
    uint32_t nh = (send_handle != ZX_HANDLE_INVALID) ? 1u : 0u;
    zx_status_t st = zx_channel_write(ch, 0, msg, static_cast<uint32_t>(sizeof(iris_msg_hdr_t) + req_len),
                                      nh ? &send_handle : nullptr, nh);
    if (st != ZX_OK) return EIO;
    zx_signals_t obs = 0;
    st = zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                            zx_deadline_after(ZX_SEC(5)), &obs);
    if (st != ZX_OK || !(obs & ZX_CHANNEL_READABLE)) return EIO;
    iris_msg_hdr_t rep = {};
    uint32_t ab = 0, ah = 0;
    st = zx_channel_read(ch, 0, &rep, nullptr, sizeof(rep), 0, &ab, &ah);
    if (st != ZX_OK) return EIO;
    if (rep.status == ZX_OK) return 0;
    if (rep.status == ZX_ERR_ALREADY_EXISTS) return EADDRINUSE;
    if (rep.status == ZX_ERR_NOT_FOUND) return ECONNREFUSED;
    if (rep.status == ZX_ERR_NO_MEMORY) return ENOMEM;
    return EINVAL;
}

int sys_socket(int family, int type, int protocol, int *fd) {
    if (!fd) return EINVAL;
    int base_type = type & 0xFF;

    if (family == AF_UNIX) {
        if (base_type != SOCK_STREAM && base_type != SOCK_SEQPACKET) return ESOCKTNOSUPPORT;
        int flags = O_RDWR;
        if (type & SOCK_NONBLOCK) flags |= O_NONBLOCK;
        if (type & SOCK_CLOEXEC)  flags |= O_CLOEXEC;
        int new_fd = iris_fd_alloc(ZX_HANDLE_INVALID, IRIS_FD_UNIX_SOCK, flags);
        if (new_fd < 0) return EMFILE;
        iris_fd_entry_t* e = iris_fd_get(new_fd);
        if (e) {
            e->vfs_handle = 0; /* unbound */
            e->fd_flags   = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
        }
        *fd = new_fd;
        return 0;
    }

    if (family != AF_INET) return EAFNOSUPPORT;
    if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM) return ESOCKTNOSUPPORT;

    zx_handle_t net_ctrl = iris_get_net_channel();
    if (net_ctrl == ZX_HANDLE_INVALID) return ENETDOWN;

    /* Allocate a dedicated per-socket channel so concurrent threads never collide on accept/recv */
    net_ctrl_lock();
    zx_handle_t sock_ch = iris_net_create_client_channel(net_ctrl);
    net_ctrl_unlock();
    if (sock_ch == ZX_HANDLE_INVALID) return ENOMEM;

    iris_net_socket_req_t req = {
        static_cast<uint32_t>(family),
        static_cast<uint32_t>(base_type),
        static_cast<uint32_t>(protocol)
    };
    iris_net_socket_resp_t resp = {};
    int err = iris_sysdep_ipc_call(sock_ch, IRIS_PROTO_NET, IRIS_NET_OP_SOCKET,
                                   &req, sizeof(req), nullptr, 0,
                                   &resp, sizeof(resp), nullptr, nullptr, nullptr);
    if (err != 0 || resp.sock_id == 0) {
        zx_handle_close(sock_ch);
        return (err != 0) ? err : EIO;
    }

    int flags = O_RDWR;
    if (type & SOCK_NONBLOCK) flags |= O_NONBLOCK;
    if (type & SOCK_CLOEXEC)  flags |= O_CLOEXEC;
    int new_fd = iris_fd_alloc(sock_ch, IRIS_FD_NET_SOCKET, flags);
    if (new_fd < 0) {
        iris_net_sock_ctl_req_t creq = { resp.sock_id, 0 };
        iris_sysdep_ipc_call(sock_ch, IRIS_PROTO_NET, IRIS_NET_OP_CLOSE,
                             &creq, sizeof(creq), nullptr, 0,
                             nullptr, 0, nullptr, nullptr, nullptr);
        zx_handle_close(sock_ch);
        return EMFILE;
    }
    iris_fd_entry_t* e = iris_fd_get(new_fd);
    if (e) {
        e->vfs_handle = resp.sock_id;
        e->fd_flags   = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    }
    *fd = new_fd;
    return 0;
}

int sys_socketpair(int domain, int type_and_flags, int proto, int *fds) {
    (void)proto;
    if (!fds) return EFAULT;
    if (domain != AF_UNIX) return EAFNOSUPPORT;
    int base_type = type_and_flags & 0xFF;
    if (base_type != SOCK_STREAM && base_type != SOCK_SEQPACKET) return ESOCKTNOSUPPORT;

    zx_handle_t ep0 = ZX_HANDLE_INVALID, ep1 = ZX_HANDLE_INVALID;
    if (zx_channel_create(0, &ep0, &ep1) != ZX_OK) return ENOMEM;

    int flags = O_RDWR;
    if (type_and_flags & SOCK_NONBLOCK) flags |= O_NONBLOCK;
    if (type_and_flags & SOCK_CLOEXEC)  flags |= O_CLOEXEC;

    int fd0 = iris_fd_alloc(ep0, IRIS_FD_UNIX_SOCK, flags);
    if (fd0 < 0) {
        zx_handle_close(ep0);
        zx_handle_close(ep1);
        return EMFILE;
    }
    int fd1 = iris_fd_alloc(ep1, IRIS_FD_UNIX_SOCK, flags);
    if (fd1 < 0) {
        iris_fd_close(fd0);
        zx_handle_close(ep1);
        return EMFILE;
    }
    iris_fd_entry_t* e0 = iris_fd_get(fd0);
    iris_fd_entry_t* e1 = iris_fd_get(fd1);
    if (e0) { e0->vfs_handle = 2u; e0->fd_flags = (type_and_flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0; }
    if (e1) { e1->vfs_handle = 2u; e1->fd_flags = (type_and_flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0; }
    fds[0] = fd0;
    fds[1] = fd1;
    return 0;
}

int sys_bind(int fd, const struct sockaddr *addr_ptr, socklen_t addr_length) {
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;

    if (e->type == IRIS_FD_UNIX_SOCK) {
        if (!addr_ptr || addr_length < sizeof(sa_family_t) + 2) return EINVAL;
        const struct sockaddr_un* sun = reinterpret_cast<const struct sockaddr_un*>(addr_ptr);
        if (sun->sun_family != AF_UNIX || sun->sun_path[0] == '\0') return EINVAL;
        zx_handle_t fs_ch = iris_get_fshost_channel();
        if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;
        zx_handle_t listen_cli = ZX_HANDLE_INVALID, listen_srv = ZX_HANDLE_INVALID;
        if (zx_channel_create(0, &listen_cli, &listen_srv) != ZX_OK) return ENOMEM;

        iris_fs_unix_req_t req = {};
        iris_strncpy(req.path, sun->sun_path, sizeof(req.path) - 1);
        int err = vfs_ipc_call_with_handle(fs_ch, IRIS_FS_OP_UNIX_BIND, &req, sizeof(req), listen_srv);
        if (err != 0) {
            zx_handle_close(listen_cli);
            return err;
        }
        if (e->handle != ZX_HANDLE_INVALID) zx_handle_close(e->handle);
        e->handle     = listen_cli;
        e->vfs_handle = 1u; /* listening */
        return 0;
    }

    if (!addr_ptr || addr_length < sizeof(struct sockaddr_in)) return EINVAL;
    const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(addr_ptr);
    if (sin->sin_family != AF_INET) return EAFNOSUPPORT;

    iris_net_addr_req_t req = { e->vfs_handle, sin->sin_addr.s_addr, sin->sin_port, 0 };
    return iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_BIND,
                                &req, sizeof(req), nullptr, 0,
                                nullptr, 0, nullptr, nullptr, nullptr);
}

int sys_listen(int fd, int backlog) {
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;
    if (e->type == IRIS_FD_UNIX_SOCK) {
        return (e->handle != ZX_HANDLE_INVALID && e->vfs_handle == 1u) ? 0 : EINVAL;
    }
    iris_net_sock_ctl_req_t req = { e->vfs_handle, (backlog > 0) ? static_cast<uint32_t>(backlog) : 8u };
    return iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_LISTEN,
                                &req, sizeof(req), nullptr, 0,
                                nullptr, 0, nullptr, nullptr, nullptr);
}

int sys_accept(int fd, int *newfd, struct sockaddr *addr_ptr, socklen_t *addr_length, int flags) {
    if (!newfd) return EINVAL;
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;

    if (e->type == IRIS_FD_UNIX_SOCK) {
        if (e->handle == ZX_HANDLE_INVALID || e->vfs_handle != 1u) return EINVAL;
        bool nonblock = ((e->flags & O_NONBLOCK) != 0) || ((flags & SOCK_NONBLOCK) != 0);
        if (!nonblock) {
            zx_signals_t obs = 0;
            zx_status_t wst = zx_object_wait_one(e->handle,
                                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                                 ZX_TIME_INFINITE, &obs);
            if (wst != ZX_OK || !(obs & ZX_CHANNEL_READABLE)) return ECONNABORTED;
        }
        uint32_t tag = 0, ab = 0, ah = 0;
        zx_handle_t peer_ep = ZX_HANDLE_INVALID;
        zx_status_t st = zx_channel_read(e->handle, 0, &tag, &peer_ep, sizeof(tag), 1, &ab, &ah);
        if (st == ZX_ERR_SHOULD_WAIT) return EAGAIN;
        if (st != ZX_OK || ah < 1u || peer_ep == ZX_HANDLE_INVALID) {
            if (peer_ep != ZX_HANDLE_INVALID) zx_handle_close(peer_ep);
            return ECONNABORTED;
        }
        int cflags = O_RDWR;
        if (flags & SOCK_NONBLOCK) cflags |= O_NONBLOCK;
        if (flags & SOCK_CLOEXEC)  cflags |= O_CLOEXEC;
        int cfd = iris_fd_alloc(peer_ep, IRIS_FD_UNIX_SOCK, cflags);
        if (cfd < 0) {
            zx_handle_close(peer_ep);
            return EMFILE;
        }
        iris_fd_entry_t* ce = iris_fd_get(cfd);
        if (ce) {
            ce->vfs_handle = 2u; /* connected */
            ce->fd_flags   = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
        }
        if (addr_ptr && addr_length && *addr_length >= sizeof(sa_family_t)) {
            memset(addr_ptr, 0, *addr_length);
            addr_ptr->sa_family = AF_UNIX;
            *addr_length = sizeof(sa_family_t);
        }
        *newfd = cfd;
        return 0;
    }

    iris_net_accept_req_t req = { e->vfs_handle, static_cast<uint32_t>(flags) };
    iris_net_addr_resp_t resp = {};
    zx_handle_t child_ch = ZX_HANDLE_INVALID;
    int err = iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_ACCEPT,
                                   &req, sizeof(req), nullptr, 0,
                                   &resp, sizeof(resp), nullptr, &child_ch, nullptr);
    if (err != 0) {
        if (child_ch != ZX_HANDLE_INVALID) zx_handle_close(child_ch);
        return err;
    }

    zx_handle_t use_ch = (child_ch != ZX_HANDLE_INVALID) ? child_ch : e->handle;
    int fd_flags = O_RDWR;
    if (flags & SOCK_NONBLOCK) fd_flags |= O_NONBLOCK;
    if (flags & SOCK_CLOEXEC)  fd_flags |= O_CLOEXEC;
    int child_fd = iris_fd_alloc(use_ch, IRIS_FD_NET_SOCKET, fd_flags);
    if (child_fd < 0) {
        iris_net_sock_ctl_req_t creq = { resp.sock_id, 0 };
        iris_sysdep_ipc_call(use_ch, IRIS_PROTO_NET, IRIS_NET_OP_CLOSE,
                             &creq, sizeof(creq), nullptr, 0,
                             nullptr, 0, nullptr, nullptr, nullptr);
        if (child_ch != ZX_HANDLE_INVALID) zx_handle_close(child_ch);
        return EMFILE;
    }
    iris_fd_entry_t* ce = iris_fd_get(child_fd);
    if (ce) {
        ce->vfs_handle = resp.sock_id;
        ce->fd_flags   = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    }

    if (addr_ptr && addr_length && *addr_length >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in* sin = reinterpret_cast<struct sockaddr_in*>(addr_ptr);
        memset(sin, 0, sizeof(*sin));
        sin->sin_family      = AF_INET;
        sin->sin_port        = resp.port;
        sin->sin_addr.s_addr = resp.ipv4_addr;
        *addr_length = sizeof(struct sockaddr_in);
    }
    *newfd = child_fd;
    return 0;
}

int sys_connect(int fd, const struct sockaddr *addr_ptr, socklen_t addr_length) {
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;

    if (e->type == IRIS_FD_UNIX_SOCK) {
        if (!addr_ptr || addr_length < sizeof(sa_family_t) + 2) return EINVAL;
        const struct sockaddr_un* sun = reinterpret_cast<const struct sockaddr_un*>(addr_ptr);
        if (sun->sun_family != AF_UNIX || sun->sun_path[0] == '\0') return EINVAL;
        zx_handle_t fs_ch = iris_get_fshost_channel();
        if (fs_ch == ZX_HANDLE_INVALID) return ENOENT;
        zx_handle_t cli_ep = ZX_HANDLE_INVALID, peer_ep = ZX_HANDLE_INVALID;
        if (zx_channel_create(0, &cli_ep, &peer_ep) != ZX_OK) return ENOMEM;

        iris_fs_unix_req_t req = {};
        iris_strncpy(req.path, sun->sun_path, sizeof(req.path) - 1);
        int err = vfs_ipc_call_with_handle(fs_ch, IRIS_FS_OP_UNIX_CONNECT, &req, sizeof(req), peer_ep);
        if (err != 0) {
            zx_handle_close(cli_ep);
            return err;
        }
        if (e->handle != ZX_HANDLE_INVALID) zx_handle_close(e->handle);
        e->handle     = cli_ep;
        e->vfs_handle = 2u; /* connected */
        return 0;
    }

    if (!addr_ptr || addr_length < sizeof(struct sockaddr_in)) return EINVAL;
    const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(addr_ptr);
    if (sin->sin_family != AF_INET) return EAFNOSUPPORT;

    iris_net_addr_req_t req = { e->vfs_handle, sin->sin_addr.s_addr, sin->sin_port, 0 };
    return iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_CONNECT,
                                &req, sizeof(req), nullptr, 0,
                                nullptr, 0, nullptr, nullptr, nullptr);
}

int sys_msg_send(int fd, const struct msghdr *hdr, int flags, ssize_t *length) {
    if (!hdr || !length) return EINVAL;
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;

    if (e->type == IRIS_FD_UNIX_SOCK) {
        if (e->handle == ZX_HANDLE_INVALID || e->vfs_handle != 2u) return ENOTCONN;
        size_t total = 0;
        for (int i = 0; i < static_cast<int>(hdr->msg_iovlen); ++i) {
            total += hdr->msg_iov[i].iov_len;
        }
        uint32_t chunk = (total > 65536u) ? 65536u : static_cast<uint32_t>(total);
        uint8_t stack_buf[4096];
        zx_handle_t tmp_vmo = ZX_HANDLE_INVALID;
        zx_vaddr_t tmp_va = 0;
        uint8_t* flat = stack_buf;
        if (chunk > sizeof(stack_buf)) {
            if (sysdep_temp_vmo_map(chunk, &tmp_vmo, &tmp_va) != ZX_OK) return ENOMEM;
            flat = reinterpret_cast<uint8_t*>(tmp_va);
        }
        uint32_t off = 0;
        for (int i = 0; i < static_cast<int>(hdr->msg_iovlen) && off < chunk; ++i) {
            size_t take = hdr->msg_iov[i].iov_len;
            if (take > chunk - off) take = chunk - off;
            if (take > 0) {
                memcpy(flat + off, hdr->msg_iov[i].iov_base, take);
                off += static_cast<uint32_t>(take);
            }
        }

        /* Extract SCM_RIGHTS file descriptors and duplicate their underlying Zircon handles */
        zx_handle_t send_hnds[16];
        uint32_t num_hnds = 0;
        if (hdr->msg_control && hdr->msg_controllen >= sizeof(struct cmsghdr)) {
            for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(const_cast<struct msghdr*>(hdr));
                 cmsg != nullptr;
                 cmsg = CMSG_NXTHDR(const_cast<struct msghdr*>(hdr), cmsg)) {
                if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                    size_t data_len = (cmsg->cmsg_len > CMSG_LEN(0)) ? (cmsg->cmsg_len - CMSG_LEN(0)) : 0;
                    size_t n_fds = data_len / sizeof(int);
                    const int* fdp = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                    for (size_t k = 0; k < n_fds && num_hnds < 16u; ++k) {
                        iris_fd_entry_t* fe = iris_fd_get(fdp[k]);
                        if (!fe || fe->type == IRIS_FD_CLOSED || fe->handle == ZX_HANDLE_INVALID) {
                            for (uint32_t j = 0; j < num_hnds; ++j) zx_handle_close(send_hnds[j]);
                            if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, chunk);
                            return EBADF;
                        }
                        zx_handle_t dup = ZX_HANDLE_INVALID;
                        if (zx_handle_duplicate(fe->handle, ZX_RIGHT_SAME_RIGHTS, &dup) != ZX_OK) {
                            for (uint32_t j = 0; j < num_hnds; ++j) zx_handle_close(send_hnds[j]);
                            if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, chunk);
                            return EINVAL;
                        }
                        send_hnds[num_hnds++] = dup;
                    }
                }
            }
        }

        zx_status_t st = zx_channel_write(e->handle, 0, flat, off,
                                          num_hnds ? send_hnds : nullptr, num_hnds);
        if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, chunk);
        if (st != ZX_OK) {
            for (uint32_t j = 0; j < num_hnds; ++j) zx_handle_close(send_hnds[j]);
            return (st == ZX_ERR_PEER_CLOSED) ? EPIPE : EIO;
        }
        *length = static_cast<ssize_t>(off);
        return 0;
    }

    size_t total = 0;
    for (int i = 0; i < static_cast<int>(hdr->msg_iovlen); ++i) {
        total += hdr->msg_iov[i].iov_len;
    }
    if (total == 0) {
        *length = 0;
        return 0;
    }
    uint32_t chunk = (total > 16384u) ? 16384u : static_cast<uint32_t>(total);
    uint8_t stack_buf[4096];
    zx_handle_t tmp_vmo = ZX_HANDLE_INVALID;
    zx_vaddr_t tmp_va = 0;
    uint8_t* flat = stack_buf;
    if (chunk > sizeof(stack_buf)) {
        if (sysdep_temp_vmo_map(chunk, &tmp_vmo, &tmp_va) != ZX_OK) return ENOMEM;
        flat = reinterpret_cast<uint8_t*>(tmp_va);
    }
    uint32_t off = 0;
    for (int i = 0; i < static_cast<int>(hdr->msg_iovlen) && off < chunk; ++i) {
        size_t take = hdr->msg_iov[i].iov_len;
        if (take > chunk - off) take = chunk - off;
        if (take > 0) {
            memcpy(flat + off, hdr->msg_iov[i].iov_base, take);
            off += static_cast<uint32_t>(take);
        }
    }

    iris_net_send_req_t req = {};
    req.sock_id = e->vfs_handle;
    req.len     = off;
    req.flags   = static_cast<uint32_t>(flags);
    if (hdr->msg_name && hdr->msg_namelen >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(hdr->msg_name);
        if (sin->sin_family == AF_INET) {
            req.dst_ipv4 = sin->sin_addr.s_addr;
            req.dst_port = sin->sin_port;
            req.has_dst  = 1;
        }
    }

    iris_net_send_resp_t resp = {};
    int err = iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_SEND,
                                   &req, sizeof(req), flat, off,
                                   &resp, sizeof(resp), nullptr, nullptr, nullptr);
    if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, chunk);
    if (err != 0) return err;
    *length = static_cast<ssize_t>(resp.bytes_sent);
    return 0;
}

int sys_msg_recv(int fd, struct msghdr *hdr, int flags, ssize_t *length) {
    if (!hdr || !length) return EINVAL;
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;

    if (e->type == IRIS_FD_UNIX_SOCK) {
        if (e->handle == ZX_HANDLE_INVALID || e->vfs_handle != 2u) return ENOTCONN;
        bool nonblock = ((e->flags & O_NONBLOCK) != 0) || ((flags & MSG_DONTWAIT) != 0);
        if (!nonblock) {
            zx_signals_t obs = 0;
            zx_status_t wst = zx_object_wait_one(e->handle,
                                                 ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                                 ZX_TIME_INFINITE, &obs);
            if (wst != ZX_OK) return EIO;
            if ((obs & ZX_CHANNEL_PEER_CLOSED) && !(obs & ZX_CHANNEL_READABLE)) {
                hdr->msg_controllen = 0;
                *length = 0;
                return 0;
            }
        }
        size_t total = 0;
        for (int i = 0; i < static_cast<int>(hdr->msg_iovlen); ++i) {
            total += hdr->msg_iov[i].iov_len;
        }
        uint32_t max_bytes = (total > 65536u) ? 65536u : static_cast<uint32_t>(total);
        uint8_t stack_buf[4096];
        zx_handle_t tmp_vmo = ZX_HANDLE_INVALID;
        zx_vaddr_t tmp_va = 0;
        uint8_t* flat = stack_buf;
        if (max_bytes > sizeof(stack_buf)) {
            if (sysdep_temp_vmo_map(max_bytes, &tmp_vmo, &tmp_va) != ZX_OK) return ENOMEM;
            flat = reinterpret_cast<uint8_t*>(tmp_va);
        }
        zx_handle_t rec_hnds[16];
        uint32_t ab = 0, ah = 0;
        zx_status_t st = zx_channel_read(e->handle, 0, flat, rec_hnds, max_bytes, 16, &ab, &ah);
        if (st == ZX_ERR_SHOULD_WAIT) {
            if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, max_bytes);
            return EAGAIN;
        }
        if (st == ZX_ERR_PEER_CLOSED) {
            if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, max_bytes);
            hdr->msg_controllen = 0;
            *length = 0;
            return 0;
        }
        if (st != ZX_OK) {
            if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, max_bytes);
            return EIO;
        }

        uint32_t off = 0;
        for (int i = 0; i < static_cast<int>(hdr->msg_iovlen) && off < ab; ++i) {
            size_t take = hdr->msg_iov[i].iov_len;
            if (take > ab - off) take = ab - off;
            if (take > 0) {
                memcpy(hdr->msg_iov[i].iov_base, flat + off, take);
                off += static_cast<uint32_t>(take);
            }
        }
        if (tmp_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(tmp_vmo, tmp_va, max_bytes);

        /* Convert received Zircon handles into SCM_RIGHTS FDs */
        if (ah > 0 && hdr->msg_control && hdr->msg_controllen >= CMSG_SPACE(sizeof(int))) {
            int rec_fds[16];
            uint32_t n_fds = 0;
            for (uint32_t k = 0; k < ah && k < 16u; ++k) {
                zx_info_handle_basic_t bi = {};
                zx_object_get_info(rec_hnds[k], ZX_INFO_HANDLE_BASIC, &bi, sizeof(bi), nullptr, nullptr);
                iris_fd_type_t ftype = (bi.type == ZX_OBJ_TYPE_VMO) ? IRIS_FD_SHM : IRIS_FD_UNIX_SOCK;
                int cflags = O_RDWR | ((flags & MSG_CMSG_CLOEXEC) ? O_CLOEXEC : 0);
                int nfd = iris_fd_alloc(rec_hnds[k], ftype, cflags);
                if (nfd >= 0) {
                    iris_fd_entry_t* ne = iris_fd_get(nfd);
                    if (ne) {
                        ne->fd_flags = (flags & MSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0;
                        if (ftype == IRIS_FD_SHM) {
                            uint64_t vsz = 0;
                            zx_vmo_get_size(rec_hnds[k], &vsz);
                            ne->shm_size = vsz;
                        } else {
                            ne->vfs_handle = 2u; /* connected */
                        }
                    }
                    rec_fds[n_fds++] = nfd;
                } else {
                    zx_handle_close(rec_hnds[k]);
                }
            }
            if (n_fds > 0) {
                size_t space_needed = CMSG_SPACE(n_fds * sizeof(int));
                if (space_needed <= hdr->msg_controllen) {
                    struct cmsghdr* cmsg = CMSG_FIRSTHDR(hdr);
                    cmsg->cmsg_level = SOL_SOCKET;
                    cmsg->cmsg_type  = SCM_RIGHTS;
                    cmsg->cmsg_len   = CMSG_LEN(n_fds * sizeof(int));
                    memcpy(CMSG_DATA(cmsg), rec_fds, n_fds * sizeof(int));
                    hdr->msg_controllen = static_cast<socklen_t>(space_needed);
                } else {
                    for (uint32_t k = 0; k < n_fds; ++k) iris_fd_close(rec_fds[k]);
                    hdr->msg_controllen = 0;
                    hdr->msg_flags |= MSG_CTRUNC;
                }
            } else {
                hdr->msg_controllen = 0;
            }
        } else {
            for (uint32_t k = 0; k < ah && k < 16u; ++k) {
                if (rec_hnds[k] != ZX_HANDLE_INVALID) zx_handle_close(rec_hnds[k]);
            }
            if (hdr->msg_control) hdr->msg_controllen = 0;
        }
        *length = static_cast<ssize_t>(off);
        return 0;
    }

    size_t total = 0;
    for (int i = 0; i < static_cast<int>(hdr->msg_iovlen); ++i) {
        total += hdr->msg_iov[i].iov_len;
    }
    if (total == 0) {
        *length = 0;
        return 0;
    }
    uint32_t chunk = (total > 16384u) ? 16384u : static_cast<uint32_t>(total);
    iris_net_recv_req_t req = { e->vfs_handle, chunk, static_cast<uint32_t>(flags) };

    uint32_t rep_max = static_cast<uint32_t>(sizeof(iris_net_recv_resp_t)) + chunk;
    uint8_t rep_stack[IRIS_SYSDEP_STACK_LIMIT] __attribute__((aligned(8)));
    zx_handle_t rep_vmo = ZX_HANDLE_INVALID;
    zx_vaddr_t rep_va = 0;
    uint8_t* rep_buf = rep_stack;
    if (rep_max > sizeof(rep_stack)) {
        if (sysdep_temp_vmo_map(rep_max, &rep_vmo, &rep_va) != ZX_OK) return ENOMEM;
        rep_buf = reinterpret_cast<uint8_t*>(rep_va);
    }

    uint32_t act = 0;
    int err = iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_RECV,
                                   &req, sizeof(req), nullptr, 0,
                                   rep_buf, rep_max, &act, nullptr, nullptr);
    if (err != 0) {
        if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
        return err;
    }

    ssize_t got = 0;
    if (act >= sizeof(iris_net_recv_resp_t)) {
        const iris_net_recv_resp_t* resp = reinterpret_cast<const iris_net_recv_resp_t*>(rep_buf);
        uint32_t n = resp->bytes_read;
        if (n > chunk) n = chunk;
        if (hdr->msg_name && hdr->msg_namelen >= sizeof(struct sockaddr_in)) {
            struct sockaddr_in* sin = reinterpret_cast<struct sockaddr_in*>(hdr->msg_name);
            memset(sin, 0, sizeof(*sin));
            sin->sin_family      = AF_INET;
            sin->sin_port        = resp->src_port;
            sin->sin_addr.s_addr = resp->src_ipv4;
            hdr->msg_namelen     = sizeof(struct sockaddr_in);
        }
        if (n > 0 && act >= sizeof(iris_net_recv_resp_t) + n) {
            const uint8_t* src = rep_buf + sizeof(iris_net_recv_resp_t);
            uint32_t off = 0;
            for (int i = 0; i < static_cast<int>(hdr->msg_iovlen) && off < n; ++i) {
                size_t take = hdr->msg_iov[i].iov_len;
                if (take > n - off) take = n - off;
                if (take > 0) {
                    memcpy(hdr->msg_iov[i].iov_base, src + off, take);
                    off += static_cast<uint32_t>(take);
                }
            }
            got = static_cast<ssize_t>(off);
        }
    }
    if (rep_vmo != ZX_HANDLE_INVALID) sysdep_temp_vmo_unmap(rep_vmo, rep_va, rep_max);
    *length = got;
    return 0;
}

int sys_shutdown(int sockfd, int how) {
    iris_fd_entry_t* e = iris_fd_get(sockfd);
    if (!e || e->type != IRIS_FD_NET_SOCKET) return ENOTSOCK;
    iris_net_sock_ctl_req_t req = { e->vfs_handle, static_cast<uint32_t>(how) };
    return iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_SHUTDOWN,
                                &req, sizeof(req), nullptr, 0,
                                nullptr, 0, nullptr, nullptr, nullptr);
}

static int net_query_sockname(int fd, uint32_t peer, struct sockaddr *addr_ptr,
                              socklen_t max_addr_length, socklen_t *actual_length) {
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || e->type != IRIS_FD_NET_SOCKET) return ENOTSOCK;
    iris_net_sockname_req_t req = { e->vfs_handle, peer };
    iris_net_addr_resp_t resp = {};
    int err = iris_sysdep_ipc_call(e->handle, IRIS_PROTO_NET, IRIS_NET_OP_SOCKNAME,
                                   &req, sizeof(req), nullptr, 0,
                                   &resp, sizeof(resp), nullptr, nullptr, nullptr);
    if (err != 0) return err;
    struct sockaddr_in sin = {};
    sin.sin_family      = AF_INET;
    sin.sin_port        = resp.port;
    sin.sin_addr.s_addr = resp.ipv4_addr;
    if (addr_ptr && max_addr_length > 0) {
        socklen_t copy_len = (max_addr_length < sizeof(sin)) ? max_addr_length : sizeof(sin);
        memcpy(addr_ptr, &sin, copy_len);
    }
    if (actual_length) *actual_length = sizeof(sin);
    return 0;
}

int sys_sockname(int fd, struct sockaddr *addr_ptr, socklen_t max_addr_length,
                 socklen_t *actual_length) {
    return net_query_sockname(fd, 0, addr_ptr, max_addr_length, actual_length);
}

int sys_peername(int fd, struct sockaddr *addr_ptr, socklen_t max_addr_length,
                 socklen_t *actual_length) {
    return net_query_sockname(fd, 1, addr_ptr, max_addr_length, actual_length);
}

int sys_setsockopt(int fd, int layer, int number, const void *buffer, socklen_t size) {
    (void)buffer; (void)size;
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || e->type != IRIS_FD_NET_SOCKET) return ENOTSOCK;
    if (layer == SOL_SOCKET && (number == SO_REUSEADDR || number == SO_KEEPALIVE ||
                                number == SO_RCVBUF || number == SO_SNDBUF)) {
        return 0;
    }
    return ENOPROTOOPT;
}

int sys_getsockopt(int fd, int layer, int number, void *__restrict buffer, socklen_t *__restrict size) {
    iris_fd_entry_t* e = iris_fd_get(fd);
    if (!e || (e->type != IRIS_FD_NET_SOCKET && e->type != IRIS_FD_UNIX_SOCK)) return ENOTSOCK;
    if (layer == SOL_SOCKET && number == SO_ERROR && buffer && size && *size >= sizeof(int)) {
        *reinterpret_cast<int*>(buffer) = 0;
        *size = sizeof(int);
        return 0;
    }
    return ENOPROTOOPT;
}

int sys_poll(struct pollfd *fds, nfds_t count, int timeout, int *num_events) {
    if (!num_events) return EINVAL;
    *num_events = 0;
    if (count == 0) {
        if (timeout > 0) {
            zx_nanosleep(zx_deadline_after(static_cast<zx_duration_t>(timeout) * 1000000ULL));
        }
        return 0;
    }
    if (!fds) return EFAULT;

    zx_wait_item_t items[64];
    nfds_t         item_idx[64];
    uint32_t       n_wait = 0;
    int            ready = 0;

    for (nfds_t i = 0; i < count; ++i) {
        fds[i].revents = 0;
        if (fds[i].fd < 0) continue;
        iris_fd_entry_t* e = iris_fd_get(fds[i].fd);
        if (!e || e->type == IRIS_FD_CLOSED) {
            fds[i].revents = POLLNVAL;
            ready++;
            continue;
        }
        if (e->type == IRIS_FD_VFS || e->type == IRIS_FD_SHM || e->type == IRIS_FD_DEBUGLOG) {
            short rev = 0;
            if (fds[i].events & POLLIN)  rev |= POLLIN;
            if (fds[i].events & POLLOUT) rev |= POLLOUT;
            if (rev) {
                fds[i].revents = rev;
                ready++;
            }
            continue;
        }
        if ((e->type == IRIS_FD_UNIX_SOCK || e->type == IRIS_FD_SOCKET) && e->handle != ZX_HANDLE_INVALID) {
            zx_signals_t sigs = 0;
            if (e->type == IRIS_FD_UNIX_SOCK) {
                if (fds[i].events & POLLIN) sigs |= ZX_CHANNEL_READABLE;
                sigs |= ZX_CHANNEL_PEER_CLOSED;
                /* Channels are always writable unless peer closed */
                if ((fds[i].events & POLLOUT) && e->vfs_handle == 2u) {
                    zx_signals_t obs = 0;
                    zx_object_wait_one(e->handle, ZX_CHANNEL_PEER_CLOSED, 0, &obs);
                    if (obs & ZX_CHANNEL_PEER_CLOSED) {
                        fds[i].revents |= POLLHUP;
                    } else {
                        fds[i].revents |= POLLOUT;
                    }
                }
            } else {
                if (fds[i].events & POLLIN)  sigs |= ZX_SOCKET_READABLE;
                if (fds[i].events & POLLOUT) sigs |= ZX_SOCKET_WRITABLE;
                sigs |= ZX_SOCKET_PEER_CLOSED;
            }
            if (fds[i].revents != 0) {
                ready++;
            } else if (n_wait < 64u) {
                items[n_wait].handle  = e->handle;
                items[n_wait].waitfor = sigs;
                items[n_wait].pending = 0;
                item_idx[n_wait]      = i;
                n_wait++;
            }
            continue;
        }
        if (e->type == IRIS_FD_PTY || e->type == IRIS_FD_NET_SOCKET) {
            if (fds[i].events & POLLOUT) {
                fds[i].revents |= POLLOUT;
                ready++;
            }
        }
    }

    if (n_wait > 0) {
        zx_time_t deadline = (ready > 0 || timeout == 0)
                                 ? 0
                                 : ((timeout < 0)
                                        ? ZX_TIME_INFINITE
                                        : zx_deadline_after(static_cast<zx_duration_t>(timeout) * 1000000ULL));
        zx_status_t wst = zx_object_wait_many(items, n_wait, deadline);
        if (wst == ZX_OK) {
            for (uint32_t w = 0; w < n_wait; ++w) {
                nfds_t fi = item_idx[w];
                iris_fd_entry_t* e = iris_fd_get(fds[fi].fd);
                if (!e) continue;
                short rev = 0;
                if (e->type == IRIS_FD_UNIX_SOCK) {
                    if (items[w].pending & ZX_CHANNEL_READABLE)    rev |= POLLIN;
                    if (items[w].pending & ZX_CHANNEL_PEER_CLOSED) rev |= POLLHUP;
                } else if (e->type == IRIS_FD_SOCKET) {
                    if (items[w].pending & ZX_SOCKET_READABLE)     rev |= POLLIN;
                    if (items[w].pending & ZX_SOCKET_WRITABLE)     rev |= POLLOUT;
                    if (items[w].pending & ZX_SOCKET_PEER_CLOSED)  rev |= POLLHUP;
                }
                if (rev) {
                    fds[fi].revents |= rev;
                    ready++;
                }
            }
        }
    }

    *num_events = ready;
    return 0;
}

int sys_ppoll(struct pollfd *fds, int nfds, const struct timespec *timeout,
              const sigset_t *sigmask, int *num_events) {
    (void)sigmask;
    int timeout_ms = -1;
    if (timeout) {
        timeout_ms = static_cast<int>(timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000);
    }
    return sys_poll(fds, static_cast<nfds_t>(nfds), timeout_ms, num_events);
}

} // namespace mlibc

extern "C" void sys_sync(void) {
    mlibc::sys_sync();
}

extern "C" int sys_fsync(int fd) {
    return mlibc::sys_fsync(fd);
}

extern "C" int sys_fdatasync(int fd) {
    return mlibc::sys_fdatasync(fd);
}

extern "C" int sys_syncfs(int fd) {
    return mlibc::sys_syncfs(fd);
}

extern "C" int sys_reboot(int cmd) {
    return mlibc::sys_reboot(cmd);
}
