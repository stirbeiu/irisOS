/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/settings/main.c
 * Purpose: Native System Settings Application (/System/Bin/settings) built on libui
 *          with Bootswatch Cosmo Metro styling:
 *            - Personalization: per-user accent color swatches saved to <home>/.theme.conf
 *              with live Cosmo component preview (updates taskbar, Start menu, and apps live).
 *            - Account: active user profile, account type badge, home directory, and policies.
 *            - About: OS version, architecture, microkernel, Wayland displayd, and libui info.
 *
 * Licensing: MIT License. Permissive Zone 1 system application.
 */

#include <ui/ui.h>
#include <iris/ipc.h>
#include <zircon/types.h>
#include <zircon/syscalls.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>

extern zx_handle_t iris_get_fs_channel(void) __attribute__((weak));

#define ICON_PALETTE  0xE40Au
#define ICON_PERSON   0xE7FDu
#define ICON_INFO     0xE88Eu
#define ICON_CHECK    0xE5CAu

typedef struct accent_swatch {
    const char* name;
    uint32_t    color;
} accent_swatch_t;

static const accent_swatch_t k_swatches[] = {
    { "Cosmo Blue", UI_COSMO_BLUE   },
    { "Metro Teal", UI_COSMO_TEAL   },
    { "Emerald",    UI_COSMO_GREEN  },
    { "Amethyst",   UI_COSMO_PURPLE },
    { "Sunset",     UI_COSMO_ORANGE },
    { "Crimson",    UI_COSMO_RED    },
    { "Graphite",   UI_COSMO_SLATE  },
};
#define NUM_SWATCHES (sizeof(k_swatches) / sizeof(k_swatches[0]))

typedef struct settings_app {
    int                      active_page; /* 0 = Personalization, 1 = Account, 2 = About */
    int                      hover_id;
    int                      pressed_id;
    uint32_t                 accent;
    char                     status_msg[64];
    iris_user_profile_info_t profile;
    bool                     has_profile;
} settings_app_t;

static void fetch_profile(settings_app_t* app) {
    memset(&app->profile, 0, sizeof(app->profile));
    app->has_profile = false;
    zx_handle_t fch = (iris_get_fs_channel != NULL) ? iris_get_fs_channel() : ZX_HANDLE_INVALID;
    if (fch == ZX_HANDLE_INVALID) return;
    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_FS, IRIS_FS_OP_GET_ACTIVE_USER, 6800u, 0);
    if (zx_channel_write(fch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) return;
    zx_signals_t obs = 0;
    if (zx_object_wait_one(fch, ZX_CHANNEL_READABLE, zx_deadline_after(1000000000ULL), &obs) != ZX_OK) return;
    uint8_t rb[sizeof(iris_msg_hdr_t) + sizeof(iris_user_profile_info_t)] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    if (zx_channel_read(fch, 0, rb, NULL, sizeof(rb), 0, &ab, &ah) == ZX_OK && ab >= sizeof(rb)) {
        const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rb;
        if (rep->status == ZX_OK) {
            memcpy(&app->profile, rb + sizeof(iris_msg_hdr_t), sizeof(app->profile));
            app->has_profile = true;
        }
    }
}

static int hit_test(const settings_app_t* app, int32_t x, int32_t y) {
    if (x >= 0 && x < 184) {
        if (y >= 56  && y < 96)  return 1; /* Personalization */
        if (y >= 96  && y < 136) return 2; /* Account */
        if (y >= 136 && y < 176) return 3; /* About */
    }
    if (app->active_page == 0) {
        for (size_t i = 0; i < NUM_SWATCHES; ++i) {
            int col = (int)(i % 4u);
            int row = (int)(i / 4u);
            int32_t sx = 212 + col * 92;
            int32_t sy = 112 + row * 72;
            if (x >= sx && x < sx + 80 && y >= sy && y < sy + 58) {
                return 100 + (int)i;
            }
        }
        if (x >= 212 && x < 340 && y >= 332 && y < 364) {
            return 200; /* Reset to Cosmo Blue */
        }
    }
    return 0;
}

