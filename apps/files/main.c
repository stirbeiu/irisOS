/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/files/main.c
 * Purpose: Native Modern UI File Explorer (/System/Bin/files) built on libui
 *          and standard POSIX VFS APIs (opendir, readdir, stat).
 *
 * Licensing: MIT License. Permissive Zone 1 system application.
 */

#include <ui/ui.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ICON_FOLDER      0xE2C7u
#define ICON_FILE        0xE24Du
#define ICON_ARROW_UP    0xE5D8u
#define ICON_HOME        0xE88Au
#define ICON_STORAGE     0xE1DBu
#define ICON_APPS        0xE5C3u

typedef struct fs_entry {
    char     name[128];
    bool     is_dir;
    uint64_t size;
} fs_entry_t;

typedef struct files_app {
    char        cwd[256];
    fs_entry_t* entries;
    size_t      count;
    size_t      cap;
    int         hover_id;   /* 1=Up, 10..13=Sidebar, 100+i=Row */
    int         pressed_id;
} files_app_t;

static int cmp_entries(const void* a, const void* b) {
    const fs_entry_t* ea = (const fs_entry_t*)a;
    const fs_entry_t* eb = (const fs_entry_t*)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcmp(ea->name, eb->name);
}

static void load_directory(files_app_t* app, const char* path) {
    if (!app || !path) return;
    snprintf(app->cwd, sizeof(app->cwd), "%s", path);
    app->count = 0;

    DIR* d = opendir(app->cwd);
    if (!d) return;

    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (app->count >= app->cap) {
            size_t nc = (app->cap == 0) ? 32u : app->cap * 2u;
            fs_entry_t* grown = (fs_entry_t*)realloc(app->entries, nc * sizeof(fs_entry_t));
            if (!grown) break;
            app->entries = grown;
            app->cap = nc;
        }
        fs_entry_t* e = &app->entries[app->count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);

        char full[384];
        if (strcmp(app->cwd, "/") == 0) {
            snprintf(full, sizeof(full), "/%s", de->d_name);
        } else {
            snprintf(full, sizeof(full), "%s/%s", app->cwd, de->d_name);
        }
        struct stat st;
        if (stat(full, &st) == 0) {
            e->is_dir = S_ISDIR(st.st_mode);
            e->size   = (uint64_t)st.st_size;
        } else {
            e->is_dir = (de->d_type == DT_DIR);
        }
    }
    closedir(d);

    if (app->count > 1) {
        qsort(app->entries, app->count, sizeof(fs_entry_t), cmp_entries);
    }
}

static void navigate_up(files_app_t* app) {
    if (strcmp(app->cwd, "/") == 0) return;
    char* slash = strrchr(app->cwd, '/');
    if (!slash || slash == app->cwd) {
        load_directory(app, "/");
    } else {
        *slash = '\0';
        char parent[256];
        snprintf(parent, sizeof(parent), "%s", app->cwd);
        load_directory(app, parent);
    }
}

static int hit_test(const files_app_t* app, int32_t x, int32_t y) {
    if (y >= 8 && y < 40 && x >= 12 && x < 44) return 1; /* Up */
    if (x < 160 && y >= 56) {
        int idx = (y - 56) / 36;
        if (idx >= 0 && idx < 4) return 10 + idx;
    }
    if (x >= 168 && y >= 56) {
        int row = (y - 56) / 32;
        if (row >= 0 && (size_t)row < app->count) return 100 + row;
    }
    return 0;
}

