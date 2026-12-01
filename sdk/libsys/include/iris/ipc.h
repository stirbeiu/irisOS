/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libsys/include/iris/ipc.h
 * Purpose: 24-byte C-ABI IPC wire protocol header and protocol constants.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK header.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef IRIS_IPC_H_
#define IRIS_IPC_H_

/**
 * @file ipc.h
 * @brief 24-byte C-ABI IPC Wire Protocol for irisOS.
 *
 * ARCHITECTURAL DESIGN & SUBSYSTEM COMMUNICATION:
 *  Per Section 4.5 of AGENTS.md, all inter-process communication across Ring 3
 *  processes in irisOS (servers, client libraries, drivers, and user applications)
 *  is conducted over raw Zircon channels (`zx_channel_*`) structured by a standard
 *  24-byte C-ABI header (`iris_msg_hdr_t`).
 *
 *  Upper-layer Google Fuchsia frameworks (FIDL, Scenic, Component Manager) are
 *  strictly excluded. Instead, this wire protocol provides lightweight, deterministic,
 *  zero-copy-capable message passing across user-space boundaries.
 *
 * WIRE FORMAT SPECIFICATION:
 *  +-------------------------------------------------------------------------+
 *  | Offset | Field        | Type     | Description                          |
 *  +-------------------------------------------------------------------------+
 *  | 0x00   | magic        | uint32_t | Must be IRIS_IPC_MAGIC ('IRIS')       |
 *  | 0x04   | protocol     | uint32_t | Subsystem protocol ID (IRIS_PROTO_*) |
 *  | 0x08   | opcode       | uint32_t | Command or event opcode              |
 *  | 0x0C   | txid         | uint32_t | Transaction ID (request/reply match) |
 *  | 0x10   | status       | int32_t  | zx_status_t (ZX_OK or ZX_ERR_*)      |
 *  | 0x14   | payload_len  | uint32_t | Trailing payload size in bytes       |
 *  +-------------------------------------------------------------------------+
 *  Total Header Size: 24 bytes (strictly enforced via _Static_assert).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zircon/types.h>
#include <zircon/errors.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==============================================================================
 * Magic Number & Buffer Limits
 * ============================================================================== */

/**
 * @brief Wire protocol magic identifier: ASCII 'IRIS' (0x49524953).
 */
#define IRIS_IPC_MAGIC 0x49524953u

/**
 * @brief Maximum message payload permitted on a standard Zircon channel (64 KB).
 */
#define IRIS_IPC_MAX_MSG_BYTES 65536u

/**
 * @brief Maximum capability handles transferred per IPC transaction.
 */
#define IRIS_IPC_MAX_HANDLES 64u

/**
 * @brief Maximum payload length trailing the 24-byte header in a single message.
 */
#define IRIS_IPC_MAX_PAYLOAD (IRIS_IPC_MAX_MSG_BYTES - sizeof(iris_msg_hdr_t))

/* ==============================================================================
 * 24-Byte Packed C-ABI Wire Header
 * ============================================================================== */

#pragma pack(push, 4)
/**
 * @brief Standard 24-byte IPC wire protocol header for all irisOS messages.
 */
typedef struct iris_msg_hdr {
    uint32_t magic;       /**< Magic identifier; must equal IRIS_IPC_MAGIC. */
    uint32_t protocol;    /**< Subsystem protocol identifier (IRIS_PROTO_*). */
    uint32_t opcode;      /**< Protocol-specific command or event opcode. */
    uint32_t txid;        /**< Transaction ID for pairing requests with responses. */
    int32_t  status;      /**< Return status (zx_status_t: ZX_OK or negative error). */
    uint32_t payload_len; /**< Byte length of the trailing payload data. */
} iris_msg_hdr_t;
#pragma pack(pop)

/* Compile-time verification of header ABI guarantee */
_Static_assert(sizeof(iris_msg_hdr_t) == 24, "iris_msg_hdr_t ABI broken: must be exactly 24 bytes");

/* ==============================================================================
 * Subsystem Protocol Identifiers (protocol)
 * ============================================================================== */

#define IRIS_PROTO_SYSTEM     0x0001u /**< Core lifecycle, ping/pong, heartbeat, shutdown */
#define IRIS_PROTO_FS         0x0002u /**< VFS mount router & filesystem operations (iris_fshost) */
#define IRIS_PROTO_CRYPT      0x0003u /**< Block-level AES-256-XTS encryption proxy (iris_crypt) */
#define IRIS_PROTO_COMPOSITOR 0x0004u /**< Zero-copy VMO window compositor (iris_compositor) */
#define IRIS_PROTO_PTY        0x0005u /**< Pseudo-terminal server & signal routing (iris_pty) */
#define IRIS_PROTO_DRIVER     0x0006u /**< Hardware driver control & device enumeration */
#define IRIS_PROTO_NET        0x0007u /**< Ring 3 TCP/IP stack & BSD sockets (iris_netstack) */

/* ==============================================================================
 * Standard Subsystem Opcodes (opcode)
 * ============================================================================== */

/**
 * @brief System Protocol Opcodes (IRIS_PROTO_SYSTEM)
 */
#define IRIS_SYS_OP_PING         0x0001u /**< Ping echo request; server replies with PONG */
#define IRIS_SYS_OP_PONG         0x0002u /**< Pong response containing server timestamp */
#define IRIS_SYS_OP_SHUTDOWN     0x0003u /**< Request clean system poweroff */
#define IRIS_SYS_OP_REBOOT       0x0004u /**< Request system restart */
#define IRIS_SYS_OP_GET_VERSION   0x0005u /**< Query irisOS kernel & server version info */
#define IRIS_SYS_OP_HEARTBEAT     0x0006u /**< Watchdog heartbeat ping */
#define IRIS_SYS_OP_SESSION_LOGIN 0x0007u /**< Notify iris_init that user session authenticated (optional PA_USER0(1) compositor client handle) */
#define IRIS_SYS_OP_SESSION_LOGOUT 0x0008u/**< Request iris_init to close session apps and return to login */
#define IRIS_SYS_OP_SPAWN_APP    0x0009u /**< Request init to spawn a session app inside session_job (optional PA_USER0(1) compositor client handle) */
#define IRIS_SYS_OP_LIST_APPS    0x000Au /**< Query running user applications tracked by init */
#define IRIS_SYS_OP_KILL_APP     0x000Bu /**< Terminate a running application by PID */
#define IRIS_SYS_OP_GET_MEM_STATS 0x000Cu/**< Query kernel physical memory statistics (total/free/low threshold) */
#define IRIS_SYS_OP_LOG           0x000Du/**< Fire-and-forget structured status/log report from daemon/driver to init */
#define IRIS_SYS_OP_GET_CPU_STATS 0x000Eu/**< Query real-time Zircon CPU core count, idle time, uptime, and scheduler counters */
#define IRIS_SYS_OP_SWITCH_USER   0x000Fu/**< Show login screen while keeping all active user sessions alive */
#define IRIS_SYS_OP_LIST_SESSIONS 0x0010u/**< List all currently signed-in concurrent user sessions */
#define IRIS_SYS_OP_OPEN_CLIENT   0x0012u/**< Ask init for a fresh system-control client channel (returned as reply handle 0). Needed because channel handles are not duplicable, so children cannot inherit a copy. */
#define IRIS_SYS_OP_KERNEL_PANIC  0x0011u/**< Deliberately panic the Zircon kernel (debug). Only honored when booted with iris.kpanic=1; otherwise replies ZX_ERR_ACCESS_DENIED. No payload; on success no reply is sent (the system halts). */

