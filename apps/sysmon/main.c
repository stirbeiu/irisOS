/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/sysmon/main.c
 * Purpose: Native Windows 8-style Task Manager (/System/Bin/sysmon) built on libui.
 *          Features Compact ("Fewer details") and Expanded ("More details") modes,
 *          Processes tab with live app list & End task, and Performance tab with
 *          real-time 60-sample scrolling CPU & Memory utilization graphs.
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

#define HIST_LEN         60
#define ICON_TERMINAL    0xEB8Eu
#define ICON_FOLDER      0xE2C7u
#define ICON_MONITOR     0xE8E5u
#define ICON_APPS        0xE5C3u
#define ICON_EXPAND      0xE5CFu
#define ICON_COLLAPSE    0xE5CEu

typedef struct taskmgr_app {
    iris_sys_mem_stats_t mem;
    iris_sys_cpu_stats_t cpu;
    uint64_t             prev_mono_ns;
    uint64_t             prev_idle_ns;
    bool                 has_prev_cpu;

    uint32_t             cpu_pct;
    uint32_t             mem_pct;
    uint8_t              cpu_hist[HIST_LEN];
    uint8_t              mem_hist[HIST_LEN];
    size_t               hist_count;

    iris_sys_app_info_t  apps[32];
    uint32_t             num_apps;

    bool                 expanded;      /* false = Compact (Fewer details), true = Expanded (More details) */
    int                  active_tab;    /* 0 = Processes, 1 = Performance */
    int                  perf_metric;   /* 0 = CPU, 1 = Memory */
    int                  selected_idx;
    int                  hover_id;      /* 1=End Task, 2=More/Fewer details, 10=Proc tab, 11=Perf tab, 20=CPU card, 21=Mem card, 100+i=Row */
    int                  pressed_id;
    int32_t              mouse_x;
    int32_t              mouse_y;
} taskmgr_app_t;

static void push_sample(uint8_t* hist, uint32_t val) {
    if (val > 100u) val = 100u;
    memmove(hist, hist + 1, HIST_LEN - 1);
    hist[HIST_LEN - 1] = (uint8_t)val;
}

static void refresh_stats(taskmgr_app_t* app) {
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
                if (app->mem.total_bytes > 0) {
                    uint64_t used = (app->mem.total_bytes >= app->mem.free_bytes)
                                        ? (app->mem.total_bytes - app->mem.free_bytes)
                                        : 0;
                    app->mem_pct = (uint32_t)((used * 100ULL) / app->mem.total_bytes);
                }
            }
        }
    }

    /* 2. Query real-time Zircon CPU stats */
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_GET_CPU_STATS, ++s_tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, zx_deadline_after(150000000ULL), &obs) == ZX_OK) {
            uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_sys_cpu_stats_t)] __attribute__((aligned(8)));
            uint32_t ab = 0, ah = 0;
            if (zx_channel_read(sch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
                memcpy(&app->cpu, rb + sizeof(iris_msg_hdr_t), sizeof(app->cpu));
                if (app->has_prev_cpu && app->cpu.num_cpus > 0 && app->cpu.monotonic_ns > app->prev_mono_ns) {
                    uint64_t dt = (app->cpu.monotonic_ns - app->prev_mono_ns) * (uint64_t)app->cpu.num_cpus;
                    uint64_t di = (app->cpu.total_idle_ns >= app->prev_idle_ns)
                                      ? (app->cpu.total_idle_ns - app->prev_idle_ns)
                                      : 0;
                    if (di > dt) di = dt;
                    app->cpu_pct = (dt > 0) ? (uint32_t)(((dt - di) * 100ULL) / dt) : 0u;
                }
                app->prev_mono_ns = app->cpu.monotonic_ns;
                app->prev_idle_ns = app->cpu.total_idle_ns;
                app->has_prev_cpu = true;
            }
        }
    }

    push_sample(app->cpu_hist, app->cpu_pct);
    push_sample(app->mem_hist, app->mem_pct);
    if (app->hist_count < HIST_LEN) app->hist_count++;

    /* 3. Query running session applications (payload is directly iris_sys_app_info_t[]) */
    iris_msg_hdr_init(&req, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_LIST_APPS, ++s_tx, 0);
    if (zx_channel_write(sch, 0, &req, sizeof(req), NULL, 0) == ZX_OK) {
        zx_signals_t obs = 0;
        if (zx_object_wait_one(sch, ZX_CHANNEL_READABLE, zx_deadline_after(150000000ULL), &obs) == ZX_OK) {
            uint8_t rb[sizeof(iris_msg_hdr_t) + 32 * sizeof(iris_sys_app_info_t)] __attribute__((aligned(8)));
            uint32_t ab = 0, ah = 0;
            if (zx_channel_read(sch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK &&
                ab >= sizeof(iris_msg_hdr_t)) {
                size_t payload_bytes = ab - sizeof(iris_msg_hdr_t);
                uint32_t cnt = (uint32_t)(payload_bytes / sizeof(iris_sys_app_info_t));
                if (cnt > 32u) cnt = 32u;
                app->num_apps = cnt;
                if (cnt > 0) {
                    memcpy(app->apps, rb + sizeof(iris_msg_hdr_t), cnt * sizeof(iris_sys_app_info_t));
                }
                if (app->selected_idx >= (int)cnt) app->selected_idx = -1;
            }
        }
    }
}

