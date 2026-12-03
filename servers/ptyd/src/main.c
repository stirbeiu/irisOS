/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/ptyd/src/main.c
 * Purpose: Standalone Ring 3 User-Space Pseudo-Terminal (iris_pty) Daemon.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>

#include <zircon/types.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include <iris/ipc.h>
#include <iris/init.h>
#include <iris/pci.h>
#include <iris/log.h>
#include <servers/drivers/pci/pci.h>
#include <servers/drivers/virtio_input/include/virtio_input.h>
#include <servers/ptyd/include/pty.h>
#include <iris/fd_table.h>

#ifndef ZX_SEC
#define ZX_SEC(n) ((zx_duration_t)(n) * 1000000000ULL)
#endif
#ifndef ZX_MSEC
#define ZX_MSEC(n) ((zx_duration_t)(n) * 1000000ULL)
#endif

/* Global Server State */
static zx_handle_t        g_root_resource   = ZX_HANDLE_INVALID;
static zx_handle_t        g_debuglog_handle = ZX_HANDLE_INVALID;
static zx_handle_t        g_server_channel  = ZX_HANDLE_INVALID;

static virtio_input_dev_t g_input_dev;
static bool               g_has_virtio_input = false;

#include <zircon/syscalls/port.h>
static zx_handle_t        g_pty_port        = ZX_HANDLE_INVALID;
static pty_discipline_t** g_sessions        = NULL;
static uint32_t           g_sessions_cap    = 0;
static volatile bool      g_shutdown        = false;

/* Client channels connected to PTY (each bound to a specific TTY session index) */
typedef struct {
    zx_handle_t    ch;
    uint32_t       session_idx;
    bool           has_pending_read;
    iris_msg_hdr_t pending_req_hdr;
    uint32_t       pending_req_count;
} pty_client_state_t;

static pty_client_state_t* g_clients        = NULL;
static uint32_t            g_clients_cap    = 0;
static uint32_t            g_num_clients    = 0;

static void pty_arm_client(uint32_t slot) {
    if (g_pty_port != ZX_HANDLE_INVALID && slot < g_clients_cap && g_clients[slot].ch != ZX_HANDLE_INVALID) {
        zx_object_wait_async(g_clients[slot].ch, g_pty_port, (uint64_t)slot,
                             ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED, ZX_WAIT_ASYNC_ONCE);
    }
}

static int pty_alloc_client_slot(void) {
    for (uint32_t i = 0; i < g_clients_cap; ++i) {
        if (g_clients[i].ch == ZX_HANDLE_INVALID) return (int)i;
    }
    uint32_t new_cap = (g_clients_cap == 0) ? 32u : g_clients_cap * 2u;
    pty_client_state_t* grown = (pty_client_state_t*)realloc(g_clients, (size_t)new_cap * sizeof(pty_client_state_t));
    if (!grown) return -1;
    for (uint32_t i = g_clients_cap; i < new_cap; ++i) {
        memset(&grown[i], 0, sizeof(grown[i]));
        grown[i].ch = ZX_HANDLE_INVALID;
    }
    int slot = (int)g_clients_cap;
    g_clients = grown;
    g_clients_cap = new_cap;
    return slot;
}

static int pty_alloc_session_slot(void) {
    for (uint32_t s = 1; s < g_sessions_cap; ++s) {
        if (g_sessions[s] && !g_sessions[s]->in_use) return (int)s;
        if (!g_sessions[s]) {
            g_sessions[s] = (pty_discipline_t*)calloc(1, sizeof(pty_discipline_t));
            return g_sessions[s] ? (int)s : -1;
        }
    }
    uint32_t new_cap = (g_sessions_cap == 0) ? 16u : g_sessions_cap * 2u;
    pty_discipline_t** grown = (pty_discipline_t**)realloc(g_sessions, (size_t)new_cap * sizeof(pty_discipline_t*));
    if (!grown) return -1;
    for (uint32_t i = g_sessions_cap; i < new_cap; ++i) grown[i] = NULL;
    uint32_t slot = (g_sessions_cap == 0) ? 1u : g_sessions_cap;
    g_sessions = grown;
    g_sessions_cap = new_cap;
    g_sessions[slot] = (pty_discipline_t*)calloc(1, sizeof(pty_discipline_t));
    return g_sessions[slot] ? (int)slot : -1;
}

static void pty_try_fulfill_pending_reads(uint32_t sidx);

static void pty_session_init(pty_discipline_t* p, uint32_t tty_id, bool echo_to_serial) {
    memset(p, 0, sizeof(*p));
    p->in_use         = true;
    p->echo_to_serial = echo_to_serial;
    p->tty_id         = tty_id;
    p->mode_flags     = IRIS_PTY_MODE_CANONICAL | IRIS_PTY_MODE_ECHO;
    p->window.rows    = 24;
    p->window.cols    = 80;
}

static void pty_lock(pty_discipline_t* p) {
    while (__atomic_test_and_set(&p->lock, __ATOMIC_ACQUIRE)) {
        /* Spinlock wait */
    }
}

static void pty_unlock(pty_discipline_t* p) {
    __atomic_clear(&p->lock, __ATOMIC_RELEASE);
}