#define IRIS_LOG_LEVEL_OKAY 0u
#define IRIS_LOG_LEVEL_INFO 1u
#define IRIS_LOG_LEVEL_WARN 2u
#define IRIS_LOG_LEVEL_FAIL 3u

#pragma pack(push, 4)
/**
 * @brief Payload for IRIS_SYS_OP_SESSION_LOGIN.
 *
 * Optional handle[0]: compositor client channel endpoint transferred to init
 * for the initial session terminal, avoiding a reverse IPC round-trip.
 */
typedef struct iris_sys_session_req {
    uint32_t is_guest;     /**< 1 if ephemeral Guest session, 0 if persistent user */
    char     username[64]; /**< Logged-in username (e.g. "admin", "guest") */
} iris_sys_session_req_t;

/**
 * @brief Reply payload for IRIS_SYS_OP_SESSION_LOGIN.
 */
typedef struct iris_sys_session_login_resp {
    uint32_t session_id;   /**< Assigned or resumed concurrent session ID (> 0) */
} iris_sys_session_login_resp_t;

/**
 * @brief Single active session entry returned by IRIS_SYS_OP_LIST_SESSIONS.
 */
typedef struct iris_sys_session_info {
    uint32_t session_id;   /**< Concurrent session ID */
    uint32_t is_guest;     /**< 1 if Guest session */
    char     username[32]; /**< Signed-in username */
} iris_sys_session_info_t;

/**
 * @brief Reply payload for IRIS_SYS_OP_LIST_SESSIONS.
 */
typedef struct iris_sys_session_list_resp {
    uint32_t                count;
    uint32_t                active_session_id;
    iris_sys_session_info_t sessions[8];
} iris_sys_session_list_resp_t;

/**
 * @brief Payload for IRIS_SYS_OP_SPAWN_APP.
 *
 * Optional handle[0]: compositor client channel endpoint transferred to init
 * for the spawned session application, avoiding a reverse IPC round-trip.
 * Reply status: ZX_OK on spawn success, or negative zx_status_t on error.
 */
typedef struct iris_sys_spawn_app_req {
    char app_id[32];    /**< Application identifier / argv[0] (e.g. "terminal", "files") */
    char bin_path[128]; /**< VFS executable path (e.g. "/System/Bin/terminal") */
} iris_sys_spawn_app_req_t;

/**
 * @brief Entry returned by IRIS_SYS_OP_LIST_APPS.
 */
typedef struct iris_sys_app_info {
    uint64_t pid;       /**< Process ID (koid) */
    char     name[32];  /**< Display / executable short name */
    char     path[128]; /**< Full VFS executable path */
} iris_sys_app_info_t;

/**
 * @brief Payload for IRIS_SYS_OP_KILL_APP.
 */
typedef struct iris_sys_kill_app_req {
    uint64_t pid;       /**< Target process ID to terminate */
} iris_sys_kill_app_req_t;

/**
 * @brief Reply payload for IRIS_SYS_OP_GET_MEM_STATS.
 */
typedef struct iris_sys_mem_stats {
    uint64_t total_bytes;       /**< Total physical RAM reported by kernel */
    uint64_t free_bytes;        /**< Free physical RAM currently available */
    uint64_t low_mem_threshold; /**< Threshold below which system warns of low memory */
} iris_sys_mem_stats_t;

/**
 * @brief Reply payload for IRIS_SYS_OP_GET_CPU_STATS.
 */
typedef struct iris_sys_cpu_stats {
    uint32_t num_cpus;          /**< Number of online CPU cores */
    uint32_t reserved;
    uint64_t monotonic_ns;      /**< Kernel monotonic clock uptime in nanoseconds */
    uint64_t total_idle_ns;     /**< Sum of idle_time across all online CPU cores */
    uint64_t context_switches;  /**< Cumulative kernel context switches */
    uint64_t interrupts;        /**< Cumulative hardware + timer interrupts */
} iris_sys_cpu_stats_t;

/**
 * @brief Payload for IRIS_SYS_OP_LOG (fire-and-forget daemon status/log report to init).
 */
typedef struct iris_sys_log_req {
    uint32_t level;        /**< IRIS_LOG_LEVEL_{OKAY,INFO,WARN,FAIL} */
    char     unit[32];     /**< Service or driver name (e.g. "netd", "fsd", "virtio_net") */
    char     message[192]; /**< Formatted status description */
} iris_sys_log_req_t;
#pragma pack(pop)

/**
 * @brief Convert an internal kernel/IPC status code into a plain-English user message.
 *
 * Keeps cryptic numeric status codes out of user-facing dialogs while preserving
 * clear, actionable explanations.
 */
static inline const char* os_status_message(zx_status_t st) {
    switch (st) {
        case ZX_OK:                  return "Operation completed successfully.";
        case ZX_ERR_NO_MEMORY:       return "Your system has run out of application memory.";
        case ZX_ERR_NOT_FOUND:       return "The requested application or file could not be found.";
        case ZX_ERR_ACCESS_DENIED:   return "You do not have permission to perform this action.";
        case ZX_ERR_TIMED_OUT:       return "The request took too long to respond.";
        case ZX_ERR_PEER_CLOSED:     return "The system service stopped responding.";
        case ZX_ERR_INVALID_ARGS:    return "The request contained an invalid path or argument.";
        case ZX_ERR_BAD_STATE:       return "The system is not ready to complete this action right now.";
        case ZX_ERR_NO_RESOURCES:    return "System resources are temporarily exhausted.";
        case ZX_ERR_ALREADY_EXISTS:  return "An item with that name already exists.";
        case ZX_ERR_NOT_SUPPORTED:   return "This operation is not supported.";
        case ZX_ERR_IO:              return "A storage or device input/output error occurred.";
        default:                     return "An unexpected system error occurred.";
    }
}

/**
 * @brief VFS Router Protocol Opcodes (IRIS_PROTO_FS)
 */
#define IRIS_FS_OP_OPEN          0x0010u /**< Open file or directory path */
#define IRIS_FS_OP_CLOSE         0x0011u /**< Close open file descriptor */
#define IRIS_FS_OP_READ          0x0012u /**< Read data from open file */
#define IRIS_FS_OP_WRITE         0x0013u /**< Write data to open file */
#define IRIS_FS_OP_SEEK          0x0014u /**< Reposition read/write file offset */
#define IRIS_FS_OP_STAT          0x0015u /**< Query file attributes and metadata */
#define IRIS_FS_OP_READDIR       0x0016u /**< Read directory entries */
#define IRIS_FS_OP_MKDIR         0x0017u /**< Create directory node */
#define IRIS_FS_OP_UNLINK        0x0018u /**< Delete file or directory entry */
#define IRIS_FS_OP_RENAME        0x0019u /**< Rename or move file path */
#define IRIS_FS_OP_TRUNCATE      0x001Au /**< Truncate file to specified size */
#define IRIS_FS_OP_SYNC          0x001Bu /**< Flush cached dirty buffers to storage */
#define IRIS_FS_OP_READLINK      0x001Cu /**< Read symlink target */
#define IRIS_FS_OP_OPEN_CLIENT   0x001Du /**< Request new VFS client channel endpoint */
#define IRIS_FS_OP_CONFIRM_BOOT  0x001Eu /**< Confirm active A/B GPT slot boot_successful = 1 */
#define IRIS_FS_OP_GET_EXEC_VMO  0x001Fu /**< Acquire cached read-only executable VMO for /System ELF binary */
#define IRIS_FS_OP_LIST_USERS    0x0060u /**< List registered user profiles from /Users/.accounts */
#define IRIS_FS_OP_USER_LOGIN    0x0061u /**< Authenticate user & mount encrypted vault or Guest RAM fs */
#define IRIS_FS_OP_USER_LOGOUT   0x0062u /**< Sync & unmount active user space and zeroize key slot */
#define IRIS_FS_OP_UNIX_BIND       0x0063u /**< Register AF_UNIX listening socket path (transfers listen_srv handle[0]) */
#define IRIS_FS_OP_UNIX_CONNECT    0x0064u /**< Connect to bound AF_UNIX socket path (transfers peer channel handle[0]) */
#define IRIS_FS_OP_UNIX_UNLINK     0x0065u /**< Unregister bound AF_UNIX socket path */
#define IRIS_FS_OP_GET_ACTIVE_USER 0x0066u /**< Query the currently signed-in user's full profile & policy */

