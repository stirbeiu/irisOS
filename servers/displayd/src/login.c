/**
 * @file login.c
 * @brief Graphical Login Window, Per-User Vault Unlock & Session Switcher.
 */

#include "login.h"
#include "compositor.h"
#include "taskbar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <iris/ipc.h>
#include <zircon/syscalls.h>

#define LOGIN_CARD_W        580u
#define LOGIN_CARD_H        390u
#define AVATAR_SIZE         68
#define AVATAR_SPACING      120

static zx_handle_t             g_login_fs_ch  = ZX_HANDLE_INVALID;
static zx_handle_t             g_login_sys_ch = ZX_HANDLE_INVALID;
static bool                    g_login_active = false;

static iris_fs_user_list_resp_t     g_user_list;
static iris_sys_session_list_resp_t g_active_sessions;
static bool                         g_has_ever_logged_in = false;
static uint32_t*                    g_avatar_bufs[IRIS_MAX_USER_PROFILES];
static int                     g_selected_idx = -1;
static char                    g_pw[128];
static size_t                  g_pw_len = 0;
static size_t                  g_pw_cursor = 0;
static bool                    g_caret_visible = true;
static uint64_t                g_last_caret_ns = 0;
static int                     g_hover_btn = 0;
static int                     g_pressed_btn = 0;
static uint32_t                g_confirm_power_op = 0; /* 0=none, IRIS_SYS_OP_REBOOT or IRIS_SYS_OP_SHUTDOWN */
static uint32_t                g_power_anim_op    = 0; /* Non-zero while playing Shutting down / Restarting curtain */
static float                   g_power_anim_t     = 0.0f;
static bool                    g_power_anim_black = false;
static char                    g_status_msg[96] = "";
static uint32_t                g_status_col = 0xFFFFFFFFu;

static char                    g_active_user[32]         = "admin";
static char                    g_active_display_name[64] = "Administrator";
static bool                    g_active_is_guest         = false;

static void free_avatar_cache(void) {
    for (uint32_t i = 0; i < IRIS_MAX_USER_PROFILES; i++) {
        if (g_avatar_bufs[i]) {
            free(g_avatar_bufs[i]);
            g_avatar_bufs[i] = NULL;
        }
    }
}

static void load_user_avatars(void) {
    free_avatar_cache();
    for (uint32_t i = 0; i < g_user_list.count && i < IRIS_MAX_USER_PROFILES; i++) {
        const iris_user_profile_info_t* u = &g_user_list.users[i];
        if (u->is_guest || u->avatar_path[0] == '\0') continue;

        uint32_t* buf = (uint32_t*)calloc(AVATAR_SIZE * AVATAR_SIZE, sizeof(uint32_t));
        if (!buf) continue;
        pixman_image_t* img = pixman_image_create_bits(
            PIXMAN_x8r8g8b8, AVATAR_SIZE, AVATAR_SIZE, buf, AVATAR_SIZE * 4);
        if (img) {
            if (load_qoi_wallpaper_aspect_fill(u->avatar_path, img, AVATAR_SIZE, AVATAR_SIZE)) {
                g_avatar_bufs[i] = buf;
            } else {
                free(buf);
            }
            pixman_image_unref(img);
        } else {
            free(buf);
        }
    }
}

static void fetch_user_list(void) {
    memset(&g_user_list, 0, sizeof(g_user_list));
    if (g_login_fs_ch != ZX_HANDLE_INVALID) {
        static uint32_t txid = 3100;
        iris_msg_hdr_t req;
        iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_LIST_USERS, txid++, 0);
        if (zx_channel_write(g_login_fs_ch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
            zx_signals_t obs = 0;
            if (zx_object_wait_one(g_login_fs_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                   zx_clock_get_monotonic() + 3000000000ULL, &obs) == ZX_OK &&
                (obs & ZX_CHANNEL_READABLE)) {
                uint8_t rep[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_user_list_resp_t)] __attribute__((aligned(8)));
                uint32_t ab = 0, ah = 0;
                if (zx_channel_read(g_login_fs_ch, 0, rep, NULL, sizeof(rep), 0, &ab, &ah) == ZX_OK &&
                    ab >= sizeof(rep)) {
                    const iris_msg_hdr_t* rh = (const iris_msg_hdr_t*)rep;
                    if (rh->status == ZX_OK) {
                        memcpy(&g_user_list, rep + sizeof(iris_msg_hdr_t), sizeof(g_user_list));
                    }
                }
            }
        }
    }

    if (g_user_list.count == 0) {
        g_user_list.count = 2;
        snprintf(g_user_list.users[0].username, sizeof(g_user_list.users[0].username), "admin");
        snprintf(g_user_list.users[0].display_name, sizeof(g_user_list.users[0].display_name), "Administrator");
        g_user_list.users[0].avatar_path[0] = '\0';
        snprintf(g_user_list.users[0].wallpaper_path, sizeof(g_user_list.users[0].wallpaper_path),
                 "/System/Resources/wallpaper.png");
        snprintf(g_user_list.users[0].vault_path, sizeof(g_user_list.users[0].vault_path),
                 "/Vaults/admin.img");
        g_user_list.users[0].is_guest = 0;

        snprintf(g_user_list.users[1].username, sizeof(g_user_list.users[1].username), "guest");
        snprintf(g_user_list.users[1].display_name, sizeof(g_user_list.users[1].display_name), "Guest");
        g_user_list.users[1].avatar_path[0] = '\0';
        snprintf(g_user_list.users[1].wallpaper_path, sizeof(g_user_list.users[1].wallpaper_path),
                 "/System/Resources/wallpaper.png");
        g_user_list.users[1].is_guest = 1;
    }

    load_user_avatars();
}

static uint32_t g_sys_txid = 3200u;