static void out_push_unlocked(pty_discipline_t* p, const char* buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (p->out_count == PTY_OUT_BUF_MAX) {
            p->out_head = (p->out_head + 1) % PTY_OUT_BUF_MAX;
            p->out_count--;
        }
        p->out_buf[p->out_tail] = buf[i];
        p->out_tail = (p->out_tail + 1) % PTY_OUT_BUF_MAX;
        p->out_count++;
    }
}

static char out_pop_unlocked(pty_discipline_t* p) {
    if (p->out_count == 0) return 0;
    char c = p->out_buf[p->out_head];
    p->out_head = (p->out_head + 1) % PTY_OUT_BUF_MAX;
    p->out_count--;
    return c;
}

void pty_raw_output(pty_discipline_t* p, const char* buf, size_t len) {
    if (!p || !buf || len == 0) return;
    out_push_unlocked(p, buf, len);
    if (!p->echo_to_serial) return;
    const size_t CHUNK = 256;
    while (len > 0) {
        size_t n = (len > CHUNK) ? CHUNK : len;
        zx_debug_write(buf, n);
        buf += n;
        len -= n;
    }
}

static void ready_push(pty_discipline_t* p, char c) {
    if (p->ready_count < PTY_READY_BUF_MAX) {
        p->ready_buf[p->ready_tail] = c;
        p->ready_tail = (p->ready_tail + 1) % PTY_READY_BUF_MAX;
        p->ready_count++;
    }
}

static char ready_pop(pty_discipline_t* p) {
    if (p->ready_count == 0) return 0;
    char c = p->ready_buf[p->ready_head];
    p->ready_head = (p->ready_head + 1) % PTY_READY_BUF_MAX;
    p->ready_count--;
    return c;
}

static void pty_replace_line(pty_discipline_t* p, const char* new_str, size_t new_len) {
    if (new_len > PTY_LINE_BUF_MAX - 1) {
        new_len = PTY_LINE_BUF_MAX - 1;
    }
    if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
        /* Move cursor to end of current line, then erase backwards to start */
        while (p->line_cursor < p->line_len) {
            pty_raw_output(p, &p->line_buf[p->line_cursor], 1);
            p->line_cursor++;
        }
        while (p->line_len > 0) {
            pty_raw_output(p, "\b \b", 3);
            p->line_len--;
        }
    }
    memcpy(p->line_buf, new_str, new_len);
    p->line_len = new_len;
    p->line_cursor = new_len;
    if ((p->mode_flags & IRIS_PTY_MODE_ECHO) && new_len > 0) {
        pty_raw_output(p, p->line_buf, new_len);
    }
}

