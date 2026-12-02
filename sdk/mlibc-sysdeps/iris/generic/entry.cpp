/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/mlibc-sysdeps/iris/generic/entry.cpp
 * Purpose: C runtime initialization and main() invocation for irisOS processes.
 *
 * Licensing: MIT License. Permissive Zone 1 sysdeps source.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <bits/ensure.h>
#include <mlibc/tcb.hpp>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/elf/startup.h>

#include <zircon/types.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>
#include <string.h>

#ifndef PA_FD
#define PA_FD 0x30u
#endif
#ifndef PA_NS_DIR
#define PA_NS_DIR 0x20u
#endif

#include <iris/fd_table.h>

extern "C" void iris_vdso_init(uintptr_t base);
extern "C" void iris_init_startup_handles(size_t nhandles, const zx_handle_t handles[], const uint32_t handle_info[]);
extern "C" void iris_set_debuglog(zx_handle_t handle);
extern "C" zx_handle_t iris_get_debuglog(void);
extern "C" void iris_set_vdso_vmo(zx_handle_t handle);
extern "C" void iris_set_bootfs_vmo(zx_handle_t handle);
extern "C" void iris_set_root_resource(zx_handle_t handle);
extern "C" void iris_set_fshost_channel(zx_handle_t handle);
extern "C" void iris_set_pty_channel(zx_handle_t handle);
extern "C" zx_handle_t iris_get_pty_channel(void);
extern "C" void iris_set_compositor_channel(zx_handle_t handle);
extern "C" void iris_set_system_channel(zx_handle_t handle);
extern "C" void iris_set_net_channel(zx_handle_t handle);
extern "C" zx_handle_t iris_get_compositor_channel(void);
extern "C" void iris_set_cwd(const char* path);
extern "C" void iris_set_process_handles(zx_handle_t proc, zx_handle_t thrd, zx_handle_t vmar, zx_handle_t job);

extern "C" [[gnu::weak]] void __dlapi_enter(uintptr_t *);
extern "C" [[gnu::weak]] uintptr_t *entryStack;

#include <elf.h>

extern char **environ;

extern "C" __attribute__((weak, visibility("hidden"))) char __ehdr_start[];
extern "C" __attribute__((weak, visibility("hidden"))) Elf64_Dyn _DYNAMIC[];
extern "C" __attribute__((weak, visibility("hidden"))) void (*__init_array_start[])(void);
extern "C" __attribute__((weak, visibility("hidden"))) void (*__init_array_end[])(void);

static void self_relocate() {
    uintptr_t base = reinterpret_cast<uintptr_t>(__ehdr_start);
    if (!base || reinterpret_cast<uintptr_t>(_DYNAMIC) == 0)
        return;

    const Elf64_Dyn* dyn = _DYNAMIC;
    const Elf64_Rela* rela = nullptr;
    size_t relasz = 0;
    size_t relaent = sizeof(Elf64_Rela);

    for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_RELA) {
            rela = reinterpret_cast<const Elf64_Rela*>(base + d->d_un.d_ptr);
        } else if (d->d_tag == DT_RELASZ) {
            relasz = d->d_un.d_val;
        } else if (d->d_tag == DT_RELAENT) {
            relaent = d->d_un.d_val;
        }
    }

    if (rela && relasz > 0) {
        size_t count = relasz / relaent;
        for (size_t i = 0; i < count; i++) {
            const Elf64_Rela* r = reinterpret_cast<const Elf64_Rela*>(
                reinterpret_cast<const uint8_t*>(rela) + i * relaent);
            uint32_t type = static_cast<uint32_t>(r->r_info & 0xffffffff);
#if defined(__x86_64__)
            if (type == 8 /* R_X86_64_RELATIVE */) {
                uint64_t* target = reinterpret_cast<uint64_t*>(base + r->r_offset);
                *target = base + r->r_addend;
            }
#elif defined(__aarch64__)
            if (type == 1027 /* R_AARCH64_RELATIVE */) {
                uint64_t* target = reinterpret_cast<uint64_t*>(base + r->r_offset);
                *target = base + r->r_addend;
            }
#endif
        }
    }
}

static void run_init_array() {
    if (reinterpret_cast<uintptr_t>(__init_array_start) == 0 ||
        reinterpret_cast<uintptr_t>(__init_array_end) == 0)
        return;
    size_t count = __init_array_end - __init_array_start;
    for (size_t i = 0; i < count; i++) {
        if (__init_array_start[i]) {
            __init_array_start[i]();
        }
    }
}

