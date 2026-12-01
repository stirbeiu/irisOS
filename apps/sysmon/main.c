/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/sysmon/main.c
 * Purpose: Native Modern UI System Monitor (/System/Bin/sysmon) built on libui.
 *          Displays live Zircon kernel memory stats and running session apps
 *          from init, with real End Task (IRIS_SYS_OP_KILL_APP) support.
 *
 * Licensing: MIT License. Permissive Zone 1 system application.
 */

#include <ui/ui.h>
#include <iris/ipc.h>
#include <zircon/syscalls.h>
#include <zircon/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern zx_handle_t iris_get_system_channel(void) __attribute__((weak));

typedef struct sysmon_app {
    iris_sys_mem_stats_t mem;
    iris_sys_app_info_t  apps[32];
    uint32_t             num_apps;
    int                  selected_idx;
    int                  hover_id;   /* 1=End Task, 100+i=App row */
    int                  pressed_id;
} sysmon_app_t;

static void refresh_stats(sysmon_app_t* app) {
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return;
    static uint32_t s_tx = 5100u;

    /* 1. Query kernel memory stats */
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_GET_MEM_STATS, ++s_tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, zx_deadline_after(150000000ULL), &obs) == ZX_OK) {
            uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_mem_stats_t)] __attribute__((aligned(8)));
            uint32_t ab = 0, ah = 0;
            if (zx_channel_read(sch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
                memcpy(&app->mem, rb + sizeof(iris_msg_hdr_t), sizeof(app->mem));
            }
        }
    }

    /* 2. Query running session applications */
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_APPS, ++s_tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, zx_deadline_after(150000000ULL), &obs) == ZX_OK) {
            uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(uint32_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
            uint32_t ab = 0, ah = 0;
            if (zx_channel_read(sch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK &&
                ab >= sizeof(iris_msg_hdr_t) + sizeof(uint32_t)) {
                uint32_t cnt = 0;
                memcpy(&cnt, rb + sizeof(iris_msg_hdr_t), sizeof(cnt));
                if (cnt > 32u) cnt = 32u;
                size_t avail = (ab - sizeof(iris_msg_hdr_t) - sizeof(uint32_t)) / sizeof(iris_sys_app_info_t);
                if (cnt > (uint32_t)avail) cnt = (uint32_t)avail;
                app->num_apps = cnt;
                if (cnt > 0) {
                    memcpy(app->apps, rb + sizeof(iris_msg_hdr_t) + sizeof(uint32_t),
                           cnt * sizeof(iris_sys_app_info_t));
                }
                if (app->selected_idx >= (int)cnt) app->selected_idx = -1;
            }
        }
    }
}

static void kill_selected_app(sysmon_app_t* app) {
    if (app->selected_idx < 0 || (uint32_t)app->selected_idx >= app->num_apps) return;
    zx_handle_t sch = (iris_get_system_channel != NULL) ? iris_get_system_channel() : ZX_HANDLE_INVALID;
    if (sch == ZX_HANDLE_INVALID) return;

    uint8_t buf[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_kill_app_req_t)] __attribute__((aligned(8)));
    iris_sys_kill_app_req_t* kreq = (iris_sys_kill_app_req_t*)(buf + sizeof(iris_msg_hdr_t));
    kreq->pid = app->apps[app->selected_idx].pid;
    iris_msg_hdr_init((iris_msg_hdr_t*)buf, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_KILL_APP, 5999u, sizeof(*kreq));
    zx_channel_write(sch, 0, buf, sizeof(buf), NULL, 0);
    app->selected_idx = -1;
    refresh_stats(app);
}

static int hit_test(const sysmon_app_t* app, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    if (app->selected_idx >= 0 &&
        x >= (int32_t)w - 116 && x < (int32_t)w - 16 &&
        y >= (int32_t)h - 44 && y < (int32_t)h - 12) {
        return 1; /* End Task */
    }
    if (y >= 156 && y < (int32_t)h - 56) {
        int row = (y - 156) / 32;
        if (row >= 0 && (uint32_t)row < app->num_apps) return 100 + row;
    }
    return 0;
}