void pty_feed_char(pty_discipline_t* p, char c) {
    pty_lock(p);

    if (p->mode_flags & IRIS_PTY_MODE_CANONICAL) {
        /* Canonical (Cooked) Mode */
        /* 0. Handle multi-byte VT100 escape sequences (\033[A, \033[B, \033[C, \033[D, \033[H, \033[F, \033[3~) */
        if (p->esc_state == 1) {
            if (c == '[' || c == 'O') {
                p->esc_state = 2;
                p->esc_param = 0;
                pty_unlock(p);
                return;
            }
            p->esc_state = 0;
        } else if (p->esc_state == 2) {
            if (c >= '0' && c <= '9') {
                p->esc_param = c;
                p->esc_state = 3;
                pty_unlock(p);
                return;
            }
            p->esc_state = 0;
            if (c == 'A') {
                /* KEY_UP (\033[A): previous history entry */
                if (p->hist_view > 0) {
                    if (p->hist_view == p->hist_count) {
                        size_t slen = (p->line_len < PTY_HIST_LINE_MAX - 1) ? p->line_len : (PTY_HIST_LINE_MAX - 1);
                        memcpy(p->saved_line, p->line_buf, slen);
                        p->saved_line[slen] = '\0';
                        p->saved_len = slen;
                    }
                    p->hist_view--;
                    const char* h = p->history[p->hist_view % PTY_HIST_MAX];
                    pty_replace_line(p, h, strlen(h));
                }
            } else if (c == 'B') {
                /* KEY_DOWN (\033[B): next history entry */
                if (p->hist_view < p->hist_count) {
                    p->hist_view++;
                    if (p->hist_view == p->hist_count) {
                        pty_replace_line(p, p->saved_line, p->saved_len);
                    } else {
                        const char* h = p->history[p->hist_view % PTY_HIST_MAX];
                        pty_replace_line(p, h, strlen(h));
                    }
                }
            } else if (c == 'C') {
                /* KEY_RIGHT (\033[C): move cursor right */
                if (p->line_cursor < p->line_len) {
                    p->line_cursor++;
                    if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                        pty_raw_output(p, "\033[C", 3);
                    }
                }
            } else if (c == 'D') {
                /* KEY_LEFT (\033[D): move cursor left */
                if (p->line_cursor > 0) {
                    p->line_cursor--;
                    if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                        pty_raw_output(p, "\b", 1);
                    }
                }
            } else if (c == 'H') {
                /* KEY_HOME (\033[H): move cursor to start of line */
                while (p->line_cursor > 0) {
                    p->line_cursor--;
                    if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                        pty_raw_output(p, "\b", 1);
                    }
                }
            } else if (c == 'F') {
                /* KEY_END (\033[F): move cursor to end of line */
                while (p->line_cursor < p->line_len) {
                    if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                        pty_raw_output(p, &p->line_buf[p->line_cursor], 1);
                    }
                    p->line_cursor++;
                }
            }
            pty_unlock(p);
            return;
        } else if (p->esc_state == 3) {
            p->esc_state = 0;
            if (c == '~') {
                if (p->esc_param == '3') {
                    /* KEY_DELETE (\033[3~): delete character under cursor */
                    if (p->line_cursor < p->line_len) {
                        size_t tail_len = p->line_len - p->line_cursor - 1;
                        memmove(&p->line_buf[p->line_cursor],
                                &p->line_buf[p->line_cursor + 1],
                                tail_len);
                        p->line_len--;
                        if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                            if (tail_len > 0) {
                                pty_raw_output(p, &p->line_buf[p->line_cursor], tail_len);
                            }
                            pty_raw_output(p, " ", 1);
                            for (size_t i = 0; i < tail_len + 1; i++) {
                                pty_raw_output(p, "\b", 1);
                            }
                        }
                    }
                } else if (p->esc_param == '1' || p->esc_param == '7') {
                    /* Alternate HOME (\033[1~) */
                    while (p->line_cursor > 0) {
                        p->line_cursor--;
                        if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                            pty_raw_output(p, "\b", 1);
                        }
                    }
                } else if (p->esc_param == '4' || p->esc_param == '8') {
                    /* Alternate END (\033[4~) */
                    while (p->line_cursor < p->line_len) {
                        if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                            pty_raw_output(p, &p->line_buf[p->line_cursor], 1);
                        }
                        p->line_cursor++;
                    }
                }
            }
            pty_unlock(p);
            return;
        }

        if ((uint8_t)c == 0x1B) {
            p->esc_state = 1;
            pty_unlock(p);
            return;
        }

        if (c == '\r') {
            c = '\n';
        }

        /* 1. Handle Ctrl+C (0x03) -> SIGINT generation & editing line discard */
        if (c == 0x03) {
            if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                pty_raw_output(p, "^C\n", 3);
            }
            p->line_len = 0;
            p->line_cursor = 0;
            p->esc_state = 0;
            p->pending_signal = 2; /* POSIX SIGINT */
            pty_unlock(p);
            return;
        }

        /* 2. Handle Ctrl+D (0x04) -> EOF or partial flush */
        if (c == 0x04) {
            if (p->line_len == 0) {
                p->eof_pending = true;
            } else {
                /* Flush current line without newline */
                for (size_t i = 0; i < p->line_len; i++) {
                    ready_push(p, p->line_buf[i]);
                }
                p->line_len = 0;
                p->line_cursor = 0;
            }
            pty_unlock(p);
            pty_try_fulfill_pending_reads(p->tty_id);
            return;
        }

        /* 3. Handle Backspace (0x08 / '\b' or 0x7F DEL) */
        if (c == '\b' || (uint8_t)c == 0x08 || (uint8_t)c == 0x7F) {
            if (p->line_cursor > 0) {
                size_t tail_len = p->line_len - p->line_cursor;
                memmove(&p->line_buf[p->line_cursor - 1],
                        &p->line_buf[p->line_cursor],
                        tail_len);
                p->line_cursor--;
                p->line_len--;
                if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                    pty_raw_output(p, "\b", 1);
                    if (tail_len > 0) {
                        pty_raw_output(p, &p->line_buf[p->line_cursor], tail_len);
                    }
                    pty_raw_output(p, " ", 1);
                    for (size_t i = 0; i < tail_len + 1; i++) {
                        pty_raw_output(p, "\b", 1);
                    }
                }
            }
            pty_unlock(p);
            return;
        }

        /* 4. Handle Line Completion ('\n') */
        if (c == '\n') {
            /* Record non-empty command in history ring */
            if (p->line_len > 0) {
                size_t hlen = (p->line_len < PTY_HIST_LINE_MAX - 1) ? p->line_len : (PTY_HIST_LINE_MAX - 1);
                char* slot = p->history[p->hist_count % PTY_HIST_MAX];
                memcpy(slot, p->line_buf, hlen);
                slot[hlen] = '\0';
                p->hist_count++;
            }
            p->hist_view = p->hist_count;
            p->saved_len = 0;

            if (p->line_len < PTY_LINE_BUF_MAX - 1) {
                p->line_buf[p->line_len++] = '\n';
            }
            for (size_t i = 0; i < p->line_len; i++) {
                ready_push(p, p->line_buf[i]);
            }
            p->line_len = 0;
            p->line_cursor = 0;
            if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                pty_raw_output(p, "\r\n", 2);
            }
            pty_unlock(p);
            pty_try_fulfill_pending_reads(p->tty_id);
            return;
        }

        /* 5. Regular Printable Characters (supports mid-line insertion when cursor < line_len) */
        if (p->line_len < PTY_LINE_BUF_MAX - 1) {
            size_t tail_len = p->line_len - p->line_cursor;
            if (tail_len > 0) {
                memmove(&p->line_buf[p->line_cursor + 1],
                        &p->line_buf[p->line_cursor],
                        tail_len);
            }
            p->line_buf[p->line_cursor] = c;
            p->line_len++;
            p->line_cursor++;
            if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
                pty_raw_output(p, &c, 1);
                if (tail_len > 0) {
                    pty_raw_output(p, &p->line_buf[p->line_cursor], tail_len);
                    for (size_t i = 0; i < tail_len; i++) {
                        pty_raw_output(p, "\b", 1);
                    }
                }
            }
        }
    } else {
        /* Raw Mode: Immediate Character & VT100 Escape Sequence Pass-Through into PTY FIFO */
        ready_push(p, c);
        if (p->mode_flags & IRIS_PTY_MODE_ECHO) {
            pty_raw_output(p, &c, 1);
        }
    }

    pty_unlock(p);
    pty_try_fulfill_pending_reads(p->tty_id);
}