static void kill_selected_app(taskmgr_app_t* app) {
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

static uint32_t app_icon_for_path(const char* path) {
    if (!path) return ICON_APPS;
    if (strstr(path, "terminal")) return ICON_TERMINAL;
    if (strstr(path, "files"))    return ICON_FOLDER;
    if (strstr(path, "sysmon"))   return ICON_MONITOR;
    return ICON_APPS;
}

static uint32_t app_color_for_path(const char* path) {
    (void)path;
    return ui_theme_get_accent();
}

static void draw_graph(ui_window_t* win, int32_t gx, int32_t gy, uint32_t gw, uint32_t gh,
                       const uint8_t* hist, uint32_t line_col, uint32_t fill_col) {
    if (gw < 4u || gh < 4u) return;
    ui_draw_rect(win, gx, gy, gw, gh, UI_COLOR_BG_CANVAS);

    int32_t inner_x0 = gx + 1;
    int32_t inner_y0 = gy + 1;
    int32_t inner_x1 = gx + (int32_t)gw - 2;
    int32_t inner_y1 = gy + (int32_t)gh - 2;
    int32_t inner_w  = inner_x1 - inner_x0;
    int32_t inner_h  = inner_y1 - inner_y0;
    if (inner_w <= 0 || inner_h <= 0) return;

    /* Grid lines (4 horizontal, 6 vertical) strictly inside border */
    for (int i = 1; i < 4; ++i) {
        int32_t ly = inner_y0 + (inner_h * i) / 4;
        ui_draw_rect(win, inner_x0, ly, (uint32_t)(inner_w + 1), 1, 0xFFE5EAF0u);
    }
    for (int i = 1; i < 6; ++i) {
        int32_t lx = inner_x0 + (inner_w * i) / 6;
        ui_draw_rect(win, lx, inner_y0, 1, (uint32_t)(inner_h + 1), 0xFFE5EAF0u);
    }

    /* Smooth per-pixel interpolated fill strictly clipped inside [inner_x0..inner_x1] */
    for (int32_t px = inner_x0; px <= inner_x1; ++px) {
        int32_t rel = px - inner_x0;
        int32_t num = rel * (HIST_LEN - 1);
        int32_t i0  = num / inner_w;
        int32_t rem = num % inner_w;
        if (i0 >= HIST_LEN - 1) { i0 = HIST_LEN - 1; rem = 0; }
        int32_t v0 = (int32_t)hist[i0];
        int32_t v1 = (i0 + 1 < HIST_LEN) ? (int32_t)hist[i0 + 1] : v0;
        int32_t v  = v0 + ((v1 - v0) * rem) / inner_w;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        int32_t py = inner_y1 - (v * inner_h) / 100;
        if (py < inner_y0) py = inner_y0;
        if (py > inner_y1) py = inner_y1;
        if (v > 0) {
            ui_draw_rect_alpha(win, px, py, 1u, (uint32_t)(inner_y1 - py + 1), fill_col);
        }
    }

    /* Crisp polyline strictly clipped inside border */
    for (int i = 1; i < HIST_LEN; ++i) {
        int32_t x0 = inner_x0 + ((i - 1) * inner_w) / (HIST_LEN - 1);
        int32_t x1 = inner_x0 + (i * inner_w) / (HIST_LEN - 1);
        int32_t y0 = inner_y1 - ((int32_t)hist[i - 1] * inner_h) / 100;
        int32_t y1 = inner_y1 - ((int32_t)hist[i] * inner_h) / 100;
        if (y0 < inner_y0) y0 = inner_y0;
        if (y0 > inner_y1) y0 = inner_y1;
        if (y1 < inner_y0) y1 = inner_y0;
        if (y1 > inner_y1) y1 = inner_y1;
        ui_draw_line(win, x0, y0, x1, y1, line_col);
        if (gw >= 120u && y0 < inner_y1 && y1 < inner_y1) {
            ui_draw_line(win, x0, y0 + 1, x1, y1 + 1, line_col);
        }
    }

    ui_draw_border(win, gx, gy, gw, gh, line_col);
}

static int hit_test(const taskmgr_app_t* app, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    /* Footer: More/Fewer details (left) & End task (right) */
    if (y >= (int32_t)h - 46 && y < (int32_t)h - 10) {
        if (x >= 14 && x < 148) return 2; /* More/Fewer details */
        if ((!app->expanded || app->active_tab == 0) &&
            app->selected_idx >= 0 && x >= (int32_t)w - 116 && x < (int32_t)w - 16) {
            return 1; /* End task */
        }
    }
    if (app->expanded) {
        /* Tabs bar (y = 0..34) */
        if (y >= 0 && y < 34) {
            if (x >= 8   && x < 104) return 10; /* Processes */
            if (x >= 104 && x < 214) return 11; /* Performance */
        }
        if (app->active_tab == 0) {
            /* Processes table rows start at y = 84 */
            if (y >= 84 && y < (int32_t)h - 54) {
                int row = (y - 84) / 30;
                if (row >= 0 && (uint32_t)row < app->num_apps) return 100 + row;
            }
        } else {
            /* Performance sidebar cards */
            if (x >= 12 && x < 192) {
                if (y >= 46 && y < 118)  return 20; /* CPU */
                if (y >= 126 && y < 198) return 21; /* Memory */
            }
        }
    } else {
        /* Compact view app rows start at y = 12 */
        if (y >= 12 && y < (int32_t)h - 54) {
            int row = (y - 12) / 36;
            if (row >= 0 && (uint32_t)row < app->num_apps) return 100 + row;
        }
    }
    return 0;
}

static void on_draw(ui_window_t* win, void* user) {
    taskmgr_app_t* app = (taskmgr_app_t*)user;
    uint32_t w = ui_window_width(win);
    uint32_t h = ui_window_height(win);

    ui_draw_rect(win, 0, 0, w, h, UI_COLOR_BG_CANVAS);

    if (!app->expanded) {
        /* Compact Windows 8 Task Manager view */
        for (uint32_t i = 0; i < app->num_apps; ++i) {
            int32_t ry = 12 + (int32_t)i * 36;
            if (ry + 36 > (int32_t)h - 54) break;
            int id = 100 + (int)i;
            bool sel = ((int)i == app->selected_idx);
            bool hov = (app->hover_id == id);
            if (sel)      ui_draw_rect(win, 0, ry, w, 36, UI_COLOR_BG_ACTIVE);
            else if (hov) ui_draw_rect(win, 0, ry, w, 36, UI_COLOR_BG_HOVER);
            if (sel)      ui_draw_rect(win, 0, ry, 3, 36, ui_theme_get_accent());

            ui_draw_rect(win, 18, ry + 6, 24, 24, app_color_for_path(app->apps[i].path));
            ui_draw_icon(win, 22, ry + 10, 16, app_icon_for_path(app->apps[i].path), 0xFFFFFFFFu);
            ui_draw_text(win, 54, ry + 10, 14, sel ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                         false, false, app->apps[i].name, UI_COLOR_TEXT_PRIMARY);
        }
    } else {
        /* Expanded Windows 8 Task Manager: Tabs Bar */
        ui_draw_rect(win, 0, 0, w, 34, UI_COLOR_BG_SURFACE);
        ui_draw_rect(win, 0, 34, w, 1, UI_COLOR_BORDER);

        /* Processes Tab */
        bool t0_act = (app->active_tab == 0);
        if (t0_act) {
            ui_draw_rect(win, 8, 4, 96, 31, UI_COLOR_BG_CANVAS);
            ui_draw_border(win, 8, 4, 96, 31, UI_COLOR_BORDER);
            ui_draw_rect(win, 9, 34, 94, 1, UI_COLOR_BG_CANVAS);
        } else if (app->hover_id == 10) {
            ui_draw_rect(win, 8, 4, 96, 30, UI_COLOR_BG_HOVER);
        }
        ui_draw_text(win, 24, 11, 13, t0_act ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, "Processes", UI_COLOR_TEXT_PRIMARY);

        /* Performance Tab */
        bool t1_act = (app->active_tab == 1);
        if (t1_act) {
            ui_draw_rect(win, 104, 4, 110, 31, UI_COLOR_BG_CANVAS);
            ui_draw_border(win, 104, 4, 110, 31, UI_COLOR_BORDER);
            ui_draw_rect(win, 105, 34, 108, 1, UI_COLOR_BG_CANVAS);
        } else if (app->hover_id == 11) {
            ui_draw_rect(win, 104, 4, 110, 30, UI_COLOR_BG_HOVER);
        }
        ui_draw_text(win, 120, 11, 13, t1_act ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, "Performance", UI_COLOR_TEXT_PRIMARY);

        if (app->active_tab == 0) {
            /* Processes Table Header with live % totals (Windows 8 style) */
            ui_draw_rect(win, 0, 35, w, 48, UI_COLOR_BG_SURFACE);
            ui_draw_rect(win, 0, 83, w, 1, UI_COLOR_BORDER);

            char cpu_hdr[16], mem_hdr[16];
            snprintf(cpu_hdr, sizeof(cpu_hdr), "%u%%", app->cpu_pct);
            snprintf(mem_hdr, sizeof(mem_hdr), "%u%%", app->mem_pct);

            ui_draw_text(win, 18, 60, 12, UI_FONT_WEIGHT_REGULAR, false, false, "Name", UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 210, 60, 12, UI_FONT_WEIGHT_REGULAR, false, false, "PID", UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 286, 40, 16, UI_FONT_WEIGHT_LIGHT, false, false, cpu_hdr, UI_COLOR_TEXT_PRIMARY);
            ui_draw_text(win, 286, 62, 11, UI_FONT_WEIGHT_REGULAR, false, false, "CPU", UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 360, 40, 16, UI_FONT_WEIGHT_LIGHT, false, false, mem_hdr, UI_COLOR_TEXT_PRIMARY);
            ui_draw_text(win, 360, 62, 11, UI_FONT_WEIGHT_REGULAR, false, false, "Memory", UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 444, 60, 12, UI_FONT_WEIGHT_REGULAR, false, false, "Path", UI_COLOR_TEXT_SECONDARY);

            for (uint32_t i = 0; i < app->num_apps; ++i) {
                int32_t ry = 84 + (int32_t)i * 30;
                if (ry + 30 > (int32_t)h - 54) break;
                int id = 100 + (int)i;
                bool sel = ((int)i == app->selected_idx);
                bool hov = (app->hover_id == id);

                /* Windows 8 warm heat-tinted metric columns */
                ui_draw_rect(win, 276, ry, 74, 30, 0xFFFFF8DCu);
                ui_draw_rect(win, 350, ry, 84, 30, 0xFFFEF0B8u);

                if (sel)      ui_draw_rect(win, 0, ry, w, 30, UI_COLOR_BG_ACTIVE);
                else if (hov) ui_draw_rect(win, 0, ry, w, 30, UI_COLOR_BG_HOVER);
                if (sel)      ui_draw_rect(win, 0, ry, 3, 30, ui_theme_get_accent());

                ui_draw_rect(win, 14, ry + 5, 20, 20, app_color_for_path(app->apps[i].path));
                ui_draw_icon(win, 17, ry + 8, 14, app_icon_for_path(app->apps[i].path), 0xFFFFFFFFu);
                ui_draw_text(win, 42, ry + 8, 13, sel ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                             false, false, app->apps[i].name, UI_COLOR_TEXT_PRIMARY);

                char pid_buf[24];
                snprintf(pid_buf, sizeof(pid_buf), "%llu", (unsigned long long)app->apps[i].pid);
                ui_draw_text(win, 210, ry + 8, 12, UI_FONT_WEIGHT_LIGHT, false, true, pid_buf, UI_COLOR_TEXT_SECONDARY);
                ui_draw_text(win, 286, ry + 8, 12, UI_FONT_WEIGHT_LIGHT, false, false, "Active", UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, 360, ry + 8, 12, UI_FONT_WEIGHT_LIGHT, false, false, "Running", UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, 444, ry + 9, 11, UI_FONT_WEIGHT_LIGHT, false, true, app->apps[i].path, UI_COLOR_TEXT_SECONDARY);
            }
        } else {
            /* Performance Tab: Left Metric Cards + Right Live 60s Scrolling Graph */
            ui_draw_rect(win, 0, 35, 202, h - 89, UI_COLOR_BG_SURFACE);
            ui_draw_rect(win, 202, 35, 1, h - 89, UI_COLOR_BORDER);

            /* CPU Sidebar Card */
            uint32_t acc = ui_theme_get_accent();
            uint32_t acc_fill_mini = 0x38000000u | (acc & 0x00FFFFFFu);
            uint32_t acc_fill_main = 0x30000000u | (acc & 0x00FFFFFFu);
            bool c_sel = (app->perf_metric == 0);
            if (c_sel) ui_draw_rect(win, 12, 46, 178, 72, UI_COLOR_BG_ACTIVE);
            else if (app->hover_id == 20) ui_draw_rect(win, 12, 46, 178, 72, UI_COLOR_BG_HOVER);
            if (c_sel) ui_draw_rect(win, 12, 46, 3, 72, acc);
            draw_graph(win, 22, 58, 56, 48, app->cpu_hist, acc, acc_fill_mini);
            char c_sub[32];
            snprintf(c_sub, sizeof(c_sub), "%u%% (%u cores)", app->cpu_pct, app->cpu.num_cpus ? app->cpu.num_cpus : 1u);
            ui_draw_text(win, 86, 56, 14, UI_FONT_WEIGHT_REGULAR, false, false, "CPU", UI_COLOR_TEXT_PRIMARY);
            ui_draw_text(win, 86, 78, 11, UI_FONT_WEIGHT_LIGHT, false, false, c_sub, UI_COLOR_TEXT_SECONDARY);

            /* Memory Sidebar Card */
            uint64_t total_mb = app->mem.total_bytes / (1024ULL * 1024ULL);
            uint64_t free_mb  = app->mem.free_bytes  / (1024ULL * 1024ULL);
            uint64_t used_mb  = (total_mb >= free_mb) ? (total_mb - free_mb) : 0;
            bool m_sel = (app->perf_metric == 1);
            if (m_sel) ui_draw_rect(win, 12, 126, 178, 72, UI_COLOR_BG_ACTIVE);
            else if (app->hover_id == 21) ui_draw_rect(win, 12, 126, 178, 72, UI_COLOR_BG_HOVER);
            if (m_sel) ui_draw_rect(win, 12, 126, 3, 72, 0xFF5C2D91u);
            draw_graph(win, 22, 138, 56, 48, app->mem_hist, 0xFF5C2D91u, 0x385C2D91u);
            char m_sub[32];
            snprintf(m_sub, sizeof(m_sub), "%llu/%llu MB (%u%%)",
                     (unsigned long long)used_mb, (unsigned long long)total_mb, app->mem_pct);
            ui_draw_text(win, 86, 136, 14, UI_FONT_WEIGHT_REGULAR, false, false, "Memory", UI_COLOR_TEXT_PRIMARY);
            ui_draw_text(win, 86, 158, 10, UI_FONT_WEIGHT_LIGHT, false, false, m_sub, UI_COLOR_TEXT_SECONDARY);

            /* Main Right Performance Graph */
            int32_t rx = 220;
            uint32_t rw = w - 238u;
            if (app->perf_metric == 0) {
                ui_draw_text(win, rx, 44, 24, UI_FONT_WEIGHT_LIGHT, false, false, "CPU", UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, rx, 76, 12, UI_FONT_WEIGHT_LIGHT, false, false, "% Utilization (60 seconds)", UI_COLOR_TEXT_SECONDARY);
                draw_graph(win, rx, 96, rw, 150, app->cpu_hist, acc, acc_fill_main);

                uint64_t up_s = app->cpu.monotonic_ns / 1000000000ULL;
                char stat1[64], stat2[64];
                snprintf(stat1, sizeof(stat1), "Utilization: %u%%    Cores: %u    Uptime: %02llu:%02llu:%02llu",
                         app->cpu_pct, app->cpu.num_cpus ? app->cpu.num_cpus : 1u,
                         (unsigned long long)(up_s / 3600ULL),
                         (unsigned long long)((up_s / 60ULL) % 60ULL),
                         (unsigned long long)(up_s % 60ULL));
                snprintf(stat2, sizeof(stat2), "Context switches: %llu    Interrupts: %llu",
                         (unsigned long long)app->cpu.context_switches,
                         (unsigned long long)app->cpu.interrupts);
                ui_draw_text(win, rx, 260, 13, UI_FONT_WEIGHT_REGULAR, false, false, stat1, UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, rx, 286, 12, UI_FONT_WEIGHT_LIGHT, false, true, stat2, UI_COLOR_TEXT_SECONDARY);
            } else {
                ui_draw_text(win, rx, 44, 24, UI_FONT_WEIGHT_LIGHT, false, false, "Memory", UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, rx, 76, 12, UI_FONT_WEIGHT_LIGHT, false, false, "Memory usage (60 seconds)", UI_COLOR_TEXT_SECONDARY);
                draw_graph(win, rx, 96, rw, 150, app->mem_hist, 0xFF5C2D91u, 0x305C2D91u);

                char stat1[64], stat2[64];
                snprintf(stat1, sizeof(stat1), "In use: %llu MB (%u%%)    Available: %llu MB",
                         (unsigned long long)used_mb, app->mem_pct, (unsigned long long)free_mb);
                snprintf(stat2, sizeof(stat2), "Total Physical RAM: %llu MB", (unsigned long long)total_mb);
                ui_draw_text(win, rx, 260, 13, UI_FONT_WEIGHT_REGULAR, false, false, stat1, UI_COLOR_TEXT_PRIMARY);
                ui_draw_text(win, rx, 286, 12, UI_FONT_WEIGHT_LIGHT, false, true, stat2, UI_COLOR_TEXT_SECONDARY);
            }
        }
    }

    /* Footer Bar: More/Fewer details + End task */
    ui_draw_rect(win, 0, (int32_t)h - 54, w, 54, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 0, (int32_t)h - 54, w, 1, UI_COLOR_BORDER);

    bool det_hov = (app->hover_id == 2);
    bool det_act = (app->pressed_id == 2 && det_hov);
    if (det_hov) ui_draw_rect(win, 14, (int32_t)h - 44, 134, 32, det_act ? UI_COLOR_BG_ACTIVE : UI_COLOR_BG_HOVER);
    ui_draw_icon(win, 20, (int32_t)h - 37, 18, app->expanded ? ICON_COLLAPSE : ICON_EXPAND, UI_COLOR_TEXT_PRIMARY);
    ui_draw_text(win, 44, (int32_t)h - 35, 13, UI_FONT_WEIGHT_LIGHT, false, false,
                 app->expanded ? "Fewer details" : "More details", UI_COLOR_TEXT_PRIMARY);

    if (!app->expanded || app->active_tab == 0) {
        bool enabled = (app->selected_idx >= 0);
        bool btn_hov = enabled && (app->hover_id == 1);
        bool btn_act = enabled && (app->pressed_id == 1 && btn_hov);
        uint32_t btn_bg = !enabled ? UI_COLOR_BG_HOVER :
                          btn_act  ? 0xFF991B1Bu :
                          btn_hov  ? 0xFFD93829u : UI_COLOR_DANGER;
        uint32_t btn_fg = enabled ? 0xFFFFFFFFu : UI_COLOR_TEXT_MUTED;
        ui_draw_rect(win, (int32_t)w - 116, (int32_t)h - 44, 100, 32, btn_bg);
        ui_draw_text(win, (int32_t)w - 94, (int32_t)h - 35, 13, UI_FONT_WEIGHT_REGULAR,
                     false, false, "End task", btn_fg);
    }

    /* Hover Tooltips */
    if (app->hover_id == 2) {
        ui_draw_tooltip(win, app->mouse_x + 8, app->mouse_y - 28,
                        app->expanded ? "Switch to compact view" : "Show processes and live performance graphs");
    } else if (app->hover_id == 1) {
        ui_draw_tooltip(win, app->mouse_x - 80, app->mouse_y - 28, "Terminate selected process");
    }
}

static void on_pointer(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user) {
    taskmgr_app_t* app = (taskmgr_app_t*)user;
    app->mouse_x = x;
    app->mouse_y = y;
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
            } else if (hit == 2) {
                app->expanded = !app->expanded;
            } else if (hit == 10) {
                app->active_tab = 0;
            } else if (hit == 11) {
                app->active_tab = 1;
            } else if (hit == 20) {
                app->perf_metric = 0;
            } else if (hit == 21) {
                app->perf_metric = 1;
            } else if (hit >= 100 && (uint32_t)(hit - 100) < app->num_apps) {
                app->selected_idx = hit - 100;
            }
        }
    }
    if (changed) ui_window_invalidate(win);
}

static void on_tick(ui_window_t* win, void* user) {
    taskmgr_app_t* app = (taskmgr_app_t*)user;
    ui_theme_refresh();
    refresh_stats(app);
    ui_window_invalidate(win);
}

int main(void) {
    ui_window_t* win = ui_window_create("Task Manager", 620u, 420u);
    if (!win) return 1;
    ui_window_set_app_id(win, "sysmon");

    taskmgr_app_t app;
    memset(&app, 0, sizeof(app));
    app.selected_idx = -1;
    app.expanded     = true; /* Open directly with Processes + Performance tabs ready */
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