static void on_draw(ui_window_t* win, void* user) {
    settings_app_t* app = (settings_app_t*)user;
    uint32_t w = ui_window_width(win);
    uint32_t h = ui_window_height(win);
    uint32_t accent = app->accent;

    ui_draw_rect(win, 0, 0, w, h, UI_COLOR_BG_CANVAS);

    /* Left Cosmo Navigation Sidebar */
    ui_draw_rect(win, 0, 0, 184, h, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 184, 0, 1, h, UI_COLOR_BORDER);
    ui_draw_text(win, 18, 16, 18, UI_FONT_WEIGHT_LIGHT, false, false, "Settings", UI_COLOR_TEXT_PRIMARY);

    static const char* k_nav[3] = { "Personalization", "Account", "About" };
    static const uint32_t k_nav_ic[3] = { ICON_PALETTE, ICON_PERSON, ICON_INFO };
    for (int i = 0; i < 3; ++i) {
        int id = i + 1;
        int32_t ny = 56 + i * 40;
        bool sel = (app->active_page == i);
        bool hov = (app->hover_id == id);
        if (sel)      ui_draw_rect(win, 0, ny, 184, 40, UI_COLOR_BG_ACTIVE);
        else if (hov) ui_draw_rect(win, 0, ny, 184, 40, UI_COLOR_BG_HOVER);
        if (sel)      ui_draw_rect(win, 0, ny, 3, 40, accent);
        ui_draw_icon(win, 18, ny + 11, 18, k_nav_ic[i], sel ? accent : UI_COLOR_TEXT_SECONDARY);
        ui_draw_text(win, 46, ny + 12, 13, sel ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, k_nav[i], UI_COLOR_TEXT_PRIMARY);
    }

    int32_t rx = 212;
    if (app->active_page == 0) {
        ui_draw_text(win, rx, 20, 24, UI_FONT_WEIGHT_LIGHT, false, false, "Personalization", UI_COLOR_TEXT_PRIMARY);
        ui_draw_text(win, rx, 52, 12, UI_FONT_WEIGHT_LIGHT, false, false,
                     "Choose your Cosmo Metro accent color (applies live across taskbar, Start, and apps)",
                     UI_COLOR_TEXT_SECONDARY);
        ui_draw_text(win, rx, 86, 13, UI_FONT_WEIGHT_SEMIBOLD, false, false, "Accent color", UI_COLOR_TEXT_PRIMARY);

        for (size_t i = 0; i < NUM_SWATCHES; ++i) {
            int col = (int)(i % 4u);
            int row = (int)(i / 4u);
            int32_t sx = rx + col * 92;
            int32_t sy = 112 + row * 72;
            int id = 100 + (int)i;
            bool sel = (app->accent == k_swatches[i].color);
            bool hov = (app->hover_id == id);
            bool prs = (app->pressed_id == id && hov);
            int32_t inset = prs ? 2 : 0;

            if (sel || hov) {
                ui_draw_border(win, sx - 2, sy - 2, 84, 44, sel ? UI_COLOR_TEXT_PRIMARY : UI_COLOR_TEXT_MUTED);
            }
            ui_draw_rect(win, sx + inset, sy + inset, (uint32_t)(80 - inset * 2), (uint32_t)(40 - inset * 2),
                         k_swatches[i].color);
            if (sel) {
                ui_draw_icon(win, sx + 31, sy + 11, 18, ICON_CHECK, 0xFFFFFFFFu);
            }
            ui_draw_text(win, sx, sy + 44, 11, sel ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                         false, false, k_swatches[i].name, UI_COLOR_TEXT_PRIMARY);
        }

        /* Live Cosmo UI Preview Card */
        int32_t py = 260;
        ui_draw_rect(win, rx, py, w - (uint32_t)rx - 24u, 60, UI_COLOR_BG_SURFACE);
        ui_draw_border(win, rx, py, w - (uint32_t)rx - 24u, 60, UI_COLOR_BORDER);
        ui_draw_text(win, rx + 12, py + 8, 11, UI_FONT_WEIGHT_REGULAR, false, false,
                     "LIVE COSMO PREVIEW", UI_COLOR_TEXT_SECONDARY);
        ui_draw_button(win, rx + 12, py + 26, 92, 24, "Primary", accent, 0xFFFFFFFFu, false, false);
        ui_draw_badge(win, rx + 116, py + 28, "Active", accent, 0xFFFFFFFFu);
        ui_draw_progress_bar(win, rx + 186, py + 34, 150, 8, 68, accent);

        ui_draw_button(win, rx, 332, 128, 32, "Reset default", UI_COLOR_BG_HOVER, UI_COLOR_TEXT_PRIMARY,
                       app->hover_id == 200, app->pressed_id == 200 && app->hover_id == 200);
        if (app->status_msg[0] != '\0') {
            ui_draw_text(win, rx + 142, 341, 12, UI_FONT_WEIGHT_LIGHT, false, false,
                         app->status_msg, UI_COLOR_SUCCESS);
        }
    } else if (app->active_page == 1) {
        ui_draw_text(win, rx, 20, 24, UI_FONT_WEIGHT_LIGHT, false, false, "Account", UI_COLOR_TEXT_PRIMARY);
        if (app->has_profile) {
            const char* role = (app->profile.account_type == IRIS_ACCOUNT_ADMIN) ? "Administrator" :
                               (app->profile.account_type == IRIS_ACCOUNT_STANDARD) ? "Standard user" : "Guest";
            ui_draw_text(win, rx, 66, 18, UI_FONT_WEIGHT_LIGHT, false, false,
                         app->profile.display_name, UI_COLOR_TEXT_PRIMARY);
            ui_draw_badge(win, rx, 94, role, accent, 0xFFFFFFFFu);

            char line1[128], line2[128];
            snprintf(line1, sizeof(line1), "Username:  %s", app->profile.username);
            snprintf(line2, sizeof(line2), "Home dir:  %s", app->profile.home_dir);
            ui_draw_text(win, rx, 134, 13, UI_FONT_WEIGHT_LIGHT, false, true, line1, UI_COLOR_TEXT_PRIMARY);
            ui_draw_text(win, rx, 158, 13, UI_FONT_WEIGHT_LIGHT, false, true, line2, UI_COLOR_TEXT_PRIMARY);

            ui_draw_text(win, rx, 198, 13, UI_FONT_WEIGHT_SEMIBOLD, false, false, "Profile Policies", UI_COLOR_TEXT_PRIMARY);
            bool ephem = (app->profile.policy_flags & IRIS_USER_POLICY_EPHEMERAL_HOME) != 0;
            bool admin = (app->profile.policy_flags & IRIS_USER_POLICY_ADMIN) != 0;
            bool pwr   = (app->profile.policy_flags & IRIS_USER_POLICY_CAN_POWER_CTRL) != 0;
            ui_draw_text(win, rx, 224, 13, UI_FONT_WEIGHT_LIGHT, false, false,
                         ephem ? "Storage: Ephemeral RAMFS (wiped automatically on log off)"
                               : "Storage: Isolated AES-256-XTS encrypted UFS2 vault",
                         UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, rx, 248, 13, UI_FONT_WEIGHT_LIGHT, false, false,
                         admin ? "Privileges: Full system administration" : "Privileges: Standard / restricted",
                         UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, rx, 272, 13, UI_FONT_WEIGHT_LIGHT, false, false,
                         pwr ? "Power control: Allowed (Restart & Shut down)" : "Power control: Restricted (Log off & Switch user only)",
                         UI_COLOR_TEXT_SECONDARY);
        }
    } else {
        ui_draw_text(win, rx, 20, 24, UI_FONT_WEIGHT_LIGHT, false, false, "About irisOS", UI_COLOR_TEXT_PRIMARY);
        ui_draw_badge(win, rx, 56, "Cosmo Metro", accent, 0xFFFFFFFFu);
        ui_draw_text(win, rx, 94,  13, UI_FONT_WEIGHT_LIGHT, false, false, "Operating System:  irisOS 64-bit Microkernel OS", UI_COLOR_TEXT_PRIMARY);
#if defined(__aarch64__)
        ui_draw_text(win, rx, 118, 13, UI_FONT_WEIGHT_LIGHT, false, false, "Architecture:      AArch64 (ARM64)", UI_COLOR_TEXT_PRIMARY);
#else
        ui_draw_text(win, rx, 118, 13, UI_FONT_WEIGHT_LIGHT, false, false, "Architecture:      x86_64", UI_COLOR_TEXT_PRIMARY);
#endif
        ui_draw_text(win, rx, 142, 13, UI_FONT_WEIGHT_LIGHT, false, false, "Microkernel:       Zircon (standalone Ring 3 userland)", UI_COLOR_TEXT_PRIMARY);
        ui_draw_text(win, rx, 166, 13, UI_FONT_WEIGHT_LIGHT, false, false, "Display Server:    Wayland (displayd + xdg_shell + layer_shell)", UI_COLOR_TEXT_PRIMARY);
        ui_draw_text(win, rx, 190, 13, UI_FONT_WEIGHT_LIGHT, false, false, "UI Toolkit:        libui (Bootswatch Cosmo Metro, MIT)", UI_COLOR_TEXT_PRIMARY);
        ui_draw_text(win, rx, 214, 13, UI_FONT_WEIGHT_LIGHT, false, false, "Typography:        Open Sans Variable & Source Code Pro Variable", UI_COLOR_TEXT_PRIMARY);
    }
}