#pragma pack(push, 4)
/**
 * @brief Payload for IRIS_FS_OP_UNIX_BIND / UNIX_CONNECT / UNIX_UNLINK.
 */
typedef struct iris_fs_unix_req {
    char path[108]; /**< Bound socket filesystem path (e.g. "/tmp/wayland-0") */
} iris_fs_unix_req_t;
#pragma pack(pop)

#define IRIS_MAX_USER_PROFILES   8u

/**
 * @brief Account type defining isolation and privilege tier of a user profile.
 */
typedef enum iris_account_type {
    IRIS_ACCOUNT_ADMIN    = 0u, /**< Administrator: persistent encrypted vault, system & user management */
    IRIS_ACCOUNT_STANDARD = 1u, /**< Regular user: isolated persistent encrypted vault, no system admin */
    IRIS_ACCOUNT_GUEST    = 2u  /**< Guest: ephemeral RAMFS home wiped on logout, restricted privileges */
} iris_account_type_t;

/* Behavioral policy flags derived from each user profile's account type */
#define IRIS_USER_POLICY_PERSISTENT_HOME  (1u << 0) /**< Home directory persists in user's encrypted vault */
#define IRIS_USER_POLICY_EPHEMERAL_HOME   (1u << 1) /**< Home directory is ephemeral RAMFS wiped on logout */
#define IRIS_USER_POLICY_ADMIN            (1u << 2) /**< System administration & account management rights */
#define IRIS_USER_POLICY_CAN_INSTALL_APPS (1u << 3) /**< Permitted to install/modify /Applications */
#define IRIS_USER_POLICY_CAN_POWER_CTRL   (1u << 4) /**< Permitted to restart or shut down the machine */

#pragma pack(push, 4)
/**
 * @brief Single user profile descriptor returned by IRIS_FS_OP_LIST_USERS
 *        and IRIS_FS_OP_GET_ACTIVE_USER.
 */
typedef struct iris_user_profile_info {
    char     username[32];       /**< Short UNIX/vault username (e.g. "admin", "guest") */
    char     display_name[64];   /**< Human-readable display name (e.g. "Administrator") */
    char     avatar_path[128];   /**< VFS path to profile image (empty = default icon) */
    char     wallpaper_path[128];/**< VFS path to user wallpaper */
    char     vault_path[128];    /**< VFS path to encrypted user UFS2 vault on Data (empty if ephemeral) */
    char     home_dir[64];       /**< Isolated home directory mount point (e.g. "/Users/admin") */
    uint32_t account_type;       /**< iris_account_type_t (ADMIN, STANDARD, GUEST) */
    uint32_t policy_flags;       /**< Bitmask of IRIS_USER_POLICY_* behavioral flags */
    uint32_t is_guest;           /**< Convenience flag: 1 iff account_type == IRIS_ACCOUNT_GUEST */
} iris_user_profile_info_t;

/**
 * @brief Reply payload for IRIS_FS_OP_LIST_USERS.
 */
typedef struct iris_fs_user_list_resp {
    uint32_t                 count;
    iris_user_profile_info_t users[IRIS_MAX_USER_PROFILES];
} iris_fs_user_list_resp_t;

/**
 * @brief Request payload for IRIS_FS_OP_USER_LOGIN.
 */
typedef struct iris_fs_user_login_req {
    uint32_t is_guest;        /**< 1 if logging into Guest account */
    uint32_t passphrase_len;  /**< Length of passphrase in bytes */
    char     username[32];    /**< Target username */
    char     passphrase[128]; /**< Plaintext passphrase (zeroized after auth) */
} iris_fs_user_login_req_t;
#pragma pack(pop)

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_FS_OP_OPEN.
 */
typedef struct iris_fs_open_req {
    uint32_t flags;      /**< POSIX open flags (O_RDONLY, O_WRONLY, O_RDWR, O_CREAT, O_TRUNC, O_APPEND) */
    uint32_t mode;       /**< Permission mode bits (e.g. 0644) */
    char     path[256];  /**< Null-terminated absolute VFS path */
} iris_fs_open_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_OPEN.
 */
typedef struct iris_fs_open_resp {
    uint32_t vfs_handle; /**< Server-side open file table slot ID */
    uint32_t is_dir;     /**< 1 if directory, 0 if regular file */
    uint64_t size;       /**< Current file size in bytes */
} iris_fs_open_resp_t;

/**
 * @brief Request payload for IRIS_FS_OP_CLOSE.
 */
typedef struct iris_fs_close_req {
    uint32_t vfs_handle; /**< Server-side open file table slot ID */
    uint32_t reserved;
} iris_fs_close_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_READ.
 */
typedef struct iris_fs_read_req {
    uint32_t vfs_handle; /**< Server-side open file table slot ID */
    uint32_t count;      /**< Maximum bytes to read */
} iris_fs_read_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_WRITE (data bytes immediately follow this struct).
 */
typedef struct iris_fs_write_req {
    uint32_t vfs_handle; /**< Server-side open file table slot ID */
    uint32_t count;      /**< Number of bytes trailing this struct */
} iris_fs_write_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_WRITE.
 */
typedef struct iris_fs_write_resp {
    uint32_t bytes_written; /**< Actual bytes written */
    uint32_t reserved;
} iris_fs_write_resp_t;

/**
 * @brief Request payload for IRIS_FS_OP_SEEK.
 */
typedef struct iris_fs_seek_req {
    uint32_t vfs_handle; /**< Server-side open file table slot ID */
    int32_t  whence;     /**< SEEK_SET (0), SEEK_CUR (1), or SEEK_END (2) */
    int64_t  offset;     /**< Byte offset */
} iris_fs_seek_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_SEEK.
 */
typedef struct iris_fs_seek_resp {
    int64_t new_offset;  /**< Updated file offset in bytes */
} iris_fs_seek_resp_t;

/**
 * @brief Request payload for IRIS_FS_OP_STAT.
 */
typedef struct iris_fs_stat_req {
    uint32_t vfs_handle; /**< Server-side open file table slot ID (if use_handle == 1) */
    uint32_t use_handle; /**< 1 to stat vfs_handle (fstat), 0 to stat path */
    char     path[256];  /**< Null-terminated VFS path (if use_handle == 0) */
} iris_fs_stat_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_STAT.
 */