static zx_status_t wait_sys_reply(uint32_t expected_txid, uint8_t* rb, uint32_t rb_cap,
                                  uint32_t* out_ab, uint64_t timeout_ns) {
    uint64_t deadline = zx_clock_get_monotonic() + timeout_ns;
    for (int tries = 0; tries < 8; ++tries) {
        zx_signals_t obs = 0;
        zx_status_t st = zx_object_wait_one(g_login_sys_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                                            deadline, &obs);
        if (st != ZX_OK) return st;
        if (!(obs & ZX_CHANNEL_READABLE)) return ZX_ERR_PEER_CLOSED;
        uint32_t ab = 0, ah = 0;
        st = zx_channel_read(g_login_sys_ch, 0, rb, NULL, rb_cap, 0, &ab, &ah);
        if (st != ZX_OK) return st;
        if (ab >= sizeof(iris_msg_hdr_t)) {
            const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
            if (rep->txid == expected_txid) {
                if (out_ab) *out_ab = ab;
                return ZX_OK;
            }
        }
    }
    return ZX_ERR_TIMED_OUT;
}

static void fetch_active_sessions(void) {
    memset(&g_active_sessions, 0, sizeof(g_active_sessions));
    if (!g_has_ever_logged_in || g_login_sys_ch == ZX_HANDLE_INVALID) return;
    uint32_t tx = ++g_sys_txid;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_SESSIONS, tx, 0);
    if (zx_channel_write(g_login_sys_ch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return;
    uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_list_resp_t) + 64] __attribute__((aligned(8)));
    uint32_t ab = 0;
    if (wait_sys_reply(tx, rb, sizeof(rb), &ab, 2000000000ULL) == ZX_OK &&
        ab >= sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_list_resp_t)) {
        const iris_msg_hdr_t* rh = (const iris_msg_hdr_t*)rb;
        if (rh->status == ZX_OK) {
            memcpy(&g_active_sessions, rb + sizeof(iris_msg_hdr_t), sizeof(g_active_sessions));
        }
    }
}

static bool is_user_signed_in(const char* username) {
    if (!username || username[0] == '\0') return false;
    for (uint32_t i = 0; i < g_active_sessions.count && i < 8u; ++i) {
        if (strcmp(g_active_sessions.sessions[i].username, username) == 0) return true;
    }
    return false;
}

static zx_status_t send_sys_op_with_handle(uint32_t opcode, const void* payload, uint32_t plen,
                                           zx_handle_t hnd, uint32_t* out_session_id) {
    if (g_login_sys_ch == ZX_HANDLE_INVALID) {
        if (hnd != ZX_HANDLE_INVALID) zx_handle_close(hnd);
        return ZX_ERR_UNAVAILABLE;
    }
    if (plen > 256) {
        if (hnd != ZX_HANDLE_INVALID) zx_handle_close(hnd);
        return ZX_ERR_INVALID_ARGS;
    }
    uint32_t tx = ++g_sys_txid;
    uint8_t buf[sizeof(iris_msg_hdr_t) + 256] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)buf;
    iris_msg_hdr_init(hdr, IRIS_PROTO_SYSTEM, opcode, tx, plen);
    if (plen > 0 && payload) memcpy(buf + sizeof(iris_msg_hdr_t), payload, plen);
    uint32_t nh = (hnd != ZX_HANDLE_INVALID) ? 1u : 0u;
    zx_status_t st = zx_channel_write(g_login_sys_ch, 0, buf,
                                      (uint32_t)(sizeof(iris_msg_hdr_t) + plen),
                                      nh ? &hnd : NULL, nh);
    if (st != ZX_OK) return st;

    uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_list_resp_t) + 64] __attribute__((aligned(8)));
    uint32_t ab = 0;
    st = wait_sys_reply(tx, rb, sizeof(rb), &ab, 10000000000ULL);
    if (st != ZX_OK || ab < sizeof(iris_msg_hdr_t)) return (st != ZX_OK) ? st : ZX_ERR_IO;
    const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
    if (out_session_id && ab >= sizeof(iris_msg_hdr_t) + sizeof(iris_sys_session_login_resp_t)) {
        const iris_sys_session_login_resp_t* lrp = (const iris_sys_session_login_resp_t*)(rb + sizeof(iris_msg_hdr_t));
        *out_session_id = lrp->session_id;
    }
    return rep->status;
}

static zx_status_t send_sys_op(uint32_t opcode, const void* payload, uint32_t plen) {
    return send_sys_op_with_handle(opcode, payload, plen, ZX_HANDLE_INVALID, NULL);
}