static void on_draw(ui_window_t* win, void* user) {
    sysmon_app_t* app = (sysmon_app_t*)user;
    uint32_t w = ui_window_width(win);
    uint32_t h = ui_window_height(win);

    ui_draw_rect(win, 0, 0, w, h, UI_COLOR_BG_CANVAS);

    /* Header */
    ui_draw_text(win, 20, 14, 24, UI_FONT_WEIGHT_LIGHT, false, false, "System Monitor", UI_COLOR_TEXT_PRIMARY);

    /* Live Memory Usage Bar */
    uint64_t total_mb = app->mem.total_bytes / (1024ULL * 1024ULL);
    uint64_t free_mb  = app->mem.free_bytes  / (1024ULL * 1024ULL);
    uint64_t used_mb  = (total_mb >= free_mb) ? (total_mb - free_mb) : 0;
    uint32_t pct      = (total_mb > 0) ? (uint32_t)((used_mb * 100ULL) / total_mb) : 0;

    char mem_lbl[96];
    snprintf(mem_lbl, sizeof(mem_lbl), "Memory: %llu / %llu MB (%u%% used, %llu MB free)",
             (unsigned long long)used_mb, (unsigned long long)total_mb, pct, (unsigned long long)free_mb);
    ui_draw_text(win, 20, 56, 13, UI_FONT_WEIGHT_REGULAR, false, false, mem_lbl, UI_COLOR_TEXT_SECONDARY);

    uint32_t bar_w = w - 40u;
    uint32_t fill_w = (total_mb > 0) ? (uint32_t)((used_mb * bar_w) / total_mb) : 0;
    if (fill_w > bar_w) fill_w = bar_w;
    ui_draw_rect(win, 20, 80, bar_w, 12, UI_COLOR_BG_SURFACE);
    ui_draw_border(win, 20, 80, bar_w, 12, UI_COLOR_BORDER);
    if (fill_w > 0) {
        uint32_t bar_col = (pct > 85u) ? UI_COLOR_DANGER : UI_COLOR_ACCENT;
        ui_draw_rect(win, 20, 80, fill_w, 12, bar_col);
    }

    /* Running Applications Table */
    ui_draw_text(win, 20, 114, 15, UI_FONT_WEIGHT_LIGHT, false, false, "Running Applications", UI_COLOR_TEXT_PRIMARY);
    ui_draw_rect(win, 0, 142, w, 1, UI_COLOR_BORDER);

    for (uint32_t i = 0; i < app->num_apps; ++i) {
        int32_t ry = 156 + (int32_t)i * 32;
        if (ry + 32 > (int32_t)h - 56) break;
        int id = 100 + (int)i;
        bool sel = ((int)i == app->selected_idx);
        bool hov = (app->hover_id == id);
        if (sel)      ui_draw_rect(win, 0, ry, w, 32, UI_COLOR_BG_ACTIVE);
        else if (hov) ui_draw_rect(win, 0, ry, w, 32, UI_COLOR_BG_HOVER);
        if (sel)      ui_draw_rect(win, 0, ry, 3, 32, UI_COLOR_ACCENT);

        ui_draw_text(win, 20, ry + 8, 13, sel ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, app->apps[i].name, UI_COLOR_TEXT_PRIMARY);
        ui_draw_text(win, 180, ry + 9, 12, UI_FONT_WEIGHT_LIGHT,
                     false, true, app->apps[i].path, UI_COLOR_TEXT_SECONDARY);
    }

    /* Bottom Footer Bar + End Task button */
    ui_draw_rect(win, 0, (int32_t)h - 54, w, 54, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 0, (int32_t)h - 54, w, 1, UI_COLOR_BORDER);

    bool enabled = (app->selected_idx >= 0);
    bool btn_hov = enabled && (app->hover_id == 1);
    bool btn_act = enabled && (app->pressed_id == 1 && btn_hov);
    uint32_t btn_bg = !enabled ? UI_COLOR_BG_HOVER :
                      btn_act  ? 0xFF991B1Bu :
                      btn_hov  ? 0xFFD93829u : UI_COLOR_DANGER;
    uint32_t btn_fg = enabled ? 0xFFFFFFFFu : UI_COLOR_TEXT_MUTED;
    ui_draw_rect(win, (int32_t)w - 116, (int32_t)h - 44, 100, 32, btn_bg);
    ui_draw_text(win, (int32_t)w - 94, (int32_t)h - 35, 13, UI_FONT_WEIGHT_REGULAR,
                 false, false, "End Task", btn_fg);
}

static void on_pointer(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user) {
    sysmon_app_t* app = (sysmon_app_t*)user;
    int hit = hit_test(app, ui_window_width(win), ui_window_height(win), x, y);
    bool changed = (hit != app->hover_id);
    app->hover_id = hit;

    if (pressed) {
        app->pressed_id = hit;
        changed = true;
    } else if (released) {
        int prev = app->pressed_id;
        app->pressed_id = 0;
        changed = true;
        if (prev != 0 && hit == prev) {
            if (hit == 1) {
                kill_selected_app(app);
            } else if (hit >= 100 && (uint32_t)(hit - 100) < app->num_apps) {
                app->selected_idx = hit - 100;
            }
        }
    }
    if (changed) ui_window_invalidate(win);
}

static void on_tick(ui_window_t* win, void* user) {
    sysmon_app_t* app = (sysmon_app_t*)user;
    refresh_stats(app);
    ui_window_invalidate(win);
}

int main(void) {
    ui_window_t* win = ui_window_create("System Monitor", 560u, 420u);
    if (!win) return 1;

    sysmon_app_t app;
    memset(&app, 0, sizeof(app));
    app.selected_idx = -1;
    refresh_stats(&app);

    ui_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_draw    = on_draw;
    cb.on_pointer = on_pointer;
    cb.on_tick    = on_tick;

    ui_window_run(win, &cb, &app, 1000);
    ui_window_destroy(win);
    return 0;
}