typedef struct iris_fs_stat_resp {
    uint64_t ino;        /**< Inode number */
    uint64_t size;       /**< File size in bytes */
    uint32_t mode;       /**< POSIX st_mode (S_IFREG | 0644, S_IFDIR | 0755, etc.) */
    uint32_t nlink;      /**< Hard link count */
    uint64_t mtime_sec;  /**< Modification time in seconds since epoch */
} iris_fs_stat_resp_t;

#pragma pack(push, 1)
/**
 * @brief Directory entry structure for IRIS_FS_OP_READDIR (matches POSIX struct dirent ABI).
 */
typedef struct iris_dirent {
    uint64_t d_ino;      /**< Inode number */
    uint64_t d_off;      /**< Directory offset / cookie */
    uint16_t d_reclen;   /**< Record length to next entry */
    uint8_t  d_type;     /**< DT_REG, DT_DIR, DT_LNK, etc. */
    char     d_name[256];/**< Null-terminated entry name */
} iris_dirent_t;
#pragma pack(pop)

/**
 * @brief Request payload for IRIS_FS_OP_READDIR.
 */
typedef struct iris_fs_readdir_req {
    uint32_t vfs_handle; /**< Server-side open directory handle */
    uint32_t max_bytes;  /**< Maximum bytes of packed dirents to return */
} iris_fs_readdir_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_MKDIR.
 */
typedef struct iris_fs_mkdir_req {
    uint32_t mode;       /**< Directory permission mode bits (e.g. 0755) */
    char     path[256];  /**< Absolute VFS path */
} iris_fs_mkdir_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_UNLINK.
 */
typedef struct iris_fs_unlink_req {
    char     path[256];  /**< Absolute VFS path to unlink */
} iris_fs_unlink_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_RENAME.
 */
typedef struct iris_fs_rename_req {
    char     old_path[256]; /**< Source absolute VFS path */
    char     new_path[256]; /**< Destination absolute VFS path */
} iris_fs_rename_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_TRUNCATE.
 */
typedef struct iris_fs_truncate_req {
    uint32_t vfs_handle; /**< Server-side open file handle */
    uint32_t reserved;   /**< Alignment padding (must be 0) */
    uint64_t size;       /**< New file size in bytes */
} iris_fs_truncate_req_t;

/**
 * @brief Request payload for IRIS_FS_OP_READLINK.
 */
typedef struct iris_fs_readlink_req {
    char     path[256];  /**< Absolute VFS path to symlink */
} iris_fs_readlink_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_READLINK.
 */
typedef struct iris_fs_readlink_resp {
    uint32_t target_len; /**< Length of symlink target */
    char     target[256];/**< Symlink target string */
} iris_fs_readlink_resp_t;

/**
 * @brief Request payload for IRIS_FS_OP_GET_EXEC_VMO.
 */
typedef struct iris_fs_get_exec_vmo_req {
    char     path[256];  /**< Null-terminated absolute VFS path */
} iris_fs_get_exec_vmo_req_t;

/**
 * @brief Reply payload for IRIS_FS_OP_GET_EXEC_VMO (accompanied by VMO handle at handles[0]).
 */
typedef struct iris_fs_get_exec_vmo_resp {
    uint64_t size;       /**< Executable file size in bytes */
} iris_fs_get_exec_vmo_resp_t;
#pragma pack(pop)

/**
 * @brief Cryptographic Storage Protocol Opcodes (IRIS_PROTO_CRYPT)
 */
#define IRIS_CRYPT_OP_STATUS        0x0020u /**< Query partition lock status and salt metadata */
#define IRIS_CRYPT_OP_UNLOCK        0x0021u /**< Unlock Data partition with Argon2 key derivation */
#define IRIS_CRYPT_OP_LOCK          0x0022u /**< Lock Data partition and wipe master key from RAM */
#define IRIS_CRYPT_OP_UNLOCK_USER   0x0023u /**< Unwrap a per-user 4 KB vault header into a key slot */
#define IRIS_CRYPT_OP_LOCK_USER     0x0024u /**< Zeroize a per-user key slot inside iris_crypt */
#define IRIS_CRYPT_OP_CRYPT_SECTORS 0x0025u /**< Encrypt or decrypt 512-byte sectors using a key slot */

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_CRYPT_OP_UNLOCK_USER (followed by 4096-byte Sector 0 header).
 */
typedef struct iris_crypt_unlock_user_req {
    uint32_t passphrase_len;  /**< Length of user passphrase in bytes */
    char     passphrase[128]; /**< User passphrase */
} iris_crypt_unlock_user_req_t;

/**
 * @brief Request/Reply slot identifier for per-user vault crypto operations.
 */
typedef struct iris_crypt_user_slot_msg {
    uint32_t slot_id;         /**< Active key slot index inside iris_crypt */
} iris_crypt_user_slot_msg_t;

/**
 * @brief Request payload for IRIS_CRYPT_OP_CRYPT_SECTORS (followed by sector_count * 512 bytes).
 */
typedef struct iris_crypt_sectors_req {
    uint32_t slot_id;         /**< Active key slot index */
    uint32_t encrypt;         /**< 1 = encrypt (plaintext -> ciphertext), 0 = decrypt */
    uint64_t start_lba;       /**< Starting logical 512-byte sector LBA for XTS tweak */
    uint32_t sector_count;    /**< Number of 512-byte sectors (max 64) */
} iris_crypt_sectors_req_t;
#pragma pack(pop)

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_CRYPT_OP_UNLOCK.
 */
typedef struct iris_crypt_unlock_req {
    uint32_t passphrase_len; /**< Length of passphrase in bytes (0 to use dev fallback key) */
    char     passphrase[256];/**< Null-terminated passphrase string */
} iris_crypt_unlock_req_t;

/**
 * @brief Reply payload for IRIS_CRYPT_OP_STATUS.
 */
typedef struct iris_crypt_status_resp {
    uint32_t unlocked;        /**< 1 if master key is unlocked, 0 if locked */
    uint32_t header_valid;    /**< 1 if Sector 0 header is valid on disk */
    uint64_t logical_sectors; /**< Usable logical 512-byte sectors */
} iris_crypt_status_resp_t;
#pragma pack(pop)

/**
 * @brief Window Compositor Protocol Opcodes (IRIS_PROTO_COMPOSITOR)
 */
#define IRIS_COMPOSITOR_OP_CREATE_WINDOW  0x0030u /**< Create new client window surface (transfers shared VMO handle) */
#define IRIS_COMPOSITOR_OP_DESTROY_WINDOW 0x0031u /**< Destroy client window surface */
#define IRIS_COMPOSITOR_OP_DAMAGE         0x0032u /**< Post dirty rectangle damage region notification */
#define IRIS_COMPOSITOR_OP_MOVE_WINDOW    0x0033u /**< Update window desktop coordinates (x, y) */
#define IRIS_COMPOSITOR_OP_OPEN_CLIENT    0x0034u /**< Request new compositor client channel endpoint */
#define IRIS_COMPOSITOR_OP_POLL_EVENT     0x0035u /**< Poll pending keyboard or mouse input events */
#define IRIS_COMPOSITOR_OP_SET_BOOT_STAGE 0x0036u /**< Advance Haiku-style boot splash stage (1..5), optionally attaching fshost handle */
#define IRIS_COMPOSITOR_OP_COMMIT         0x0037u /**< Async fire-and-forget buffer swap + dirty damage notification */
#define IRIS_COMPOSITOR_EVT_INPUT         0x0038u /**< Unsolicited push input event sent on window event_channel */
#define IRIS_COMPOSITOR_OP_SHOW_PANIC     0x0039u /**< Render fatal OS X-style panic curtain overlay with crash collection progress */
#define IRIS_COMPOSITOR_OP_SHOW_LOGIN     0x003Au /**< Transition compositor back to Light Metro login screen (e.g. on logout) */

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_SHOW_PANIC.
 */