static zx_status_t attempt_user_login(int idx, const char* passphrase, size_t plen) {
    if (idx < 0 || (uint32_t)idx >= g_user_list.count || g_login_fs_ch == ZX_HANDLE_INVALID) {
        return ZX_ERR_INVALID_ARGS;
    }
    const iris_user_profile_info_t* u = &g_user_list.users[idx];

    static uint32_t txid = 3300;
    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_fs_user_login_req_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)buf;
    iris_fs_user_login_req_t* req = (iris_fs_user_login_req_t*)(buf + sizeof(iris_msg_hdr_t));
    iris_msg_hdr_init(hdr, IRIS_PROTO_FS, IRIS_FS_OP_USER_LOGIN, txid++, sizeof(iris_fs_user_login_req_t));
    memset(req, 0, sizeof(*req));
    req->is_guest = u->is_guest;
    snprintf(req->username, sizeof(req->username), "%s", u->username);
    if (!u->is_guest && passphrase && plen > 0) {
        if (plen >= sizeof(req->passphrase)) plen = sizeof(req->passphrase) - 1;
        req->passphrase_len = (uint32_t)plen;
        memcpy(req->passphrase, passphrase, plen);
    }

    zx_status_t st = zx_channel_write(g_login_fs_ch, 0, buf, sizeof(buf), NULL, 0);
    memset(buf, 0, sizeof(buf));
    if (st != ZX_OK) return st;

    zx_signals_t obs = 0;
    st = zx_object_wait_one(g_login_fs_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                            zx_clock_get_monotonic() + 10000000000ULL, &obs);
    if (st != ZX_OK) return st;
    if (!(obs & ZX_CHANNEL_READABLE)) return ZX_ERR_PEER_CLOSED;

    iris_msg_hdr_t rep;
    uint32_t ab = 0, ah = 0;
    st = zx_channel_read(g_login_fs_ch, 0, &rep, NULL, sizeof(rep), 0, &ab, &ah);
    if (st != ZX_OK) return st;
    if (rep.status != ZX_OK) return rep.status;

    snprintf(g_active_user, sizeof(g_active_user), "%s", u->username);
    snprintf(g_active_display_name, sizeof(g_active_display_name), "%s", u->display_name);
    g_active_is_guest = (u->is_guest != 0);

    /* Snapshot the complete login screen before transitioning to the desktop */
    compositor_capture_boot_splash_frame();

    iris_sys_session_req_t sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.is_guest = u->is_guest;
    snprintf(sreq.username, sizeof(sreq.username), "%s", u->username);
    zx_handle_t term_comp_cli = compositor_create_local_client_channel();
    uint32_t assigned_sid = 0;
    zx_status_t login_spawn_st = send_sys_op_with_handle(IRIS_SYS_OP_SESSION_LOGIN, &sreq, sizeof(sreq),
                                                         term_comp_cli, &assigned_sid);
    if (assigned_sid != 0u) {
        g_active_session_id  = assigned_sid;
        g_has_ever_logged_in = true;
    }
    if (login_spawn_st == ZX_ERR_NO_MEMORY) {
        compositor_show_oom_dialog();
    } else if (login_spawn_st != ZX_OK) {
        char details[256];
        snprintf(details, sizeof(details),
                 "%s\n\nAccount: %s",
                 os_status_message(login_spawn_st), u->username);
        compositor_show_error_dialog("Session Startup Failed", "Unable to start desktop session", details);
    }

    /* Load user's personal or profile wallpaper if present */
    char user_wp[160];
    snprintf(user_wp, sizeof(user_wp), "/Users/%s/wallpaper.png", u->username);
    FILE* f = fopen(user_wp, "rb");
    if (f) {
        fclose(f);
        if (!load_qoi_wallpaper_aspect_fill(user_wp, g_wallpaper_surface, g_fb_width, g_fb_height)) {
            load_qoi_wallpaper_aspect_fill(WALLPAPER_PATH, g_wallpaper_surface, g_fb_width, g_fb_height);
        }
    } else if (u->wallpaper_path[0] != '\0') {
        if (!load_qoi_wallpaper_aspect_fill(u->wallpaper_path, g_wallpaper_surface, g_fb_width, g_fb_height)) {
            load_qoi_wallpaper_aspect_fill(WALLPAPER_PATH, g_wallpaper_surface, g_fb_width, g_fb_height);
        }
    }

    g_login_active = false;
    g_selected_idx = -1;
    memset(g_pw, 0, sizeof(g_pw));
    g_pw_len = 0;
    compositor_begin_boot_to_login_crossfade();
    return ZX_OK;
}

void login_init(zx_handle_t fs_ch, zx_handle_t sys_ctrl_ch) {
    g_login_fs_ch  = fs_ch;
    g_login_sys_ch = sys_ctrl_ch;
}

void login_set_fs_channel(zx_handle_t fs_ch) {
    g_login_fs_ch = fs_ch;
}

void login_show(void) {
    fetch_user_list();
    fetch_active_sessions();
    g_selected_idx = -1;
    memset(g_pw, 0, sizeof(g_pw));
    g_pw_len = 0;
    g_status_msg[0] = '\0';
    g_login_active = true;
    dirty_rect_union(0, 0, g_fb_width, g_fb_height);
}

bool login_is_active(void) {
    return g_login_active;
}

const char* login_active_username(void) {
    return g_active_user;
}

const char* login_active_display_name(void) {
    return g_active_display_name;
}

bool login_active_is_guest(void) {
    return g_active_is_guest;
}

void login_trigger_logout(void) {
    compositor_capture_boot_splash_frame();
    send_sys_op(IRIS_SYS_OP_SESSION_LOGOUT, NULL, 0);
    load_qoi_wallpaper_aspect_fill(WALLPAPER_PATH, g_wallpaper_surface, g_fb_width, g_fb_height);
    login_show();
    compositor_begin_boot_to_login_crossfade();
}

zx_status_t login_spawn_session_app(const char* app_id, const char* bin_path) {
    if (!app_id || app_id[0] == '\0' || !bin_path || bin_path[0] == '\0') {
        return ZX_ERR_INVALID_ARGS;
    }
    if (g_login_sys_ch == ZX_HANDLE_INVALID) {
        return ZX_ERR_UNAVAILABLE;
    }
    iris_sys_spawn_app_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.app_id, sizeof(req.app_id), "%s", app_id);
    snprintf(req.bin_path, sizeof(req.bin_path), "%s", bin_path);
    zx_handle_t comp_cli = compositor_create_local_client_channel();
    return send_sys_op_with_handle(IRIS_SYS_OP_SPAWN_APP, &req, sizeof(req), comp_cli, NULL);
}

zx_status_t login_list_running_apps(iris_sys_app_info_t* out, uint32_t max_count, uint32_t* out_count) {
    if (out_count) *out_count = 0;
    if (!out || max_count == 0 || g_login_sys_ch == ZX_HANDLE_INVALID) return ZX_ERR_INVALID_ARGS;
    static uint32_t txid = 3500;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_APPS, txid++, 0);
    zx_status_t st = zx_channel_write(g_login_sys_ch, 0, &req, sizeof(req), NULL, 0);
    if (st != ZX_OK) return st;
    zx_signals_t obs = 0;
    st = zx_object_wait_one(g_login_sys_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                            zx_clock_get_monotonic() + 3000000000ULL, &obs);
    if (st != ZX_OK) return st;
    if (!(obs & ZX_CHANNEL_READABLE)) return ZX_ERR_PEER_CLOSED;
    uint8_t buf[sizeof(iris_msg_hdr_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    st = zx_channel_read(g_login_sys_ch, 0, buf, NULL, sizeof(buf), 0, &ab, &ah);
    if (st != ZX_OK || ab < sizeof(iris_msg_hdr_t)) return (st != ZX_OK) ? st : ZX_ERR_IO;
    const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)buf;
    if (rep->status != ZX_OK) return rep->status;
    uint32_t avail = (ab - (uint32_t)sizeof(iris_msg_hdr_t)) / (uint32_t)sizeof(iris_sys_app_info_t);
    if (avail > max_count) avail = max_count;
    if (avail > 0) {
        memcpy(out, buf + sizeof(iris_msg_hdr_t), avail * sizeof(iris_sys_app_info_t));
    }
    if (out_count) *out_count = avail;
    return ZX_OK;
}