static void on_pointer(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user) {
    settings_app_t* app = (settings_app_t*)user;
    int hit = hit_test(app, x, y);
    if (hit != app->hover_id) {
        app->hover_id = hit;
        ui_window_set_cursor(win, (hit != 0) ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
        ui_window_invalidate(win);
    }
    if (pressed) {
        app->pressed_id = hit;
        ui_window_invalidate(win);
    } else if (released) {
        int prev = app->pressed_id;
        app->pressed_id = 0;
        if (prev != 0 && prev == hit) {
            if (hit >= 1 && hit <= 3) {
                app->active_page = hit - 1;
                app->status_msg[0] = '\0';
            } else if (hit >= 100 && (size_t)(hit - 100) < NUM_SWATCHES) {
                size_t idx = (size_t)(hit - 100);
                app->accent = k_swatches[idx].color;
                ui_theme_set_accent(app->accent);
                snprintf(app->status_msg, sizeof(app->status_msg), "Applied %s", k_swatches[idx].name);
            } else if (hit == 200) {
                app->accent = UI_COSMO_BLUE;
                ui_theme_set_accent(app->accent);
                snprintf(app->status_msg, sizeof(app->status_msg), "Reset to Cosmo Blue");
            }
        }
        ui_window_invalidate(win);
    }
}

int main(void) {
    ui_window_t* win = ui_window_create("Settings", 620, 400);
    if (!win) return 1;
    ui_window_set_app_id(win, "settings");

    settings_app_t app;
    memset(&app, 0, sizeof(app));
    app.accent = ui_theme_get_accent();
    fetch_profile(&app);

    ui_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_draw    = on_draw;
    cb.on_pointer = on_pointer;

    int rc = ui_window_run(win, &cb, &app, 1000);
    ui_window_destroy(win);
    return rc;
}