/**
 * @brief Primary irisOS C runtime entry point.
 *
 * Invoked by crt1.S (_start) with register arguments provided by zx_process_start():
 *  - start_arg: Channel capability handle containing the zx_proc_args_t bootstrap message.
 *  - vdso_base: Virtual address where the kernel mapped the vDSO (libzircon.so).
 *  - main_fn:   Function pointer to user application's main().
 */
extern "C" [[noreturn]] void __iris_start(void* start_arg, void* vdso_base, int (*main_fn)(int argc, char *argv[], char *env[])) {
    /* 0. Self-relocate static-PIE binary if loaded at a non-zero base */
    self_relocate();

    /* 1. Initialize vDSO dynamic system call dispatch from mapped libzircon.so */
    if (vdso_base != nullptr) {
        iris_vdso_init(reinterpret_cast<uintptr_t>(vdso_base));
    }

    /* 2. Process bootstrap channel if valid */
    int argc = 1;
    static char app_name[] = "sh";
    static char* default_argv[] = { app_name, nullptr };
    char** argv = default_argv;

    static char parsed_argv_buf[2048];
    static char* parsed_argv[64];
    static char parsed_env_buf[2048];
    static char* parsed_env[64];

    static char* default_env[] = { nullptr };
    if (!environ) {
        environ = default_env;
    }

    zx_handle_t bstrap = static_cast<zx_handle_t>(reinterpret_cast<uintptr_t>(start_arg));
    /* A valid handle is non-zero and fits in 32 bits (unlike user virtual stack pointers) */
    if (bstrap != ZX_HANDLE_INVALID && (reinterpret_cast<uintptr_t>(start_arg) < 0x100000000ULL)) {
        alignas(8) uint8_t msg_buf[4096];
        zx_handle_t handles[64];
        uint32_t act_bytes = 0;
        uint32_t act_handles = 0;

        zx_status_t status = zx_channel_read(
            bstrap, 0, msg_buf, handles, sizeof(msg_buf),
            64, &act_bytes, &act_handles);

        if (status == ZX_OK && act_bytes >= sizeof(zx_proc_args_t)) {
            const zx_proc_args_t* pargs = reinterpret_cast<const zx_proc_args_t*>(msg_buf);
            if (pargs->protocol == ZX_PROCARGS_PROTOCOL && pargs->version == ZX_PROCARGS_VERSION) {
                /* Unpack command line argument strings */
                if (pargs->args_off != 0 && pargs->args_num > 0 && pargs->args_off < act_bytes) {
                    uint32_t num = pargs->args_num;
                    if (num > 63) num = 63;
                    const char* p = reinterpret_cast<const char*>(msg_buf + pargs->args_off);
                    const char* end = reinterpret_cast<const char*>(msg_buf + act_bytes);
                    char* dst = parsed_argv_buf;
                    char* dst_end = parsed_argv_buf + sizeof(parsed_argv_buf);
                    uint32_t a = 0;
                    while (a < num && p < end) {
                        size_t slen = 0;
                        while (p + slen < end && p[slen] != '\0') {
                            slen++;
                        }
                        if (p + slen >= end) break;
                        slen++; // include null terminator
                        if (dst + slen >= dst_end) break;
                        parsed_argv[a] = dst;
                        memcpy(dst, p, slen);
                        dst += slen;
                        p += slen;
                        a++;
                    }
                    if (a > 0) {
                        parsed_argv[a] = nullptr;
                        argc = static_cast<int>(a);
                        argv = parsed_argv;
                    } else {
                        argc = 1;
                        argv = default_argv;
                    }
                } else {
                    argc = 1;
                    argv = default_argv;
                }

                /* Unpack environment strings */
                if (pargs->environ_off != 0 && pargs->environ_num > 0 && pargs->environ_off < act_bytes) {
                    uint32_t num = pargs->environ_num;
                    if (num > 63) num = 63;
                    const char* p = reinterpret_cast<const char*>(msg_buf + pargs->environ_off);
                    const char* end = reinterpret_cast<const char*>(msg_buf + act_bytes);
                    char* dst = parsed_env_buf;
                    char* dst_end = parsed_env_buf + sizeof(parsed_env_buf);
                    uint32_t e = 0;
                    while (e < num && p < end) {
                        size_t slen = 0;
                        while (p + slen < end && p[slen] != '\0') {
                            slen++;
                        }
                        if (p + slen >= end) break;
                        slen++; // include null terminator
                        if (dst + slen >= dst_end) break;
                        parsed_env[e] = dst;
                        memcpy(dst, p, slen);
                        dst += slen;
                        p += slen;
                        e++;
                    }
                    if (e > 0) {
                        parsed_env[e] = nullptr;
                        environ = parsed_env;

                        /* Extract PWD to initialize current working directory */
                        for (uint32_t i = 0; i < e; i++) {
                            if (strncmp(parsed_env[i], "PWD=", 4) == 0) {
                                iris_set_cwd(parsed_env[i] + 4);
                                break;
                            }
                        }
                    }
                }

                const uint32_t* info_table = reinterpret_cast<const uint32_t*>(msg_buf + pargs->handle_info_off);
                iris_init_startup_handles(act_handles, handles, info_table);

                zx_handle_t proc_self = ZX_HANDLE_INVALID;
                zx_handle_t thrd_self = ZX_HANDLE_INVALID;
                zx_handle_t vmar_root = ZX_HANDLE_INVALID;
                zx_handle_t job_def   = ZX_HANDLE_INVALID;

                iris_fd_table_init();

                bool has_ns_dir = false;
                bool has_user0_2 = false;
                for (uint32_t i = 0; i < act_handles; i++) {
                    if (info_table[i] == PA_HND(PA_NS_DIR, 0)) {
                        has_ns_dir = true;
                    } else if (info_table[i] == PA_HND(PA_USER0, 2)) {
                        has_user0_2 = true;
                    }
                }

                /* First pass: extract system capabilities */
                for (uint32_t i = 0; i < act_handles; i++) {
                    uint32_t info = info_table[i];
                    zx_handle_t h = handles[i];

                    if (info == PA_HND(PA_FDIO_LOGGER, 0)) {
                        iris_set_debuglog(h);
                    } else if (info == PA_HND(PA_PROC_SELF, 0)) {
                        proc_self = h;
                    } else if (info == PA_HND(PA_THREAD_SELF, 0)) {
                        thrd_self = h;
                    } else if (info == PA_HND(PA_VMAR_ROOT, 0)) {
                        vmar_root = h;
                    } else if (info == PA_HND(PA_JOB_DEFAULT, 0)) {
                        job_def = h;
                    } else if (info == PA_HND(PA_VMO_VDSO, 0)) {
                        iris_set_vdso_vmo(h);
                    } else if (info == PA_HND(PA_VMO_BOOTFS, 0)) {
                        iris_set_bootfs_vmo(h);
                    } else if (info == PA_HND(PA_RESOURCE, 0)) {
                        iris_set_root_resource(h);
                    } else if (info == PA_HND(PA_NS_DIR, 0)) {
                        iris_set_fshost_channel(h);
                    } else if (info == PA_HND(PA_USER0, 0)) {
                        if (has_ns_dir && !has_user0_2) {
                            iris_set_pty_channel(h);
                        }
                    } else if (info == PA_HND(PA_USER0, 1)) {
                        if (has_ns_dir) {
                            iris_set_compositor_channel(h);
                        }
                    } else if (info == PA_HND(PA_USER2, 1)) {
                        iris_set_system_channel(h);
                    } else if (info == PA_HND(PA_USER2, 2)) {
                        iris_set_net_channel(h);
                    }
                }

                zx_koid_t pty_koid = 0;
                zx_handle_t pty_ch = iris_get_pty_channel();
                if (pty_ch != ZX_HANDLE_INVALID) {
                    zx_info_handle_basic_t pb = {};
                    if (zx_object_get_info(pty_ch, ZX_INFO_HANDLE_BASIC, &pb, sizeof(pb), nullptr, nullptr) == ZX_OK) {
                        pty_koid = pb.koid;
                    }
                }

                /* Second pass: bind file descriptors */
                bool fd_explicitly_bound[3] = { false, false, false };
                for (uint32_t i = 0; i < act_handles; i++) {
                    uint32_t info = info_table[i];
                    zx_handle_t h = handles[i];
                    uint32_t htype = PA_HND_TYPE(info);

                    if (htype == PA_FD) {
                        int target_fd = static_cast<int>(PA_HND_ARG(info));
                        if (target_fd >= 0 && target_fd < 3) {
                            fd_explicitly_bound[target_fd] = true;
                        }
                        iris_fd_type_t ftype = IRIS_FD_CHANNEL;
                        zx_info_handle_basic_t basic = {};
                        zx_status_t st = zx_object_get_info(h, ZX_INFO_HANDLE_BASIC, &basic, sizeof(basic), nullptr, nullptr);
                        if (st == ZX_OK) {
                            if (basic.type == ZX_OBJ_TYPE_LOG) {
                                ftype = IRIS_FD_DEBUGLOG;
                                if (iris_get_debuglog() == ZX_HANDLE_INVALID) {
                                    iris_set_debuglog(h);
                                }
                            } else if (basic.type == ZX_OBJ_TYPE_CHANNEL) {
                                if (target_fd < 3 || (pty_koid != 0 && basic.koid == pty_koid)) {
                                    ftype = IRIS_FD_PTY;
                                    if (iris_get_pty_channel() == ZX_HANDLE_INVALID) {
                                        iris_set_pty_channel(h);
                                    }
                                } else {
                                    ftype = IRIS_FD_CHANNEL;
                                }
                            } else if (basic.type == ZX_OBJ_TYPE_SOCKET) {
                                ftype = IRIS_FD_SOCKET;
                            }
                        }
                        iris_fd_bind(target_fd, h, ftype, (target_fd == 0) ? O_RDONLY : O_WRONLY);
                    }
                }

                /* Initialize standard streams (0, 1, 2) if not explicitly bound */
                zx_handle_t log_h = iris_get_debuglog();
                for (int fd = 0; fd < 3; fd++) {
                    if (!fd_explicitly_bound[fd]) {
                        if (pty_ch != ZX_HANDLE_INVALID) {
                            iris_fd_bind(fd, pty_ch, IRIS_FD_PTY, (fd == 0) ? O_RDONLY : O_WRONLY);
                        } else if (log_h != ZX_HANDLE_INVALID) {
                            iris_fd_bind(fd, log_h, IRIS_FD_DEBUGLOG, (fd == 0) ? O_RDONLY : O_WRONLY);
                        }
                    }
                }
                iris_set_process_handles(proc_self, thrd_self, vmar_root, job_def);
            }
        }
        zx_handle_close(bstrap);
    }

    /* 3. Setup initial thread control block (TCB) and static TLS area */
    constexpr size_t STATIC_TLS_SIZE = 4096;

#if defined(__x86_64__)
    // Variant II: [ TLS data (STATIC_TLS_SIZE) ] [ Tcb ]
    struct alignas(64) InitialThreadStorage {
        uint8_t tls_data[STATIC_TLS_SIZE];
        Tcb tcb;
    };
    static InitialThreadStorage initial_storage;
    Tcb* init_tcb = &initial_storage.tcb;
#elif defined(__aarch64__)
    // Variant I: [ Tcb ] [ 16 bytes reserved ] [ TLS data (STATIC_TLS_SIZE) ]
    struct alignas(64) InitialThreadStorage {
        Tcb tcb;
        uint8_t reserved[16];
        uint8_t tls_data[STATIC_TLS_SIZE];
    };
    static InitialThreadStorage initial_storage;
    Tcb* init_tcb = &initial_storage.tcb;
#else
    static Tcb initial_tcb;
    Tcb* init_tcb = &initial_tcb;
#endif

    init_tcb->selfPointer = init_tcb;
    init_tcb->tid = 1;

    /* Initialize static TLS data from PT_TLS if present in ELF header */
    uintptr_t base_addr = reinterpret_cast<uintptr_t>(__ehdr_start);
    if (base_addr) {
        const Elf64_Ehdr* ehdr = reinterpret_cast<const Elf64_Ehdr*>(base_addr);
        if (ehdr->e_ident[0] == 0x7f && ehdr->e_ident[1] == 'E' &&
            ehdr->e_ident[2] == 'L' && ehdr->e_ident[3] == 'F' && ehdr->e_phoff != 0) {
            const Elf64_Phdr* phdr = reinterpret_cast<const Elf64_Phdr*>(base_addr + ehdr->e_phoff);
            for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
                if (phdr[i].p_type == 7 /* PT_TLS */) {
                    uintptr_t tls_src = base_addr + phdr[i].p_vaddr;
                    size_t filesz = phdr[i].p_filesz;
                    size_t memsz = phdr[i].p_memsz;
                    if (filesz > STATIC_TLS_SIZE) filesz = STATIC_TLS_SIZE;
                    if (memsz > STATIC_TLS_SIZE) memsz = STATIC_TLS_SIZE;
#if defined(__x86_64__)
                    void* tls_dst = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(init_tcb) - memsz);
                    if (filesz > 0) memcpy(tls_dst, reinterpret_cast<const void*>(tls_src), filesz);
                    if (memsz > filesz) memset(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(tls_dst) + filesz), 0, memsz - filesz);
#elif defined(__aarch64__)
                    void* tls_dst = initial_storage.tls_data;
                    if (filesz > 0) memcpy(tls_dst, reinterpret_cast<const void*>(tls_src), filesz);
                    if (memsz > filesz) memset(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(tls_dst) + filesz), 0, memsz - filesz);
#endif
                    break;
                }
            }
        }
    }

    mlibc::sys_tcb_set(init_tcb);

    /* 4. Construct initial ELF execution stack for mlibc runtime */
    alignas(16) static uintptr_t exec_stack[128];
    size_t si = 0;
    exec_stack[si++] = static_cast<uintptr_t>(argc);
    for (int i = 0; i < argc; i++) {
        exec_stack[si++] = reinterpret_cast<uintptr_t>(argv[i]);
    }
    exec_stack[si++] = 0; // Terminate argv

    // Environment vector
    if (environ && environ[0] != nullptr) {
        for (size_t i = 0; environ[i] != nullptr; i++) {
            exec_stack[si++] = reinterpret_cast<uintptr_t>(environ[i]);
        }
    }
    exec_stack[si++] = 0; // Terminate envp (envp[0] = NULL)

    // Auxiliary vector (Elf64_auxv_t: a_type, a_val):
    exec_stack[si++] = 6;     // AT_PAGESZ
    exec_stack[si++] = 4096;  // 4096
    exec_stack[si++] = 0;     // AT_NULL
    exec_stack[si++] = 0;     // 0

    // Set entryStack before global initializers run so init_libc() does not fault
    if (&entryStack) {
        entryStack = exec_stack;
    }
    bool dyn_loaded = false;
    if (reinterpret_cast<uintptr_t>(_DYNAMIC) != 0) {
        for (const Elf64_Dyn* d = _DYNAMIC; d->d_tag != DT_NULL; ++d) {
            if (d->d_tag == DT_NEEDED) {
                dyn_loaded = true;
                break;
            }
        }
    }
    if (dyn_loaded) {
        /* init already mapped and relocated this executable and all DT_NEEDED shared libraries.
         * Initialize the main thread TCB directly so mlibc's static-PIE rtld does not re-link. */
        static Tcb main_tcb{};
        main_tcb.selfPointer = &main_tcb;
        main_tcb.tid = 1;
        mlibc::sys_tcb_set(&main_tcb);
#if defined(MLIBC_STATIC_BUILD) && MLIBC_STATIC_BUILD
        mlibc::tcb_available_flag = true;
#endif
    } else if (__dlapi_enter) {
        __dlapi_enter(exec_stack);
    }

    mlibc::entry_stack.argc = argc;
    mlibc::entry_stack.argv = argv;
    mlibc::entry_stack.envp = environ;
    mlibc::set_startup_data(argc, argv, environ);

    /* 5. Execute global initializers / C++ constructors (.init_array) */
    run_init_array();

    /* 6. Execute application entry point */
    int result = main_fn(argc, argv, environ);

    /* 7. Clean process termination */
    fflush(nullptr);
    mlibc::sys_exit(result);
}

/**
 * Compatibility fallback for standard mlibc __mlibc_entry.
 */
extern "C" void __mlibc_entry(uintptr_t *entry_stack, int (*main_fn)(int argc, char *argv[], char *env[])) {
    if (&entryStack && entry_stack) {
        entryStack = entry_stack;
    }
    if (__dlapi_enter && entry_stack) {
        __dlapi_enter(entry_stack);
    }
    if (entry_stack) {
        mlibc::parse_exec_stack(entry_stack, &mlibc::entry_stack);
        mlibc::set_startup_data(mlibc::entry_stack.argc, mlibc::entry_stack.argv, mlibc::entry_stack.envp);
    }
    __iris_start(nullptr, nullptr, main_fn);
}