zx_status_t login_kill_app(uint64_t pid) {
    if (pid == 0 || g_login_sys_ch == ZX_HANDLE_INVALID) return ZX_ERR_INVALID_ARGS;
    iris_sys_kill_app_req_t req;
    req.pid = pid;
    return send_sys_op(IRIS_SYS_OP_KILL_APP, &req, sizeof(req));
}

static void draw_square_avatar(uint32_t* dst, uint32_t fb_w, uint32_t fb_h,
                               int32_t x, int32_t y, int32_t sz,
                               const uint32_t* src_rgb) {
    if (!dst || !src_rgb || sz <= 0) return;
    for (int32_t dy = 0; dy < sz; ++dy) {
        int32_t sy = y + dy;
        if (sy < 0 || (uint32_t)sy >= fb_h) continue;
        int32_t ty = (dy * AVATAR_SIZE) / sz;
        if (ty >= AVATAR_SIZE) ty = AVATAR_SIZE - 1;
        uint32_t* drow = dst + (size_t)sy * fb_w;
        for (int32_t dx = 0; dx < sz; ++dx) {
            int32_t sx = x + dx;
            if (sx < 0 || (uint32_t)sx >= fb_w) continue;
            int32_t tx = (dx * AVATAR_SIZE) / sz;
            if (tx >= AVATAR_SIZE) tx = AVATAR_SIZE - 1;
            drow[sx] = 0xFF000000u | src_rgb[ty * AVATAR_SIZE + tx];
        }
    }
}

static void draw_metro_rect(uint32_t* dst, uint32_t fb_w, uint32_t fb_h,
                            int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb) {
    if (!dst || w <= 0 || h <= 0) return;
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = (x + w > (int32_t)fb_w) ? (int32_t)fb_w : (x + w);
    int32_t y1 = (y + h > (int32_t)fb_h) ? (int32_t)fb_h : (y + h);
    for (int32_t row = y0; row < y1; ++row) {
        uint32_t* p = dst + (size_t)row * fb_w;
        for (int32_t col = x0; col < x1; ++col) {
            p[col] = argb;
        }
    }
}

static int login_hit_test(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h) {
    const int32_t mid_x = (int32_t)fb_w / 2;
    const int32_t mid_y = (int32_t)fb_h / 2;

    if (g_confirm_power_op != 0) {
        int32_t dy = mid_y + 12;
        if (my >= dy && my < dy + 34) {
            if (mx >= mid_x - 116 && mx < mid_x - 8) return 5; /* Confirm */
            if (mx >= mid_x + 8   && mx < mid_x + 116) return 6; /* Cancel */
        }
        return 0;
    }

    if (my >= (int32_t)fb_h - 56 && my <= (int32_t)fb_h - 14) {
        if (mx >= (int32_t)fb_w - 96 && mx < (int32_t)fb_w - 56) return 3; /* Restart */
        if (mx >= (int32_t)fb_w - 56 && mx <= (int32_t)fb_w - 16) return 4; /* Shutdown */
    }

    if (g_selected_idx >= 0 && (uint32_t)g_selected_idx < g_user_list.count &&
        !g_user_list.users[g_selected_idx].is_guest) {
        const int32_t av_x = mid_x - 210;
        const int32_t av_y = mid_y - 72;
        int32_t back_cx = av_x - 36;
        int32_t back_cy = av_y + 18;
        int32_t bdx = mx - back_cx;
        int32_t bdy = my - back_cy;
        if (bdx * bdx + bdy * bdy <= 22 * 22) return 1; /* Back */
        int32_t sub_x = av_x + 120 + 24 + 240;
        int32_t sub_y = av_y + 48;
        if (mx >= sub_x && mx <= sub_x + 34 && my >= sub_y && my <= sub_y + 34) return 2; /* Submit */
        return 0;
    }

    const int32_t tile_sz = 112;
    const int32_t tile_gap = 48;
    uint32_t cnt = g_user_list.count;
    if (cnt > 0) {
        int32_t total_w = (int32_t)cnt * tile_sz + (int32_t)(cnt - 1u) * tile_gap;
        int32_t start_x = mid_x - total_w / 2;
        int32_t tile_y  = mid_y - 72;
        for (uint32_t i = 0; i < cnt; ++i) {
            int32_t tx = start_x + (int32_t)i * (tile_sz + tile_gap);
            if (mx >= tx && mx <= tx + tile_sz && my >= tile_y && my <= tile_y + tile_sz + 36) {
                return 100 + (int)i;
            }
        }
    }
    return 0;
}

static void draw_aa_dot(uint32_t* dst, uint32_t fb_w, uint32_t fb_h,
                        float cx, float cy, float r, uint8_t alpha) {
    if (!dst || alpha == 0) return;
    int32_t x0 = (int32_t)floorf(cx - r - 1.5f);
    int32_t y0 = (int32_t)floorf(cy - r - 1.5f);
    int32_t x1 = (int32_t)ceilf(cx + r + 1.5f);
    int32_t y1 = (int32_t)ceilf(cy + r + 1.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)fb_w) x1 = (int32_t)fb_w;
    if (y1 > (int32_t)fb_h) y1 = (int32_t)fb_h;
    for (int32_t py = y0; py < y1; ++py) {
        float dy = ((float)py + 0.5f) - cy;
        uint32_t* row = dst + (size_t)py * fb_w;
        for (int32_t px = x0; px < x1; ++px) {
            float dx = ((float)px + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy * dy);
            float cov = (r + 0.5f) - dist;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            uint32_t a = (uint32_t)(cov * (float)alpha + 0.5f);
            if (a == 0) continue;
            uint32_t d = row[px];
            uint32_t ia = 255u - a;
            uint32_t nr = (255u * a + ((d >> 16) & 0xFFu) * ia) / 255u;
            uint32_t ng = (255u * a + ((d >> 8)  & 0xFFu) * ia) / 255u;
            uint32_t nb = (255u * a + (d & 0xFFu) * ia) / 255u;
            row[px] = 0xFF000000u | (nr << 16) | (ng << 8) | nb;
        }
    }
}