/**
 * @brief Deliver buffered characters or EOF to any client channel on session `sidx` with a pending read.
 */
static void pty_try_fulfill_pending_reads(uint32_t sidx) {
    if (sidx >= g_sessions_cap || !g_sessions[sidx] || !g_sessions[sidx]->in_use) return;
    pty_discipline_t* p = g_sessions[sidx];

    pty_lock(p);
    if (p->ready_count == 0 && !p->eof_pending) {
        pty_unlock(p);
        return;
    }

    for (uint32_t i = 0; i < g_clients_cap; i++) {
        if (g_clients[i].ch == ZX_HANDLE_INVALID || !g_clients[i].has_pending_read || g_clients[i].session_idx != sidx) {
            continue;
        }
        if (p->ready_count == 0 && !p->eof_pending) {
            break;
        }

        uint32_t req_count = g_clients[i].pending_req_count;
        if (req_count == 0 || req_count > 4096) req_count = 4096;

        uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t) + 4096] __attribute__((aligned(8)));
        iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
        iris_pty_read_resp_t* resp = (iris_pty_read_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
        char* out_data = (char*)(rep_buf + sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t));

        uint32_t copied = 0;
        if (p->ready_count > 0) {
            while (p->ready_count > 0 && copied < req_count) {
                out_data[copied++] = ready_pop(p);
            }
            resp->bytes_read = copied;
        } else if (p->eof_pending) {
            p->eof_pending = false;
            resp->bytes_read = 0; /* EOF */
        }

        g_clients[i].has_pending_read = false;
        zx_handle_t ch = g_clients[i].ch;
        iris_msg_hdr_t req_hdr = g_clients[i].pending_req_hdr;

        pty_unlock(p);

        uint32_t rep_payload = (uint32_t)(sizeof(iris_pty_read_resp_t) + resp->bytes_read);
        iris_msg_hdr_init_reply(rep_hdr, &req_hdr, ZX_OK, rep_payload);
        zx_channel_write(ch, 0, rep_buf, sizeof(iris_msg_hdr_t) + rep_payload, NULL, 0);

        pty_lock(p);
    }
    pty_unlock(p);
}

/**
 * @brief Background UART Serial Console RX worker (feeds TTY0 only).
 */
static void uart_rx_thread_entry(uintptr_t arg) {
    zx_handle_t rsrc = (zx_handle_t)arg;
    while (!g_shutdown) {
        char rx_c = 0;
        size_t len = 1;
        zx_status_t st = zx_debug_read(rsrc, &rx_c, &len);
        if (st == ZX_OK && len > 0) {
            if (g_sessions && g_sessions[0]) {
                pty_feed_char(g_sessions[0], rx_c);
            }
            pty_try_fulfill_pending_reads(0);
        } else {
            zx_nanosleep(zx_deadline_after(ZX_MSEC(2)));
        }
    }
    zx_thread_exit();
}

/**
 * @brief Initialize UART serial console fallback input thread.
 */
static void init_uart_fallback(void) {
    if (g_root_resource == ZX_HANDLE_INVALID) return;

    zx_handle_t proc = zx_process_self();
    if (proc == ZX_HANDLE_INVALID) {
        proc = iris_process_self();
    }
    if (proc == ZX_HANDLE_INVALID) {
        proc = zx_take_startup_handle(PA_HND(PA_PROC_SELF, 0));
    }
    if (proc == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "ptyd", "Missing process handle for UART worker.");
        return;
    }

    zx_handle_t thrd = ZX_HANDLE_INVALID;
    zx_status_t st = zx_thread_create(proc, "uart_rx", 7, 0, &thrd);
    if (st != ZX_OK) {
        log_status(STATUS_FAIL, "ptyd", "zx_thread_create for UART worker failed (%d).", st);
        return;
    }

    /* Allocate and map 64 KB thread stack */
    zx_handle_t stack_vmo = ZX_HANDLE_INVALID;
    zx_vmo_create(65536, 0, &stack_vmo);
    zx_vaddr_t stack_base = 0;
    zx_handle_t vmar = zx_vmar_root_self();
    if (vmar == ZX_HANDLE_INVALID) {
        vmar = iris_vmar_root_self();
    }
    if (vmar == ZX_HANDLE_INVALID) {
        vmar = zx_take_startup_handle(PA_HND(PA_VMAR_ROOT, 0));
    }
    zx_vmar_map(vmar, ZX_VM_PERM_READ | ZX_VM_PERM_WRITE, 0, stack_vmo, 0, 65536, &stack_base);
    zx_handle_close(stack_vmo);

    uintptr_t sp = (stack_base + 65536) & ~(uintptr_t)0xF;