typedef struct iris_compositor_panic_req {
    char     service[48];   /**< Critical service that failed (e.g. "fsd", "cryptd", "virtio_blk") */
    char     reason[160];   /**< Plain-English explanation of what happened */
    int64_t  exit_code;     /**< Process exit/termination code */
    uint32_t progress_pct;  /**< Crash log collection progress (0..100) */
} iris_compositor_panic_req_t;
/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_SET_BOOT_STAGE.
 */
typedef struct iris_compositor_boot_stage_req {
    uint32_t stage; /**< Boot stage 1..5 (Stage 4 may attach fshost client handle at handles[0]) */
} iris_compositor_boot_stage_req_t;
#pragma pack(pop)

/* Window creation flags for iris_compositor_create_window_req_t::flags */
#define IRIS_WIN_FLAG_DEFAULT         0x00000000u /**< Default opaque window surface (PIXMAN_OP_SRC) */
#define IRIS_WIN_FLAG_TRANSLUCENT     0x00000001u /**< Premultiplied ARGB translucent surface (PIXMAN_OP_OVER) */
#define IRIS_WIN_FLAG_DOUBLE_BUFFERED 0x00000002u /**< 2-buffer swapchain VMO (offset 0 and frame_size) */

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_CREATE_WINDOW
 *        (accompanied by duplicated shared surface VMO handle at handles[0] / PA_HND(PA_USER0, 0)).
 */
typedef struct iris_compositor_create_window_req {
    uint32_t width;      /**< Client surface width in pixels */
    uint32_t height;     /**< Client surface height in pixels */
    uint32_t flags;      /**< Window creation flags (0 = default decorated window) */
    int32_t  x;          /**< Initial desktop X coordinate (-1 for automatic cascade/centering) */
    int32_t  y;          /**< Initial desktop Y coordinate (-1 for automatic cascade/centering) */
    char     title[64];  /**< Null-terminated window title string */
} iris_compositor_create_window_req_t;

/**
 * @brief Reply payload for IRIS_COMPOSITOR_OP_CREATE_WINDOW.
 */
typedef struct iris_compositor_create_window_resp {
    uint32_t window_id;  /**< Assigned compositor window identifier (> 0 on success) */
} iris_compositor_create_window_resp_t;

/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_DESTROY_WINDOW.
 */
typedef struct iris_compositor_destroy_window_req {
    uint32_t window_id;  /**< Target window identifier to destroy */
} iris_compositor_destroy_window_req_t;

/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_DAMAGE.
 */
typedef struct iris_compositor_damage_req {
    uint32_t window_id;  /**< Target window identifier */
    uint32_t x;          /**< Dirty rectangle top-left X coordinate (client-relative) */
    uint32_t y;          /**< Dirty rectangle top-left Y coordinate (client-relative) */
    uint32_t w;          /**< Dirty rectangle width in pixels (0 = full window width) */
    uint32_t h;          /**< Dirty rectangle height in pixels (0 = full window height) */
} iris_compositor_damage_req_t;

/**
 * @brief Request payload for async fire-and-forget IRIS_COMPOSITOR_OP_COMMIT.
 */
typedef struct iris_compositor_commit_req {
    uint32_t window_id;  /**< Target window identifier */
    uint32_t buffer_idx; /**< Front buffer index to present (0 or 1) */
    uint32_t x;          /**< Dirty rectangle top-left X coordinate (client-relative) */
    uint32_t y;          /**< Dirty rectangle top-left Y coordinate (client-relative) */
    uint32_t w;          /**< Dirty rectangle width in pixels (0 = full window width) */
    uint32_t h;          /**< Dirty rectangle height in pixels (0 = full window height) */
} iris_compositor_commit_req_t;

/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_MOVE_WINDOW.
 */
typedef struct iris_compositor_move_window_req {
    uint32_t window_id;  /**< Target window identifier */
    int32_t  x;          /**< Updated desktop X coordinate */
    int32_t  y;          /**< Updated desktop Y coordinate */
} iris_compositor_move_window_req_t;

/**
 * @brief Request payload for IRIS_COMPOSITOR_OP_POLL_EVENT.
 */
typedef struct iris_compositor_poll_event_req {
    uint32_t window_id;  /**< Target window identifier */
} iris_compositor_poll_event_req_t;

/**
 * @brief Reply payload for IRIS_COMPOSITOR_OP_POLL_EVENT.
 */
typedef struct iris_compositor_poll_event_resp {
    uint32_t num_chars;  /**< Number of pending keyboard characters returned (0..64) */
    int32_t  mouse_x;    /**< Current window-relative mouse X coordinate */
    int32_t  mouse_y;    /**< Current window-relative mouse Y coordinate */
    uint32_t buttons;    /**< Active mouse button bitmask (bit 0 = left button) */
    char     chars[64];  /**< Pending translated keyboard input characters */
} iris_compositor_poll_event_resp_t;
#pragma pack(pop)

/**
 * @brief Pseudo-Terminal Protocol Opcodes (IRIS_PROTO_PTY)
 */
#define IRIS_PTY_OP_READ         0x0040u /**< Read line-buffered character stream from PTY */
#define IRIS_PTY_OP_WRITE        0x0041u /**< Write character stream to PTY console */
#define IRIS_PTY_OP_SET_WINDOW   0x0042u /**< Update terminal window row and column dimensions */
#define IRIS_PTY_OP_GET_WINDOW   0x0043u /**< Query terminal window dimensions */
#define IRIS_PTY_OP_DRAIN        0x0044u /**< Flush and drain pending terminal buffers */
#define IRIS_PTY_OP_SIGNAL       0x0045u /**< Send or query POSIX signal (SIGINT, SIGWINCH, etc.) */
#define IRIS_PTY_OP_SET_MODE     0x0046u /**< Set canonical / raw / echo terminal line mode */
#define IRIS_PTY_OP_GET_MODE     0x0047u /**< Query current terminal line mode flags */
#define IRIS_PTY_OP_INJECT       0x0048u /**< Inject raw/synthetic input bytes into PTY stream */
#define IRIS_PTY_OP_OPEN_CLIENT  0x0049u /**< Request new PTY client session channel endpoint */
#define IRIS_PTY_OP_READ_OUTPUT  0x004Au /**< Non-blocking read of PTY console/echo output buffer */
#define IRIS_PTY_OP_NEW_SESSION  0x004Bu /**< Allocate a new isolated TTY session (TTY1, TTY2, ...) */

/* PTY Line Mode Flags */
#define IRIS_PTY_MODE_CANONICAL  (1u << 0) /**< Canonical (cooked) mode: line buffering & backspace editing */
#define IRIS_PTY_MODE_ECHO       (1u << 1) /**< Echo typed characters back to output display */
#define IRIS_PTY_MODE_RAW        0u        /**< Raw mode: immediate character pass-through, no echo */