static void draw_win_spinner(uint32_t* dst, uint32_t fb_w, uint32_t fb_h,
                             float cx, float cy, float radius, float t_sec) {
    const float k_pi = 3.14159265f;
    const float cycle = 1.4f;
    for (int d = 0; d < 5; ++d) {
        float raw = (t_sec - (float)d * 0.085f) / cycle;
        if (raw < 0.0f) continue;
        float p = raw - floorf(raw);
        /* Authentic Windows 8/10 orbital easing: slow at top, fast through bottom */
        float eased = p - 0.135f * sinf(2.0f * k_pi * p);
        float angle = -k_pi * 0.5f + 2.0f * k_pi * eased;
        float dx = cx + radius * cosf(angle);
        float dy = cy + radius * sinf(angle);
        uint8_t a = 255u;
        if (p < 0.06f) a = (uint8_t)(255.0f * (p / 0.06f));
        else if (p > 0.94f) a = (uint8_t)(255.0f * ((1.0f - p) / 0.06f));
        draw_aa_dot(dst, fb_w, fb_h, dx, dy, 2.1f, a);
    }
}

void login_render(uint32_t* dst_pixels, pixman_image_t* dst_surface,
                  uint32_t fb_w, uint32_t fb_h) {
    (void)dst_surface;
    if (!g_login_active || !dst_pixels) return;

    const int32_t mid_x = (int32_t)fb_w / 2;
    const int32_t mid_y = (int32_t)fb_h / 2;

    if (g_power_anim_op != 0) {
        if (g_power_anim_black) {
            draw_metro_rect(dst_pixels, fb_w, fb_h, 0, 0, (int32_t)fb_w, (int32_t)fb_h, 0xFF000000u);
            return;
        }
        draw_metro_rect(dst_pixels, fb_w, fb_h, 0, 0, (int32_t)fb_w, (int32_t)fb_h, UI_COLOR_ACCENT);
        const char* msg = (g_power_anim_op == IRIS_SYS_OP_REBOOT) ? "Restarting..." : "Shutting down...";
        int32_t tw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, 20, msg);
        int32_t total_w = 28 + 16 + tw;
        int32_t sx = mid_x - total_w / 2;
        draw_win_spinner(dst_pixels, fb_w, fb_h, (float)(sx + 13), (float)mid_y, 11.0f, g_power_anim_t);
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, sx + 44, mid_y - 12,
                        20, FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, msg, 0xFFFFFFFFu);
        return;
    }

    if (g_selected_idx >= 0 && (uint32_t)g_selected_idx < g_user_list.count &&
        !g_user_list.users[g_selected_idx].is_guest) {
        const int32_t av_sz = 120;
        const int32_t av_x  = mid_x - 210;
        const int32_t av_y  = mid_y - 72;

        /* Circular white back button with hover & active press states */
        int32_t back_cx = av_x - 36;
        int32_t back_cy = av_y + 18;
        bool back_hov = (g_hover_btn == 1);
        bool back_act = (g_pressed_btn == 1 && g_hover_btn == 1);
        uint32_t back_fill = back_act ? 0xFFFFFFFFu : (back_hov ? 0xFF1A7FD4u : UI_COLOR_ACCENT);
        uint32_t back_fg   = back_act ? UI_COLOR_ACCENT : 0xFFFFFFFFu;
        fill_circle_over(dst_pixels, fb_w, fb_h, back_cx, back_cy, 18, 0xFFFFFFFFu);
        fill_circle_over(dst_pixels, fb_w, fb_h, back_cx, back_cy, 16, back_fill);
        draw_material_icon(dst_pixels, fb_w, fb_h, back_cx - 10, back_cy - 10, 20, 0xE5C4u, back_fg);

        /* Sharp 120x120 square user avatar (0px radius) */
        if (g_avatar_bufs[g_selected_idx]) {
            draw_square_avatar(dst_pixels, fb_w, fb_h, av_x, av_y, av_sz, g_avatar_bufs[g_selected_idx]);
        } else {
            draw_metro_rect(dst_pixels, fb_w, fb_h, av_x, av_y, av_sz, av_sz, 0xFF4A4E57u);
            draw_material_icon(dst_pixels, fb_w, fb_h, av_x + 28, av_y + 28, 64, 0xE7FDu, 0xFFFFFFFFu);
        }

        int32_t right_x = av_x + av_sz + 24;
        const char* dname = g_user_list.users[g_selected_idx].display_name;
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, right_x, av_y + 2,
                        28, FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, dname, 0xFFFFFFFFu);

        int32_t box_w = 240;
        int32_t box_h = 34;
        int32_t box_x = right_x;
        int32_t box_y = av_y + 48;

        /* White 0px-radius password box + inline -> submit button with hover/active state */
        draw_metro_rect(dst_pixels, fb_w, fb_h, box_x, box_y, box_w, box_h, 0xFFFFFFFFu);
        draw_metro_rect(dst_pixels, fb_w, fb_h, box_x + box_w, box_y, box_h, box_h, 0xFFFFFFFFu);
        bool sub_hov = (g_hover_btn == 2);
        bool sub_act = (g_pressed_btn == 2 && g_hover_btn == 2);
        uint32_t sub_bg = sub_act ? 0xFF003B70u : (sub_hov ? 0xFF1A7FD4u : UI_COLOR_ACCENT_HOVER);
        draw_metro_rect(dst_pixels, fb_w, fb_h, box_x + box_w + 2, box_y + 2, box_h - 4, box_h - 4, sub_bg);
        draw_material_icon(dst_pixels, fb_w, fb_h, box_x + box_w + 7, box_y + 7, 20, 0xE5C8u, 0xFFFFFFFFu);

        char masked[40];
        size_t vis = (g_pw_len < 32) ? g_pw_len : 32;
        memset(masked, '*', vis);
        masked[vis] = '\0';
        if (vis > 0) {
            draw_text_ft_ex(dst_pixels, fb_w, fb_h, box_x + 10, box_y + 8, 16,
                            FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, masked, UI_COLOR_TEXT_PRIMARY);
        } else {
            draw_text_ft_ex(dst_pixels, fb_w, fb_h, box_x + 10, box_y + 9, 13,
                            FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false,
                            "Password", UI_COLOR_TEXT_MUTED);
        }

        /* Blinking 2px text caret positioned at g_pw_cursor */
        if (g_caret_visible) {
            size_t cpos = (g_pw_cursor <= vis) ? g_pw_cursor : vis;
            char prefix[40];
            memset(prefix, '*', cpos);
            prefix[cpos] = '\0';
            int32_t cx_off = (cpos > 0)
                ? measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, 16, prefix)
                : 0;
            if (cx_off > box_w - 18) cx_off = box_w - 18;
            draw_metro_rect(dst_pixels, fb_w, fb_h, box_x + 10 + cx_off, box_y + 7, 2, 20, UI_COLOR_TEXT_PRIMARY);
        }

        const char* st_txt = (g_status_msg[0] != '\0') ? g_status_msg : "Press Enter to sign in (dev: irisos)";
        uint32_t st_col = (g_status_msg[0] != '\0') ? g_status_col : 0xE6FFFFFFu;
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, box_x, box_y + 44,
                        13, FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, st_txt, st_col);
    } else {
        /* Account picker: full-screen Metro Cobalt with sharp 112x112 square user tiles */
        const int32_t tile_sz = 112;
        const int32_t tile_gap = 48;
        uint32_t cnt = g_user_list.count;
        if (cnt > 0) {
            int32_t total_w = (int32_t)cnt * tile_sz + (int32_t)(cnt - 1u) * tile_gap;
            int32_t start_x = mid_x - total_w / 2;
            int32_t tile_y  = mid_y - 72;

            for (uint32_t i = 0; i < cnt; ++i) {
                int id = 100 + (int)i;
                bool hov = (g_hover_btn == id);
                bool act = (g_pressed_btn == id && g_hover_btn == id);
                int32_t tx = start_x + (int32_t)i * (tile_sz + tile_gap);
                int32_t inset = act ? 3 : 0;
                int32_t draw_sz = tile_sz - (inset * 2);

                if (hov) {
                    draw_metro_rect(dst_pixels, fb_w, fb_h, tx - 3, tile_y - 3, tile_sz + 6, tile_sz + 6, 0xFFFFFFFFu);
                }
                if (g_user_list.users[i].is_guest) {
                    draw_metro_rect(dst_pixels, fb_w, fb_h, tx + inset, tile_y + inset, draw_sz, draw_sz, 0xFF00529Bu);
                    draw_material_icon(dst_pixels, fb_w, fb_h, tx + 28, tile_y + 28, 56, 0xE8F9u, 0xFFFFFFFFu);
                } else if (g_avatar_bufs[i]) {
                    draw_square_avatar(dst_pixels, fb_w, fb_h, tx + inset, tile_y + inset, draw_sz, g_avatar_bufs[i]);
                } else {
                    draw_metro_rect(dst_pixels, fb_w, fb_h, tx + inset, tile_y + inset, draw_sz, draw_sz, 0xFF4A4E57u);
                    draw_material_icon(dst_pixels, fb_w, fb_h, tx + 28, tile_y + 28, 56, 0xE7FDu, 0xFFFFFFFFu);
                }
                const char* dname = g_user_list.users[i].display_name;
                int32_t nw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, 16, dname);
                draw_text_ft_ex(dst_pixels, fb_w, fb_h, tx + (tile_sz - nw) / 2, tile_y + tile_sz + 14,
                                16, FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, dname, 0xFFFFFFFFu);
                if (is_user_signed_in(g_user_list.users[i].username)) {
                    const char* st_lbl = "Signed in";
                    int32_t sw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, 11, st_lbl);
                    draw_text_ft_ex(dst_pixels, fb_w, fb_h, tx + (tile_sz - sw) / 2, tile_y + tile_sz + 36,
                                    11, FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, st_lbl, 0xFFB8DCFAu);
                }
            }
        }
    }

    /* Bottom-right: crisp white Restart & Power icons with hover/active highlight */
    if (g_hover_btn == 3) {
        draw_metro_rect(dst_pixels, fb_w, fb_h, (int32_t)fb_w - 94, (int32_t)fb_h - 54, 38, 38,
                        (g_pressed_btn == 3) ? 0xFF003B70u : 0xFF1A7FD4u);
    }
    draw_material_icon(dst_pixels, fb_w, fb_h, (int32_t)fb_w - 86, (int32_t)fb_h - 46, 22, 0xF053u, 0xFFFFFFFFu);

    if (g_hover_btn == 4) {
        draw_metro_rect(dst_pixels, fb_w, fb_h, (int32_t)fb_w - 54, (int32_t)fb_h - 54, 38, 38,
                        (g_pressed_btn == 4) ? 0xFF991B1Bu : UI_COLOR_DANGER);
    }
    draw_material_icon(dst_pixels, fb_w, fb_h, (int32_t)fb_w - 46, (int32_t)fb_h - 46, 22, 0xE8ACu, 0xFFFFFFFFu);

    /* Hover Tooltips on login screen controls */
    const char* tip = NULL;
    int32_t tip_x = 0, tip_y = 0;
    if (g_confirm_power_op == 0) {
        if (g_hover_btn == 1)      { tip = "Switch account"; tip_x = mid_x - 270; tip_y = mid_y - 104; }
        else if (g_hover_btn == 2) { tip = "Sign in";        tip_x = mid_x + 170; tip_y = mid_y - 54; }
        else if (g_hover_btn == 3) { tip = "Restart";        tip_x = (int32_t)fb_w - 110; tip_y = (int32_t)fb_h - 84; }
        else if (g_hover_btn == 4) { tip = "Shut down";      tip_x = (int32_t)fb_w - 90;  tip_y = (int32_t)fb_h - 84; }
    }
    if (tip) {
        int32_t tw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, 11, tip);
        draw_metro_rect(dst_pixels, fb_w, fb_h, tip_x, tip_y, tw + 16, 24, 0xFF1F242Du);
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, tip_x + 8, tip_y + 5, 11,
                        FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, tip, 0xFFFFFFFFu);
    }

    /* Inline Metro Power Confirmation Modal (prevents accidental instant poweroff) */
    if (g_confirm_power_op != 0) {
        int32_t mw = 340, mh = 128;
        int32_t mx0 = mid_x - mw / 2, my0 = mid_y - mh / 2;
        draw_metro_rect(dst_pixels, fb_w, fb_h, mx0 - 1, my0 - 1, mw + 2, mh + 2, 0xFFFFFFFFu);
        draw_metro_rect(dst_pixels, fb_w, fb_h, mx0, my0, mw, mh, 0xFF171B22u);
        const char* prompt = (g_confirm_power_op == IRIS_SYS_OP_REBOOT)
                                 ? (g_active_sessions.count > 0 ? "Users are signed in. Restart?" : "Restart irisOS now?")
                                 : (g_active_sessions.count > 0 ? "Users are signed in. Shut down?" : "Shut down irisOS now?");
        int32_t pw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, 18, prompt);
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, mid_x - pw / 2, my0 + 22, 18,
                        FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, prompt, 0xFFFFFFFFu);

        int32_t by = mid_y + 12;
        uint32_t c_bg = (g_pressed_btn == 5 && g_hover_btn == 5) ? 0xFF991B1Bu :
                        (g_hover_btn == 5) ? 0xFFD93829u : UI_COLOR_DANGER;
        draw_metro_rect(dst_pixels, fb_w, fb_h, mid_x - 116, by, 108, 34, c_bg);
        const char* c_lbl = (g_confirm_power_op == IRIS_SYS_OP_REBOOT) ? "Restart" : "Shut down";
        int32_t cw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, 13, c_lbl);
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, mid_x - 116 + (108 - cw) / 2, by + 9, 13,
                        FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, c_lbl, 0xFFFFFFFFu);

        uint32_t x_bg = (g_pressed_btn == 6 && g_hover_btn == 6) ? 0xFF3A4252u :
                        (g_hover_btn == 6) ? 0xFF2D3442u : 0xFF232832u;
        draw_metro_rect(dst_pixels, fb_w, fb_h, mid_x + 8, by, 108, 34, x_bg);
        int32_t xw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, 13, "Cancel");
        draw_text_ft_ex(dst_pixels, fb_w, fb_h, mid_x + 8 + (108 - xw) / 2, by + 9, 13,
                        FONT_FAMILY_SANS, FONT_WEIGHT_REGULAR, false, "Cancel", 0xFFFFFFFFu);
    }
}