#if defined(__x86_64__)
    sp -= 8;
#endif

    st = zx_thread_start(thrd, (uintptr_t)uart_rx_thread_entry, sp, (uintptr_t)g_root_resource, 0);
    zx_handle_close(thrd);

    if (st == ZX_OK) {
        log_status(STATUS_OKAY, "ptyd", "UART serial console worker initialized.");
    }
}

/**
 * @brief Process an incoming IPC message on a PTY channel.
 */
static bool handle_pty_message(uint32_t client_idx) {
    if (client_idx >= g_clients_cap || g_clients[client_idx].ch == ZX_HANDLE_INVALID) return false;
    zx_handle_t ch = g_clients[client_idx].ch;
    uint32_t sidx = g_clients[client_idx].session_idx;
    if (sidx >= g_sessions_cap || !g_sessions[sidx] || !g_sessions[sidx]->in_use) {
        sidx = 0;
    }
    pty_discipline_t* p = g_sessions[sidx];

    uint8_t msg_buf[IRIS_IPC_MAX_MSG_BYTES] __attribute__((aligned(8)));
    zx_handle_t in_handles[4];
    uint32_t act_bytes = 0, act_handles = 0;

    zx_status_t st = zx_channel_read(ch, 0, msg_buf, in_handles,
                                     sizeof(msg_buf), 4, &act_bytes, &act_handles);
    if (st != ZX_OK) {
        return false;
    }

    if (act_bytes < sizeof(iris_msg_hdr_t)) {
        return true;
    }

    const iris_msg_hdr_t* req = (const iris_msg_hdr_t*)msg_buf;
    const uint8_t* payload = msg_buf + sizeof(iris_msg_hdr_t);
    uint32_t payload_len = req->payload_len;

    /* 1. Handle Core System Protocol (Ping / Shutdown) */
    if (req->protocol == IRIS_PROTO_SYSTEM) {
        if (req->opcode == IRIS_SYS_OP_PING) {
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            rep.opcode = IRIS_SYS_OP_PONG;
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            return true;
        } else if (req->opcode == IRIS_SYS_OP_SHUTDOWN) {
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            g_shutdown = true;
            return true;
        }
    }

    /* 2. Handle PTY Subsystem Protocol */
    if (req->protocol != IRIS_PROTO_PTY) {
        iris_msg_hdr_t rep;
        iris_msg_hdr_init_reply(&rep, req, ZX_ERR_NOT_SUPPORTED, 0);
        zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
        return true;
    }

    switch (req->opcode) {
        case IRIS_PTY_OP_READ: {
            uint32_t req_count = 0;
            if (payload_len >= sizeof(iris_pty_read_req_t)) {
                req_count = ((const iris_pty_read_req_t*)payload)->count;
            }
            if (req_count == 0 || req_count > 4096) {
                req_count = 4096;
            }

            pty_lock(p);
            if (p->ready_count > 0 || p->eof_pending) {
                uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t) + 4096] __attribute__((aligned(8)));
                iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
                iris_pty_read_resp_t* resp = (iris_pty_read_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                char* out_data = (char*)(rep_buf + sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t));

                uint32_t copied = 0;
                if (p->ready_count > 0) {
                    while (p->ready_count > 0 && copied < req_count) {
                        out_data[copied++] = ready_pop(p);
                    }
                    resp->bytes_read = copied;
                } else if (p->eof_pending) {
                    p->eof_pending = false;
                    resp->bytes_read = 0; /* EOF */
                }
                pty_unlock(p);

                uint32_t rep_payload = (uint32_t)(sizeof(iris_pty_read_resp_t) + resp->bytes_read);
                iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, rep_payload);
                zx_channel_write(ch, 0, rep_buf, sizeof(iris_msg_hdr_t) + rep_payload, NULL, 0);
            } else {
                /* Input buffer is empty and no EOF: queue pending read request without replying */
                g_clients[client_idx].has_pending_read = true;
                g_clients[client_idx].pending_req_hdr = *req;
                g_clients[client_idx].pending_req_count = req_count;
                pty_unlock(p);
            }
            break;
        }

        case IRIS_PTY_OP_WRITE: {
            uint32_t count = 0;
            if (payload_len >= sizeof(iris_pty_write_req_t)) {
                count = ((const iris_pty_write_req_t*)payload)->count;
            }
            if (count > 0 && payload_len >= sizeof(iris_pty_write_req_t) + count) {
                const char* data = (const char*)(payload + sizeof(iris_pty_write_req_t));
                pty_lock(p);
                pty_raw_output(p, data, count);
                pty_unlock(p);
            }

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_write_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_write_resp_t* resp = (iris_pty_write_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            resp->bytes_written = count;

            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(iris_pty_write_resp_t));
            zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_READ_OUTPUT: {
            uint32_t req_count = 4096;
            if (payload_len >= sizeof(iris_pty_read_req_t)) {
                req_count = ((const iris_pty_read_req_t*)payload)->count;
            }
            if (req_count == 0 || req_count > 4096) {
                req_count = 4096;
            }

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t) + 4096] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_read_resp_t* resp = (iris_pty_read_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            char* out_data = (char*)(rep_buf + sizeof(iris_msg_hdr_t) + sizeof(iris_pty_read_resp_t));

            uint32_t copied = 0;
            pty_lock(p);
            while (p->out_count > 0 && copied < req_count) {
                out_data[copied++] = out_pop_unlocked(p);
            }
            pty_unlock(p);

            resp->bytes_read = copied;
            uint32_t rep_payload = (uint32_t)(sizeof(iris_pty_read_resp_t) + copied);
            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, rep_payload);
            zx_channel_write(ch, 0, rep_buf, sizeof(iris_msg_hdr_t) + rep_payload, NULL, 0);
            break;
        }

        case IRIS_PTY_OP_SET_MODE: {
            if (payload_len >= sizeof(iris_pty_mode_t)) {
                pty_lock(p);
                uint32_t old_mode = p->mode_flags;
                p->mode_flags = ((const iris_pty_mode_t*)payload)->flags;
                if ((old_mode & IRIS_PTY_MODE_CANONICAL) && !(p->mode_flags & IRIS_PTY_MODE_CANONICAL)) {
                    for (size_t i = 0; i < p->line_len; i++) {
                        ready_push(p, p->line_buf[i]);
                    }
                    p->line_len = 0;
                }
                pty_unlock(p);
                pty_try_fulfill_pending_reads(sidx);
            }
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_GET_MODE: {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_mode_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_mode_t* resp = (iris_pty_mode_t*)(rep_buf + sizeof(iris_msg_hdr_t));

            pty_lock(p);
            resp->flags = p->mode_flags;
            pty_unlock(p);

            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(iris_pty_mode_t));
            zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_SET_WINDOW: {
            if (payload_len >= sizeof(iris_pty_window_t)) {
                pty_lock(p);
                p->window = *(const iris_pty_window_t*)payload;
                pty_unlock(p);
            }
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_GET_WINDOW: {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_window_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_window_t* resp = (iris_pty_window_t*)(rep_buf + sizeof(iris_msg_hdr_t));

            pty_lock(p);
            *resp = p->window;
            pty_unlock(p);

            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(iris_pty_window_t));
            zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_DRAIN: {
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_SIGNAL: {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_signal_req_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_signal_req_t* resp = (iris_pty_signal_req_t*)(rep_buf + sizeof(iris_msg_hdr_t));

            pty_lock(p);
            resp->signo = p->pending_signal;
            p->pending_signal = 0;
            pty_unlock(p);

            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(iris_pty_signal_req_t));
            zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_INJECT: {
            uint32_t count = 0;
            if (payload_len >= sizeof(iris_pty_inject_req_t)) {
                count = ((const iris_pty_inject_req_t*)payload)->count;
            }
            if (count > 0 && payload_len >= sizeof(iris_pty_inject_req_t) + count) {
                const char* data = (const char*)(payload + sizeof(iris_pty_inject_req_t));
                for (uint32_t i = 0; i < count; i++) {
                    pty_feed_char(p, data[i]);
                }
                pty_try_fulfill_pending_reads(sidx);
            }

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_inject_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
            iris_pty_inject_resp_t* resp = (iris_pty_inject_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            resp->bytes_injected = count;

            iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(iris_pty_inject_resp_t));
            zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            break;
        }

        case IRIS_PTY_OP_OPEN_CLIENT: {
            zx_handle_t srv = ZX_HANDLE_INVALID;
            zx_handle_t cli = ZX_HANDLE_INVALID;
            zx_status_t cr_st = zx_channel_create(0, &srv, &cli);
            int slot = (cr_st == ZX_OK) ? pty_alloc_client_slot() : -1;

            if (cr_st == ZX_OK && slot >= 0) {
                g_clients[slot].ch = srv;
                g_clients[slot].session_idx = sidx;
                g_clients[slot].has_pending_read = false;
                g_clients[slot].pending_req_count = 0;
                g_num_clients++;
                pty_arm_client((uint32_t)slot);
                iris_msg_hdr_t rep;
                iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
                zx_channel_write(ch, 0, &rep, sizeof(rep), &cli, 1);
            } else {
                if (srv != ZX_HANDLE_INVALID) zx_handle_close(srv);
                if (cli != ZX_HANDLE_INVALID) zx_handle_close(cli);
                iris_msg_hdr_t rep;
                iris_msg_hdr_init_reply(&rep, req, ZX_ERR_NO_MEMORY, 0);
                zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            }
            break;
        }

        case IRIS_PTY_OP_NEW_SESSION: {
            int new_sidx = pty_alloc_session_slot();
            zx_handle_t srv = ZX_HANDLE_INVALID;
            zx_handle_t cli = ZX_HANDLE_INVALID;
            zx_status_t cr_st = (new_sidx > 0) ? zx_channel_create(0, &srv, &cli) : ZX_ERR_NO_MEMORY;
            int cslot = (cr_st == ZX_OK) ? pty_alloc_client_slot() : -1;

            if (cr_st == ZX_OK && new_sidx > 0 && cslot >= 0) {
                pty_session_init(g_sessions[new_sidx], (uint32_t)new_sidx, false);
                g_clients[cslot].ch = srv;
                g_clients[cslot].session_idx = (uint32_t)new_sidx;
                g_clients[cslot].has_pending_read = false;
                g_clients[cslot].pending_req_count = 0;
                g_num_clients++;
                pty_arm_client((uint32_t)cslot);

                uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_pty_new_session_resp_t)] __attribute__((aligned(8)));
                iris_msg_hdr_t* rep_hdr = (iris_msg_hdr_t*)rep_buf;
                iris_pty_new_session_resp_t* resp = (iris_pty_new_session_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                resp->tty_id = (uint32_t)new_sidx;
                iris_msg_hdr_init_reply(rep_hdr, req, ZX_OK, sizeof(*resp));
                zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), &cli, 1);
            } else {
                if (srv != ZX_HANDLE_INVALID) zx_handle_close(srv);
                if (cli != ZX_HANDLE_INVALID) zx_handle_close(cli);
                iris_msg_hdr_t rep;
                iris_msg_hdr_init_reply(&rep, req, ZX_ERR_NO_MEMORY, 0);
                zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            }
            break;
        }

        default: {
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_ERR_NOT_SUPPORTED, 0);
            zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
            break;
        }
    }

    return true;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    /* 1. Extract capabilities */
    g_root_resource = iris_root_resource();
    if (g_root_resource == ZX_HANDLE_INVALID) {
        g_root_resource = zx_take_startup_handle(PA_HND(PA_RESOURCE, 0));
    }
    g_debuglog_handle = iris_get_debuglog();
    if (g_debuglog_handle == ZX_HANDLE_INVALID) {
        g_debuglog_handle = iris_fd_get_handle(1);
    }

    g_server_channel = ZX_HANDLE_INVALID;
    g_num_clients = 0;
    for (uint32_t i = 0; i < 16u; i++) {
        zx_handle_t h = zx_take_startup_handle(PA_HND(PA_USER0, i));
        if (h != ZX_HANDLE_INVALID) {
            if (g_server_channel == ZX_HANDLE_INVALID) {
                g_server_channel = h;
            }
            int slot = pty_alloc_client_slot();
            if (slot >= 0) {
                g_clients[slot].ch = h;
                g_clients[slot].session_idx = 0;
                g_clients[slot].has_pending_read = false;
                g_clients[slot].pending_req_count = 0;
                g_num_clients++;
            } else {
                zx_handle_close(h);
            }
        }
    }

    log_status(STATUS_OKAY, "ptyd", "Starting Pseudo-Terminal Server.");

    /* 2. Initialize TTY0 (serial console in headless mode) */
    g_sessions_cap = 16u;
    g_sessions = (pty_discipline_t**)calloc(g_sessions_cap, sizeof(pty_discipline_t*));
    g_sessions[0] = (pty_discipline_t*)calloc(1, sizeof(pty_discipline_t));
    pty_session_init(g_sessions[0], 0, g_root_resource != ZX_HANDLE_INVALID);

    /* 3. Discover and initialize PCIe VirtIO Input device (when root resource is provided) */
    if (g_root_resource != ZX_HANDLE_INVALID) {
        uint64_t ecam_phys = pci_get_default_ecam_base();
        zx_handle_t ecam_vmo = ZX_HANDLE_INVALID;
        zx_status_t st = zx_vmo_create_physical(g_root_resource, ecam_phys, PCI_ECAM_SIZE_16_BUSES, &ecam_vmo);
        if (st == ZX_OK) {
            zx_vaddr_t ecam_vaddr = 0;
            st = zx_vmar_map(zx_vmar_root_self(),
                             ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE,
                             0, ecam_vmo, 0, PCI_ECAM_SIZE_16_BUSES, &ecam_vaddr);
            zx_handle_close(ecam_vmo);

            if (st == ZX_OK) {
                st = virtio_input_init(ecam_vaddr, g_root_resource, &g_input_dev);
                if (st == ZX_OK) {
                    g_has_virtio_input = true;
                    log_status(STATUS_OKAY, "ptyd", "Bound to PCI %02x:%02x.%x (Vendor: 0x%04x, Device: 0x%04x).",
                               g_input_dev.pci_dev.bus, g_input_dev.pci_dev.dev, g_input_dev.pci_dev.func,
                               g_input_dev.pci_dev.vendor_id, g_input_dev.pci_dev.device_id);
                } else {
                    log_status(STATUS_OKAY, "ptyd", "virtio-input-pci not present; fallback to UART serial console.");
                }
                zx_vmar_unmap(zx_vmar_root_self(), ecam_vaddr, PCI_ECAM_SIZE_16_BUSES);
            }
        }

        /* 4. Start UART serial console input worker (always multiplexed with virtio-input-pci) */
        init_uart_fallback();
        if (g_has_virtio_input) {
            log_status(STATUS_OKAY, "ptyd", "Multiplexing input from virtio-input-pci and UART serial console.");
        } else {
            log_status(STATUS_OKAY, "ptyd", "Input active via UART serial console.");
        }
    } else {
        log_status(STATUS_OKAY, "ptyd", "Operating in GUI IPC discipline mode (input routed via iris_compositor).");
    }

    log_status(STATUS_OKAY, "ptyd", "Line discipline initialized (canonical cooked mode, echoing enabled).");
    log_status(STATUS_OKAY, "ptyd", "IPC server listening on control channel.");

    /* Emit VT100 sequence to enable blinking block cursor only in headless serial mode */
    if (g_root_resource != ZX_HANDLE_INVALID) {
        zx_debug_write("\033[1 q\033[?12h", 11);
    }

    /* 5. Main Server Event Loop (Zircon Port — Zero Client/Session Caps) */
    zx_port_create(0, &g_pty_port);
    for (uint32_t i = 0; i < g_clients_cap; ++i) {
        if (g_clients[i].ch != ZX_HANDLE_INVALID) {
            pty_arm_client(i);
        }
    }

    while (!g_shutdown && g_num_clients > 0) {
        /* Poll VirtIO keyboard if active (headless TTY0) */
        if (g_has_virtio_input && g_sessions[0]) {
            char kbuf[32];
            size_t nchars = 0;
            virtio_input_poll(&g_input_dev, kbuf, sizeof(kbuf), &nchars);
            if (nchars > 0) {
                for (size_t i = 0; i < nchars; i++) {
                    pty_feed_char(g_sessions[0], kbuf[i]);
                }
                pty_try_fulfill_pending_reads(0);
            }
        }

        /* Check if any active TTY session has pending reads to fulfill */
        for (uint32_t s = 0; s < g_sessions_cap; ++s) {
            if (g_sessions[s] && g_sessions[s]->in_use) {
                pty_try_fulfill_pending_reads(s);
            }
        }

        zx_port_packet_t pkt;
        zx_time_t deadline = (g_has_virtio_input || g_root_resource != ZX_HANDLE_INVALID)
                                 ? zx_deadline_after(ZX_MSEC(2))
                                 : zx_deadline_after(ZX_MSEC(50));
        zx_status_t wait_st = zx_port_wait(g_pty_port, deadline, &pkt);
        if (wait_st == ZX_ERR_TIMED_OUT) {
            continue;
        }
        if (wait_st != ZX_OK) {
            break;
        }

        uint32_t cidx = (uint32_t)pkt.key;
        if (cidx >= g_clients_cap || g_clients[cidx].ch == ZX_HANDLE_INVALID) {
            continue;
        }
        zx_signals_t obs = pkt.signal.observed;
        bool closed = (obs & ZX_CHANNEL_PEER_CLOSED) != 0;

        if (obs & ZX_CHANNEL_READABLE) {
            while (handle_pty_message(cidx)) {
                /* drain queued requests on this client channel */
            }
        }

        if (closed) {
            if (g_clients[cidx].ch == g_server_channel) {
                g_shutdown = true;
                break;
            }
            uint32_t closed_sidx = g_clients[cidx].session_idx;
            zx_handle_close(g_clients[cidx].ch);
            g_clients[cidx].ch = ZX_HANDLE_INVALID;
            g_clients[cidx].has_pending_read = false;
            g_clients[cidx].pending_req_count = 0;
            if (g_num_clients > 0) g_num_clients--;

            /* Recycle dynamic TTY session if no remaining clients reference it */
            if (closed_sidx >= 1 && closed_sidx < g_sessions_cap && g_sessions[closed_sidx] && g_sessions[closed_sidx]->in_use) {
                bool any_ref = false;
                for (uint32_t c = 0; c < g_clients_cap; ++c) {
                    if (g_clients[c].ch != ZX_HANDLE_INVALID && g_clients[c].session_idx == closed_sidx) {
                        any_ref = true;
                        break;
                    }
                }
                if (!any_ref) {
                    g_sessions[closed_sidx]->in_use = false;
                }
            }
        } else {
            pty_arm_client(cidx);
        }
    }

    /* 7. Clean Teardown */
    if (g_has_virtio_input) {
        virtio_input_teardown(&g_input_dev);
    }
    if (g_pty_port != ZX_HANDLE_INVALID) {
        zx_handle_close(g_pty_port);
        g_pty_port = ZX_HANDLE_INVALID;
    }

    for (uint32_t i = 0; i < g_clients_cap; i++) {
        if (g_clients[i].ch != ZX_HANDLE_INVALID) {
            zx_handle_close(g_clients[i].ch);
        }
    }

    log_status(STATUS_OKAY, "ptyd", "Daemon exited cleanly.");
    zx_process_exit(0);
    return 0;
}