#pragma pack(push, 4)
/**
 * @brief Request payload for IRIS_PTY_OP_READ.
 */
typedef struct iris_pty_read_req {
    uint32_t count; /**< Maximum number of bytes requested */
} iris_pty_read_req_t;

/**
 * @brief Reply payload for IRIS_PTY_OP_NEW_SESSION.
 *        Accompanied by the new isolated session channel at handles[0].
 */
typedef struct iris_pty_new_session_resp {
    uint32_t tty_id; /**< Assigned TTY number (1 = TTY1, 2 = TTY2, ...) */
} iris_pty_new_session_resp_t;

/**
 * @brief Reply payload for IRIS_PTY_OP_READ (bytes immediately follow this struct).
 */
typedef struct iris_pty_read_resp {
    uint32_t bytes_read; /**< Actual number of bytes returned */
} iris_pty_read_resp_t;

/**
 * @brief Request payload for IRIS_PTY_OP_WRITE (bytes immediately follow this struct).
 */
typedef struct iris_pty_write_req {
    uint32_t count; /**< Number of bytes trailing this struct to write */
} iris_pty_write_req_t;

/**
 * @brief Reply payload for IRIS_PTY_OP_WRITE.
 */
typedef struct iris_pty_write_resp {
    uint32_t bytes_written; /**< Number of bytes successfully written/echoed */
} iris_pty_write_resp_t;

/**
 * @brief Window size payload for IRIS_PTY_OP_SET_WINDOW / IRIS_PTY_OP_GET_WINDOW.
 */
typedef struct iris_pty_window {
    uint16_t rows;   /**< Terminal rows (default: 24) */
    uint16_t cols;   /**< Terminal columns (default: 80) */
    uint16_t xpixel; /**< Horizontal pixels (default: 0) */
    uint16_t ypixel; /**< Vertical pixels (default: 0) */
} iris_pty_window_t;

/**
 * @brief Mode payload for IRIS_PTY_OP_SET_MODE / IRIS_PTY_OP_GET_MODE.
 */
typedef struct iris_pty_mode {
    uint32_t flags; /**< Bitwise OR of IRIS_PTY_MODE_* */
} iris_pty_mode_t;

/**
 * @brief Synthetic input injection payload for IRIS_PTY_OP_INJECT (bytes immediately follow).
 */
typedef struct iris_pty_inject_req {
    uint32_t count; /**< Number of raw/synthetic input bytes trailing this struct */
} iris_pty_inject_req_t;

/**
 * @brief Reply payload for IRIS_PTY_OP_INJECT.
 */
typedef struct iris_pty_inject_resp {
    uint32_t bytes_injected; /**< Number of bytes accepted into line discipline */
} iris_pty_inject_resp_t;

/**
 * @brief Signal payload for IRIS_PTY_OP_SIGNAL.
 */
typedef struct iris_pty_signal_req {
    uint32_t signo; /**< POSIX signal number (e.g. 2 for SIGINT) */
} iris_pty_signal_req_t;
#pragma pack(pop)

/**
 * @brief Hardware Driver / Block Storage & GPU Protocol Opcodes (IRIS_PROTO_DRIVER)
 */
#define IRIS_BLK_OP_GET_INFO     0x0050u /**< Query block device capacity and sector geometry */
#define IRIS_BLK_OP_READ         0x0051u /**< Read sector range from block device into memory */
#define IRIS_BLK_OP_WRITE        0x0052u /**< Write sector range from memory to block device */
#define IRIS_BLK_OP_FLUSH        0x0053u /**< Flush dirty cache buffers to non-volatile storage */
#define IRIS_BLK_OP_ATTACH_VMO   0x0054u /**< Attach shared data VMO and return zero-copy zx_fifo_t ring */

#define IRIS_GPU_OP_GET_INFO     0x0060u /**< Query framebuffer resolution, pitch, format, and shared VMO */
#define IRIS_GPU_OP_FLUSH        0x0061u /**< Transfer damaged rectangle to host 2D resource and flush scanout */
#define IRIS_GPU_OP_MOVE_CURSOR  0x0062u /**< Move hardware cursor on VirtIO-GPU cursorq (Queue 1) */
#define IRIS_GPU_OP_SET_CURSOR   0x0063u /**< Upload ARGB8888 cursor sprite and bind hardware cursor resource */
#define IRIS_GPU_OP_GET_CAPS     0x0064u /**< Query unified GPU/KMS driver capabilities (iris_gpu_caps_t) */

#define IRIS_NET_DRV_OP_GET_INFO 0x0070u /**< Query NIC MAC address, MTU, and link status */
#define IRIS_NET_DRV_OP_TX       0x0071u /**< Transmit raw Ethernet frame (one-way push) */
#define IRIS_NET_DRV_EVT_RX      0x0072u /**< Asynchronous received Ethernet frame pushed by NIC driver */

/**
 * @brief Ring 3 TCP/IP Network Stack Opcodes (IRIS_PROTO_NET / iris_netstack)
 */
#define IRIS_NET_OP_OPEN_CLIENT  0x0080u /**< Allocate a dedicated per-process netstack IPC channel */
#define IRIS_NET_OP_GET_INFO     0x0081u /**< Query active interface IPv4, netmask, gateway, DNS, MAC */
#define IRIS_NET_OP_SOCKET       0x0082u /**< Create a TCP or UDP socket */
#define IRIS_NET_OP_CLOSE        0x0083u /**< Close an open socket */
#define IRIS_NET_OP_BIND         0x0084u /**< Bind socket to local IPv4 address and port */
#define IRIS_NET_OP_LISTEN       0x0085u /**< Listen for incoming TCP connections */
#define IRIS_NET_OP_ACCEPT       0x0086u /**< Accept an incoming TCP connection */
#define IRIS_NET_OP_CONNECT      0x0087u /**< Connect socket to remote IPv4 address and port */
#define IRIS_NET_OP_SEND         0x0088u /**< Send/sendto payload bytes on a socket */
#define IRIS_NET_OP_RECV         0x0089u /**< Recv/recvfrom payload bytes from a socket */
#define IRIS_NET_OP_SHUTDOWN     0x008Au /**< Shut down read/write half of a TCP socket */
#define IRIS_NET_OP_SOCKNAME     0x008Bu /**< Query local (getsockname) or remote (getpeername) endpoint */
#define IRIS_NET_OP_RESOLVE      0x008Cu /**< Resolve IPv4 hostname via lwIP DNS */
#define IRIS_NET_OP_PING         0x008Du /**< Send ICMP Echo Request to IPv4 address and return RTT */

#pragma pack(push, 4)
/**
 * @brief Block device geometry info returned by IRIS_BLK_OP_GET_INFO reply.
 */
typedef struct iris_blk_info {
    uint64_t sector_count; /**< Total 512-byte sectors on disk */
    uint32_t sector_size;  /**< Sector size in bytes (normally 512) */
    uint32_t max_transfer; /**< Maximum transfer sectors per request */
} iris_blk_info_t;

/**
 * @brief Block read/write request payload.
 */
typedef struct iris_blk_rw_req {
    uint64_t start_sector; /**< Starting 512-byte sector number */
    uint32_t num_sectors;  /**< Number of sectors to read or write */
    uint32_t flags;        /**< Reserved or operation flags */
    /* For WRITE: data bytes (num_sectors * sector_size) immediately follow this struct */
} iris_blk_rw_req_t;