void login_handle_hover(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h) {
    if (!g_login_active) return;
    int h = login_hit_test(mx, my, fb_w, fb_h);
    uint32_t desired = (h != 0) ? WL_CURSOR_HAND : WL_CURSOR_ARROW;
    if (h == 0 && g_selected_idx >= 0 && (uint32_t)g_selected_idx < g_user_list.count &&
        !g_user_list.users[g_selected_idx].is_guest && g_confirm_power_op == 0) {
        int32_t box_x = (int32_t)fb_w / 2 - 210 + 120 + 24;
        int32_t box_y = (int32_t)fb_h / 2 - 72 + 48;
        if (mx >= box_x && mx < box_x + 240 && my >= box_y && my < box_y + 34) {
            desired = WL_CURSOR_IBEAM;
        }
    }
    compositor_set_cursor_shape(desired);
    if (h != g_hover_btn) {
        g_hover_btn = h;
        dirty_rect_union(0, 0, fb_w, fb_h);
    }
}

bool login_handle_click(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h) {
    if (taskbar_wake_from_sleep()) {
        compositor_invalidate_crossfade_target();
        return true;
    }
    if (!g_login_active) return false;
    g_hover_btn   = login_hit_test(mx, my, fb_w, fb_h);
    g_pressed_btn = g_hover_btn;
    if (g_pressed_btn != 0) {
        dirty_rect_union(0, 0, fb_w, fb_h);
    }
    return true;
}