static void on_draw(ui_window_t* win, void* user) {
    files_app_t* app = (files_app_t*)user;
    uint32_t w = ui_window_width(win);
    uint32_t h = ui_window_height(win);

    /* Main canvas + top toolbar + left sidebar */
    ui_draw_rect(win, 0, 0, w, h, UI_COLOR_BG_CANVAS);
    ui_draw_rect(win, 0, 0, w, 48, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 0, 48, w, 1, UI_COLOR_BORDER);
    ui_draw_rect(win, 0, 49, 160, h - 49, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 160, 49, 1, h - 49, UI_COLOR_BORDER);

    /* Up button */
    bool up_hov = (app->hover_id == 1);
    bool up_act = (app->pressed_id == 1 && up_hov);
    if (up_hov) {
        ui_draw_rect(win, 12, 8, 32, 32, up_act ? UI_COLOR_BG_ACTIVE : UI_COLOR_BG_HOVER);
    }
    ui_draw_icon(win, 19, 15, 18, ICON_ARROW_UP, UI_COLOR_TEXT_PRIMARY);
    if (up_hov) {
        ui_draw_tooltip(win, 12, 44, "Up one level");
    }

    /* Path address bar (Source Code Pro) */
    ui_draw_rect(win, 54, 8, w - 68, 32, UI_COLOR_BG_CANVAS);
    ui_draw_border(win, 54, 8, w - 68, 32, UI_COLOR_BORDER);
    ui_draw_text(win, 64, 15, 13, UI_FONT_WEIGHT_REGULAR, false, true, app->cwd, UI_COLOR_TEXT_PRIMARY);

    /* Left Sidebar Quick Places */
    static const struct {
        const char* label;
        const char* path;
        uint32_t    icon;
    } k_places[4] = {
        { "Root",         "/",             ICON_STORAGE },
        { "System",       "/System",       ICON_STORAGE },
        { "Users",        "/Users",        ICON_HOME    },
        { "Applications", "/Applications", ICON_APPS    },
    };
    for (int i = 0; i < 4; ++i) {
        int id = 10 + i;
        int32_t ry = 56 + i * 36;
        bool active_dir = (strcmp(app->cwd, k_places[i].path) == 0);
        bool hov = (app->hover_id == id);
        bool act = (app->pressed_id == id && hov);
        if (act)       ui_draw_rect(win, 0, ry, 160, 36, UI_COLOR_BG_ACTIVE);
        else if (hov)  ui_draw_rect(win, 0, ry, 160, 36, UI_COLOR_BG_HOVER);
        uint32_t acc = ui_theme_get_accent();
        if (active_dir) ui_draw_rect(win, 0, ry, 3, 36, acc);
        ui_draw_icon(win, 16, ry + 9, 18, k_places[i].icon, active_dir ? acc : UI_COLOR_TEXT_SECONDARY);
        ui_draw_text(win, 42, ry + 10, 13, active_dir ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, k_places[i].label, UI_COLOR_TEXT_PRIMARY);
    }

    /* Main File List */
    int32_t max_rows = ((int32_t)h - 60) / 32;
    if (app->count == 0) {
        ui_draw_text(win, 184, 72, 14, UI_FONT_WEIGHT_LIGHT, false, false,
                     "This folder is empty.", UI_COLOR_TEXT_SECONDARY);
    } else {
        for (size_t i = 0; i < app->count && (int32_t)i < max_rows; ++i) {
            int id = 100 + (int)i;
            int32_t ry = 56 + (int32_t)i * 32;
            bool hov = (app->hover_id == id);
            bool act = (app->pressed_id == id && hov);
            if (act)      ui_draw_rect(win, 161, ry, w - 161, 32, UI_COLOR_BG_ACTIVE);
            else if (hov) ui_draw_rect(win, 161, ry, w - 161, 32, UI_COLOR_BG_HOVER);

            const fs_entry_t* e = &app->entries[i];
            ui_draw_icon(win, 176, ry + 7, 18, e->is_dir ? ICON_FOLDER : ICON_FILE,
                         e->is_dir ? ui_theme_get_accent() : UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 204, ry + 8, 13, e->is_dir ? UI_FONT_WEIGHT_REGULAR : UI_FONT_WEIGHT_LIGHT,
                         false, false, e->name, UI_COLOR_TEXT_PRIMARY);

            if (!e->is_dir) {
                char sz_buf[32];
                if (e->size >= 1024ULL * 1024ULL) {
                    snprintf(sz_buf, sizeof(sz_buf), "%llu MB", (unsigned long long)(e->size / (1024ULL * 1024ULL)));
                } else if (e->size >= 1024ULL) {
                    snprintf(sz_buf, sizeof(sz_buf), "%llu KB", (unsigned long long)(e->size / 1024ULL));
                } else {
                    snprintf(sz_buf, sizeof(sz_buf), "%llu B", (unsigned long long)e->size);
                }
                ui_draw_text(win, (int32_t)w - 84, ry + 9, 12, UI_FONT_WEIGHT_LIGHT,
                             false, true, sz_buf, UI_COLOR_TEXT_SECONDARY);
            }
        }
    }
}

static void on_pointer(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user) {
    files_app_t* app = (files_app_t*)user;
    int hit = hit_test(app, x, y);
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
                navigate_up(app);
            } else if (hit == 10) {
                load_directory(app, "/");
            } else if (hit == 11) {
                load_directory(app, "/System");
            } else if (hit == 12) {
                load_directory(app, "/Users");
            } else if (hit == 13) {
                load_directory(app, "/Applications");
            } else if (hit >= 100 && (size_t)(hit - 100) < app->count) {
                const fs_entry_t* e = &app->entries[hit - 100];
                if (e->is_dir) {
                    char next[256];
                    if (strcmp(app->cwd, "/") == 0) {
                        snprintf(next, sizeof(next), "/%s", e->name);
                    } else {
                        snprintf(next, sizeof(next), "%s/%s", app->cwd, e->name);
                    }
                    load_directory(app, next);
                }
            }
        }
    }
    if (changed) ui_window_invalidate(win);
}

int main(void) {
    ui_window_t* win = ui_window_create("Files", 640u, 440u);
    if (!win) return 1;

    files_app_t app;
    memset(&app, 0, sizeof(app));
    load_directory(&app, "/");

    ui_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_draw    = on_draw;
    cb.on_pointer = on_pointer;

    ui_window_run(win, &cb, &app, 1000);
    free(app.entries);
    ui_window_destroy(win);
    return 0;
}