/**
 * @brief GPU framebuffer geometry info returned by IRIS_GPU_OP_GET_INFO reply
 *        (accompanied by duplicated framebuffer VMO handle at handles[0]).
 */
typedef struct iris_gpu_info {
    uint32_t width;        /**< Active scanout horizontal resolution in pixels (e.g. 1024) */
    uint32_t height;       /**< Active scanout vertical resolution in pixels (e.g. 768) */
    uint32_t pitch;        /**< Row stride in bytes (width * 4) */
    uint32_t format;       /**< Pixel format (e.g. VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2) */
    uint64_t fb_size;      /**< Total byte size of the shared framebuffer VMO */
} iris_gpu_info_t;

/**
 * @brief GPU rectangle damage / flush request payload for IRIS_GPU_OP_FLUSH.
 *        If width == 0 or height == 0, flushes the entire screen.
 */
typedef struct iris_gpu_flush_req {
    uint32_t x;            /**< Top-left X coordinate in pixels */
    uint32_t y;            /**< Top-left Y coordinate in pixels */
    uint32_t width;        /**< Damaged rectangle width in pixels (0 = full width) */
    uint32_t height;       /**< Damaged rectangle height in pixels (0 = full height) */
} iris_gpu_flush_req_t;

/**
 * @brief GPU hardware cursor position update payload for IRIS_GPU_OP_MOVE_CURSOR.
 */
typedef struct iris_gpu_move_cursor_req {
    uint32_t x;            /**< Cursor X coordinate on scanout 0 */
    uint32_t y;            /**< Cursor Y coordinate on scanout 0 */
    uint32_t hot_x;        /**< Cursor hotspot X offset */
    uint32_t hot_y;        /**< Cursor hotspot Y offset */
} iris_gpu_move_cursor_req_t;

/**
 * @brief NIC hardware information returned by IRIS_NET_DRV_OP_GET_INFO.
 */
typedef struct iris_net_drv_info {
    uint8_t  mac[6];       /**< 48-bit IEEE 802.3 hardware MAC address */
    uint16_t link_up;      /**< 1 if carrier link is up, 0 if down */
    uint32_t mtu;          /**< Maximum Transmission Unit (normally 1500) */
    uint32_t features;     /**< Negotiated VirtIO-Net feature flags */
} iris_net_drv_info_t;

/**
 * @brief Network stack interface status returned by IRIS_NET_OP_GET_INFO.
 *        All IPv4 addresses are in network byte order (big-endian).
 */
typedef struct iris_net_info {
    uint8_t  mac[6];       /**< Hardware MAC address */
    uint8_t  link_up;      /**< 1 if NIC link is up */
    uint8_t  dhcp_bound;   /**< 1 if DHCP lease is active */
    uint32_t ipv4_addr;    /**< Assigned IPv4 address (network byte order) */
    uint32_t ipv4_mask;    /**< IPv4 subnet mask (network byte order) */
    uint32_t ipv4_gw;      /**< IPv4 default gateway (network byte order) */
    uint32_t ipv4_dns;     /**< Primary IPv4 DNS server (network byte order) */
    uint64_t rx_packets;   /**< Total Ethernet frames received */
    uint64_t tx_packets;   /**< Total Ethernet frames transmitted */
} iris_net_info_t;

/**
 * @brief Request payload for IRIS_NET_OP_SOCKET.
 */
typedef struct iris_net_socket_req {
    uint32_t domain;       /**< Address family (AF_INET = 2) */
    uint32_t type;         /**< Socket type (SOCK_STREAM = 1, SOCK_DGRAM = 2) */
    uint32_t protocol;     /**< Protocol (0, IPPROTO_TCP = 6, IPPROTO_UDP = 17) */
} iris_net_socket_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_SOCKET.
 */
typedef struct iris_net_socket_resp {
    uint32_t sock_id;      /**< Server-assigned socket identifier (>= 1) */
} iris_net_socket_resp_t;

/**
 * @brief Request payload for IRIS_NET_OP_CLOSE / IRIS_NET_OP_SHUTDOWN / IRIS_NET_OP_LISTEN.
 */
typedef struct iris_net_sock_ctl_req {
    uint32_t sock_id;      /**< Socket identifier */
    uint32_t arg;          /**< Backlog (LISTEN), how (SHUTDOWN), or 0 (CLOSE) */
} iris_net_sock_ctl_req_t;

/**
 * @brief Request payload for IRIS_NET_OP_BIND / IRIS_NET_OP_CONNECT.
 */
typedef struct iris_net_addr_req {
    uint32_t sock_id;      /**< Socket identifier */
    uint32_t ipv4_addr;    /**< IPv4 address in network byte order */
    uint16_t port;         /**< Port number in network byte order */
    uint16_t flags;        /**< Optional flags (e.g. non-blocking) */
} iris_net_addr_req_t;

/**
 * @brief Request payload for IRIS_NET_OP_ACCEPT.
 */
typedef struct iris_net_accept_req {
    uint32_t sock_id;      /**< Listening socket identifier */
    uint32_t flags;        /**< Non-blocking / accept flags */
} iris_net_accept_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_ACCEPT and IRIS_NET_OP_SOCKNAME.
 */
typedef struct iris_net_addr_resp {
    uint32_t sock_id;      /**< Accepted socket ID (ACCEPT) or queried sock_id */
    uint32_t ipv4_addr;    /**< IPv4 address in network byte order */
    uint16_t port;         /**< Port number in network byte order */
    uint16_t reserved;     /**< Reserved (0) */
} iris_net_addr_resp_t;

/**
 * @brief Request payload for IRIS_NET_OP_SEND.
 *        `len` bytes of data immediately follow this header.
 */
typedef struct iris_net_send_req {
    uint32_t sock_id;      /**< Socket identifier */
    uint32_t len;          /**< Number of payload bytes following this struct */
    uint32_t flags;        /**< MSG_* flags */
    uint32_t dst_ipv4;     /**< Optional destination IPv4 (UDP sendto, network order) */
    uint16_t dst_port;     /**< Optional destination port (UDP sendto, network order) */
    uint16_t has_dst;      /**< 1 if dst_ipv4/dst_port are valid, 0 otherwise */
} iris_net_send_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_SEND.
 */
typedef struct iris_net_send_resp {
    uint32_t bytes_sent;   /**< Number of bytes accepted for transmission */
} iris_net_send_resp_t;

/**
 * @brief Request payload for IRIS_NET_OP_RECV.
 */
typedef struct iris_net_recv_req {
    uint32_t sock_id;      /**< Socket identifier */
    uint32_t max_len;      /**< Maximum bytes requested */
    uint32_t flags;        /**< MSG_* / non-blocking flags */
} iris_net_recv_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_RECV.
 *        `bytes_read` bytes immediately follow this struct.
 */
typedef struct iris_net_recv_resp {
    uint32_t bytes_read;   /**< Number of bytes returned (0 on TCP EOF) */
    uint32_t src_ipv4;     /**< Source IPv4 address in network byte order */
    uint16_t src_port;     /**< Source port in network byte order */
    uint16_t reserved;     /**< Reserved (0) */
} iris_net_recv_resp_t;

/**
 * @brief Request payload for IRIS_NET_OP_SOCKNAME.
 */