void login_handle_mouse_up(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h) {
    if (!g_login_active) return;
    int hit = login_hit_test(mx, my, fb_w, fb_h);
    int pressed = g_pressed_btn;
    g_pressed_btn = 0;
    g_hover_btn = hit;
    dirty_rect_union(0, 0, fb_w, fb_h);

    /* Only trigger action if released on the SAME button that was pressed */
    if (pressed == 0 || hit != pressed) return;

    if (hit == 3) {
        g_confirm_power_op = IRIS_SYS_OP_REBOOT;
    } else if (hit == 4) {
        g_confirm_power_op = IRIS_SYS_OP_SHUTDOWN;
    } else if (hit == 5 && g_confirm_power_op != 0) {
        uint32_t op = g_confirm_power_op;
        g_confirm_power_op = 0;
        g_power_anim_op = op;
        g_power_anim_black = false;
        g_power_anim_t = 0.0f;
        compositor_invalidate_crossfade_target();
        composite_and_flush(0, 0, fb_w, fb_h);

        const char* msg = (op == IRIS_SYS_OP_REBOOT) ? "Restarting..." : "Shutting down...";
        int32_t tw = measure_text_ft_ex(FONT_FAMILY_SANS, FONT_WEIGHT_LIGHT, false, 20, msg);
        int32_t sx = (int32_t)fb_w / 2 - (28 + 16 + tw) / 2;
        int32_t box_x = sx - 5;
        int32_t box_y = (int32_t)fb_h / 2 - 18;
        uint64_t t0_ns = zx_clock_get_monotonic();
        for (;;) {
            uint64_t elapsed = zx_clock_get_monotonic() - t0_ns;
            if (elapsed >= 1500000000ULL) break;
            g_power_anim_t = (float)elapsed / 1000000000.0f;
            composite_and_flush(box_x, box_y, 36, 36);
            zx_nanosleep(zx_deadline_after(16000000ULL));
        }
        g_power_anim_black = true;
        compositor_invalidate_crossfade_target();
        composite_and_flush(0, 0, fb_w, fb_h);
        zx_nanosleep(zx_deadline_after(300000000ULL));
        send_sys_op(op, NULL, 0);
    } else if (hit == 6) {
        g_confirm_power_op = 0;
    } else if (hit == 1) {
        g_selected_idx = -1;
        memset(g_pw, 0, sizeof(g_pw));
        g_pw_len = 0;
        g_pw_cursor = 0;
        g_status_msg[0] = '\0';
        compositor_invalidate_crossfade_target();
    } else if (hit == 2) {
        login_handle_key('\n');
    } else if (hit >= 100 && (uint32_t)(hit - 100) < g_user_list.count) {
        int idx = hit - 100;
        if (g_user_list.users[idx].is_guest) {
            attempt_user_login(idx, NULL, 0);
        } else {
            g_selected_idx = idx;
            memset(g_pw, 0, sizeof(g_pw));
            g_pw_len = 0;
            g_pw_cursor = 0;
            g_caret_visible = true;
            g_last_caret_ns = zx_clock_get_monotonic();
            g_status_msg[0] = '\0';
            g_status_col = 0xFFFFFFFFu;
            compositor_invalidate_crossfade_target();
        }
    }
}

void login_tick_caret(void) {
    if (!g_login_active || g_selected_idx < 0) return;
    uint64_t now = zx_clock_get_monotonic();
    if (now - g_last_caret_ns >= 500000000ULL) { /* 500ms blink */
        g_last_caret_ns = now;
        g_caret_visible = !g_caret_visible;
        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
    }
}

void login_handle_special_key(uint16_t code) {
    if (!g_login_active || g_selected_idx < 0) return;
    bool changed = false;
    if (code == 105u /* KEY_LEFT */) {
        if (g_pw_cursor > 0) { g_pw_cursor--; changed = true; }
    } else if (code == 106u /* KEY_RIGHT */) {
        if (g_pw_cursor < g_pw_len) { g_pw_cursor++; changed = true; }
    } else if (code == 102u /* KEY_HOME */) {
        if (g_pw_cursor != 0) { g_pw_cursor = 0; changed = true; }
    } else if (code == 107u /* KEY_END */) {
        if (g_pw_cursor != g_pw_len) { g_pw_cursor = g_pw_len; changed = true; }
    } else if (code == 111u /* KEY_DELETE */) {
        if (g_pw_cursor < g_pw_len) {
            memmove(&g_pw[g_pw_cursor], &g_pw[g_pw_cursor + 1], g_pw_len - g_pw_cursor);
            g_pw_len--;
            changed = true;
        }
    }
    if (changed) {
        g_caret_visible = true;
        g_last_caret_ns = zx_clock_get_monotonic();
        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
    }
}

void login_handle_key(char ch) {
    if (!g_login_active || g_selected_idx < 0) return;

    if (ch == 0x1B) { /* Escape -> back to account picker */
        g_selected_idx = -1;
        memset(g_pw, 0, sizeof(g_pw));
        g_pw_len = 0;
        g_pw_cursor = 0;
        g_status_msg[0] = '\0';
        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
        compositor_invalidate_crossfade_target();
        return;
    }

    if (ch == '\b' || ch == 0x7F) {
        if (g_pw_cursor > 0 && g_pw_len > 0) {
            memmove(&g_pw[g_pw_cursor - 1], &g_pw[g_pw_cursor], g_pw_len - g_pw_cursor + 1);
            g_pw_cursor--;
            g_pw_len--;
            g_caret_visible = true;
            g_last_caret_ns = zx_clock_get_monotonic();
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            compositor_invalidate_crossfade_target();
        }
        return;
    }

    if (ch == '\r' || ch == '\n') {
        snprintf(g_status_msg, sizeof(g_status_msg), "Signing in...");
        g_status_col = 0xFFFFFFFFu;
        compositor_invalidate_crossfade_target();
        composite_and_flush(0, 0, g_fb_width, g_fb_height);

        zx_status_t st = attempt_user_login(g_selected_idx, g_pw, g_pw_len);
        memset(g_pw, 0, sizeof(g_pw));
        g_pw_len = 0;
        g_pw_cursor = 0;
        if (st != ZX_OK) {
            if (st == ZX_ERR_NOT_FOUND || st == ZX_ERR_UNAVAILABLE) {
                snprintf(g_status_msg, sizeof(g_status_msg), "Vault missing - run ./iris reset-data");
            } else if (st == ZX_ERR_ACCESS_DENIED) {
                snprintf(g_status_msg, sizeof(g_status_msg), "The password is incorrect. Try again.");
            } else {
                snprintf(g_status_msg, sizeof(g_status_msg), "Sign-in failed (%d)", (int)st);
            }
            g_status_col = 0xFFFFD6D6u;
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            compositor_invalidate_crossfade_target();
        }
        return;
    }

    if (ch >= 32 && ch < 127 && g_pw_len + 1 < sizeof(g_pw)) {
        memmove(&g_pw[g_pw_cursor + 1], &g_pw[g_pw_cursor], g_pw_len - g_pw_cursor + 1);
        g_pw[g_pw_cursor++] = ch;
        g_pw_len++;
        g_caret_visible = true;
        g_last_caret_ns = zx_clock_get_monotonic();
        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
        compositor_invalidate_crossfade_target();
    }
}