typedef struct iris_net_sockname_req {
    uint32_t sock_id;      /**< Socket identifier */
    uint32_t peer;         /**< 0 = getsockname (local), 1 = getpeername (remote) */
} iris_net_sockname_req_t;

/**
 * @brief Request payload for IRIS_NET_OP_RESOLVE.
 */
typedef struct iris_net_resolve_req {
    char hostname[256];    /**< Null-terminated DNS hostname */
} iris_net_resolve_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_RESOLVE.
 */
typedef struct iris_net_resolve_resp {
    uint32_t ipv4_addr;    /**< Resolved IPv4 address in network byte order */
} iris_net_resolve_resp_t;

/**
 * @brief Request payload for IRIS_NET_OP_PING.
 */
typedef struct iris_net_ping_req {
    uint32_t ipv4_addr;    /**< Target IPv4 address in network byte order */
    uint32_t timeout_ms;   /**< Timeout in milliseconds (0 = default 2000ms) */
} iris_net_ping_req_t;

/**
 * @brief Reply payload for IRIS_NET_OP_PING.
 */
typedef struct iris_net_ping_resp {
    uint32_t rtt_us;       /**< Round-trip time in microseconds */
    uint32_t seq;          /**< ICMP echo sequence number */
} iris_net_ping_resp_t;

/**
 * @brief GPU hardware cursor sprite upload payload for IRIS_GPU_OP_SET_CURSOR.
 *        Followed immediately by `width * height * 4` bytes of premultiplied ARGB8888 pixels.
 */
typedef struct iris_gpu_set_cursor_req {
    uint32_t width;        /**< Cursor bitmap width in pixels (1..64) */
    uint32_t height;       /**< Cursor bitmap height in pixels (1..64) */
    uint32_t hot_x;        /**< Cursor hotspot X offset */
    uint32_t hot_y;        /**< Cursor hotspot Y offset */
    uint32_t x;            /**< Initial cursor X coordinate on scanout 0 */
    uint32_t y;            /**< Initial cursor Y coordinate on scanout 0 */
} iris_gpu_set_cursor_req_t;
#pragma pack(pop)

/* ==============================================================================
 * Status Codes & Aliases (status)
 * ============================================================================== */

#define IRIS_OK                   ZX_OK
#define IRIS_ERR_INTERNAL         ZX_ERR_INTERNAL
#define IRIS_ERR_NOT_SUPPORTED    ZX_ERR_NOT_SUPPORTED
#define IRIS_ERR_NO_RESOURCES     ZX_ERR_NO_RESOURCES
#define IRIS_ERR_NO_MEMORY        ZX_ERR_NO_MEMORY
#define IRIS_ERR_INVALID_ARGS     ZX_ERR_INVALID_ARGS
#define IRIS_ERR_BAD_HANDLE       ZX_ERR_BAD_HANDLE
#define IRIS_ERR_WRONG_TYPE       ZX_ERR_WRONG_TYPE
#define IRIS_ERR_ACCESS_DENIED    ZX_ERR_ACCESS_DENIED
#define IRIS_ERR_UNAVAILABLE      ZX_ERR_UNAVAILABLE
#define IRIS_ERR_TIMED_OUT        ZX_ERR_TIMED_OUT
#define IRIS_ERR_NOT_FOUND        ZX_ERR_NOT_FOUND
#define IRIS_ERR_ALREADY_EXISTS   ZX_ERR_ALREADY_EXISTS
#define IRIS_ERR_ALREADY_BOUND    ZX_ERR_ALREADY_BOUND
#define IRIS_ERR_PEER_CLOSED      ZX_ERR_PEER_CLOSED
#define IRIS_ERR_BUFFER_TOO_SMALL ZX_ERR_BUFFER_TOO_SMALL
#define IRIS_ERR_READ_ONLY        (-56) /**< Read-only filesystem (maps to POSIX EROFS) */

/* ==============================================================================
 * Inline Helper Functions
 * ============================================================================== */

/**
 * @brief Initialize an IPC message header for an outgoing request.
 *
 * @param hdr Pointer to the header structure to initialize.
 * @param protocol Target subsystem ID (IRIS_PROTO_*).
 * @param opcode Command opcode.
 * @param txid Caller-allocated transaction ID.
 * @param payload_len Length of data payload trailing the header.
 */
static inline void iris_msg_hdr_init(iris_msg_hdr_t* hdr,
                                     uint32_t protocol,
                                     uint32_t opcode,
                                     uint32_t txid,
                                     uint32_t payload_len) {
    if (!hdr) {
        return;
    }
    hdr->magic = IRIS_IPC_MAGIC;
    hdr->protocol = protocol;
    hdr->opcode = opcode;
    hdr->txid = txid;
    hdr->status = IRIS_OK;
    hdr->payload_len = payload_len;
}

/**
 * @brief Initialize an IPC message header for a reply matching a previous request.
 *
 * @param reply_hdr Pointer to the reply header to populate.
 * @param req_hdr Pointer to the original request header (supplies protocol, opcode, txid).
 * @param status Return status (ZX_OK or negative error code).
 * @param payload_len Length of reply payload in bytes.
 */
static inline void iris_msg_hdr_init_reply(iris_msg_hdr_t* reply_hdr,
                                          const iris_msg_hdr_t* req_hdr,
                                          int32_t status,
                                          uint32_t payload_len) {
    if (!reply_hdr) {
        return;
    }
    reply_hdr->magic = IRIS_IPC_MAGIC;
    reply_hdr->protocol = req_hdr ? req_hdr->protocol : 0;
    reply_hdr->opcode = req_hdr ? req_hdr->opcode : 0;
    reply_hdr->txid = req_hdr ? req_hdr->txid : 0;
    reply_hdr->status = status;
    reply_hdr->payload_len = payload_len;
}

/**
 * @brief Validate header integrity and verify matching protocol expectations.
 *
 * @param hdr Pointer to header to validate.
 * @param expected_protocol Subsystem ID expected (or 0 to accept any protocol).
 * @return true if header magic is valid, protocol matches, and payload is within bounds.
 * @return false otherwise.
 */
static inline bool iris_msg_hdr_is_valid(const iris_msg_hdr_t* hdr, uint32_t expected_protocol) {
    if (!hdr) {
        return false;
    }
    if (hdr->magic != IRIS_IPC_MAGIC) {
        return false;
    }
    if (expected_protocol != 0 && hdr->protocol != expected_protocol) {
        return false;
    }
    if (hdr->payload_len > IRIS_IPC_MAX_PAYLOAD) {
        return false;
    }
    return true;
}

/**
 * @brief Validate whether a received reply header corresponds to an active request.
 *
 * @param reply_hdr The incoming reply header.
 * @param req_hdr The outgoing request header.
 * @return true if magic, protocol, opcode, and txid match.
 * @return false otherwise.
 */
static inline bool iris_msg_hdr_is_reply(const iris_msg_hdr_t* reply_hdr,
                                        const iris_msg_hdr_t* req_hdr) {
    if (!reply_hdr || !req_hdr) {
        return false;
    }
    if (reply_hdr->magic != IRIS_IPC_MAGIC) {
        return false;
    }
    if (reply_hdr->protocol != req_hdr->protocol) {
        return false;
    }
    if (reply_hdr->opcode != req_hdr->opcode) {
        return false;
    }
    if (reply_hdr->txid != req_hdr->txid) {
        return false;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* IRIS_IPC_H_ */
