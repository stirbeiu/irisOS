/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/files/main.c
 * Purpose: Native Modern UI File Explorer (/System/Bin/files) built on libui
 *          and standard POSIX VFS APIs (opendir, readdir, stat, mkdir, rename, unlink, rmdir).
 *
 * Licensing: MIT License. Permissive Zone 1 system application.
 */

#include <ui/ui.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ICON_FOLDER      0xE2C7u
#define ICON_FILE        0xE24Du
#define ICON_ARROW_UP    0xE5D8u
#define ICON_HOME        0xE88Au
#define ICON_STORAGE     0xE1DBu
#define ICON_APPS        0xE5C3u

typedef enum prompt_mode {
    PROMPT_NONE = 0,
    PROMPT_NEW_FOLDER = 1,
    PROMPT_RENAME = 2
} prompt_mode_t;

typedef struct fs_entry {
    char     name[128];
    bool     is_dir;
    uint64_t size;
} fs_entry_t;

typedef struct files_app {
    char          cwd[256];
    fs_entry_t*   entries;
    size_t        count;
    size_t        cap;
    int           selected_idx; /* -1 = none */
    int           hover_id;     /* 1=Up, 2=NewFolder, 3=Rename, 4=Delete, 5=PromptOK, 6=PromptCancel, 10..13=Sidebar, 100+i=Row */
    int           pressed_id;
    prompt_mode_t prompt;
    char          prompt_buf[128];
    size_t        prompt_len;
    bool          shift_down;
    char          status_msg[128];
    bool          status_is_err;
} files_app_t;

static int cmp_entries(const void* a, const void* b) {
    const fs_entry_t* ea = (const fs_entry_t*)a;
    const fs_entry_t* eb = (const fs_entry_t*)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcmp(ea->name, eb->name);
}

static void build_child_path(const char* dir, const char* name, char* out, size_t cap) {
    if (strcmp(dir, "/") == 0) {
        snprintf(out, cap, "/%s", name);
    } else {
        snprintf(out, cap, "%s/%s", dir, name);
    }
}

static void set_status(files_app_t* app, bool is_err, const char* msg) {
    app->status_is_err = is_err;
    snprintf(app->status_msg, sizeof(app->status_msg), "%s", msg ? msg : "");
}

static const char* friendly_errno(int e) {
    if (e == EROFS)     return "This folder is read-only.";
    if (e == EEXIST)    return "An item with that name already exists.";
    if (e == ENOENT)    return "The item could not be found.";
    if (e == ENOTEMPTY) return "Folder is not empty.";
    if (e == EACCES)    return "Permission denied.";
    if (e == ENOSPC)    return "Not enough disk space.";
    return "Operation could not be completed.";
}

static void load_directory(files_app_t* app, const char* path) {
    if (!app || !path) return;
    snprintf(app->cwd, sizeof(app->cwd), "%s", path);
    app->count = 0;
    app->selected_idx = -1;
    app->prompt = PROMPT_NONE;

    DIR* d = opendir(app->cwd);
    if (!d) {
        set_status(app, true, friendly_errno(errno));
        return;
    }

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
        build_child_path(app->cwd, de->d_name, full, sizeof(full));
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
    set_status(app, false, "");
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

static void commit_prompt(files_app_t* app) {
    if (app->prompt == PROMPT_NONE) return;
    if (app->prompt_len == 0 || strchr(app->prompt_buf, '/') != NULL) {
        set_status(app, true, "Please enter a valid name without '/'.");
        return;
    }

    char target[384];
    build_child_path(app->cwd, app->prompt_buf, target, sizeof(target));

    if (app->prompt == PROMPT_NEW_FOLDER) {
        if (mkdir(target, 0755) == 0) {
            char cur[256];
            snprintf(cur, sizeof(cur), "%s", app->cwd);
            load_directory(app, cur);
            set_status(app, false, "Folder created.");
        } else {
            set_status(app, true, friendly_errno(errno));
        }
    } else if (app->prompt == PROMPT_RENAME &&
               app->selected_idx >= 0 && (size_t)app->selected_idx < app->count) {
        char oldp[384];
        build_child_path(app->cwd, app->entries[app->selected_idx].name, oldp, sizeof(oldp));
        if (rename(oldp, target) == 0) {
            char cur[256];
            snprintf(cur, sizeof(cur), "%s", app->cwd);
            load_directory(app, cur);
            set_status(app, false, "Item renamed.");
        } else {
            set_status(app, true, friendly_errno(errno));
        }
    }
    app->prompt = PROMPT_NONE;
}

static void delete_selected(files_app_t* app) {
    if (app->selected_idx < 0 || (size_t)app->selected_idx >= app->count) return;
    const fs_entry_t* e = &app->entries[app->selected_idx];
    char full[384];
    build_child_path(app->cwd, e->name, full, sizeof(full));
    int rc = e->is_dir ? rmdir(full) : unlink(full);
    if (rc == 0) {
        char cur[256];
        snprintf(cur, sizeof(cur), "%s", app->cwd);
        load_directory(app, cur);
        set_status(app, false, "Item deleted.");
    } else {
        set_status(app, true, friendly_errno(errno));
    }
}

static char evdev_to_ascii(uint32_t key, bool shift) {
    static const char k_norm[64] = {
        0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
        'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0,
        'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
        'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' '
    };
    static const char k_shft[64] = {
        0, 0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0,
        'Q','W','E','R','T','Y','U','I','O','P','{','}', 0, 0,
        'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
        'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' '
    };
    if (key < 58u) return shift ? k_shft[key] : k_norm[key];
    return 0;
}

static int hit_test(const files_app_t* app, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    (void)h;
    if (y >= 8 && y < 40) {
        if (x >= 12 && x < 44) return 1; /* Up */
        int32_t del_x = (int32_t)w - 72;
        int32_t ren_x = del_x - 74;
        int32_t new_x = ren_x - 94;
        if (x >= new_x && x < new_x + 88) return 2; /* New Folder */
        if (x >= ren_x && x < ren_x + 68 && app->selected_idx >= 0) return 3; /* Rename */
        if (x >= del_x && x < del_x + 62 && app->selected_idx >= 0) return 4; /* Delete */
    }
    if (app->prompt != PROMPT_NONE && x >= 161 && y >= 50 && y < 90) {
        int32_t cx = (int32_t)w - 76;
        int32_t ox = cx - 64;
        if (x >= ox && x < ox + 58 && y >= 56 && y < 84) return 5; /* OK */
        if (x >= cx && x < cx + 66 && y >= 56 && y < 84) return 6; /* Cancel */
        return 0;
    }
    if (x < 160 && y >= 56) {
        int idx = (y - 56) / 36;
        if (idx >= 0 && idx < 4) return 10 + idx;
    }
    int32_t list_top = (app->prompt != PROMPT_NONE) ? 94 : 56;
    if (x >= 168 && y >= list_top) {
        int row = (y - list_top) / 32;
        if (row >= 0 && (size_t)row < app->count) return 100 + row;
    }
    return 0;
}

static void on_draw(ui_window_t* win, void* user) {
    files_app_t* app = (files_app_t*)user;
    uint32_t w = ui_window_width(win);
    uint32_t h = ui_window_height(win);
    uint32_t acc = ui_theme_get_accent();

    /* Main canvas + top toolbar + left sidebar + bottom status bar */
    ui_draw_rect(win, 0, 0, w, h, UI_COLOR_BG_CANVAS);
    ui_draw_rect(win, 0, 0, w, 48, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 0, 48, w, 1, UI_COLOR_BORDER);
    ui_draw_rect(win, 0, 49, 160, h - 77, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 160, 49, 1, h - 77, UI_COLOR_BORDER);

    /* Up button */
    bool up_hov = (app->hover_id == 1);
    bool up_act = (app->pressed_id == 1 && up_hov);
    if (up_hov) {
        ui_draw_rect(win, 12, 8, 32, 32, up_act ? UI_COLOR_BG_ACTIVE : UI_COLOR_BG_HOVER);
    }
    ui_draw_icon(win, 19, 15, 18, ICON_ARROW_UP, UI_COLOR_TEXT_PRIMARY);

    /* Toolbar action buttons (right side) */
    int32_t del_x = (int32_t)w - 72;
    int32_t ren_x = del_x - 74;
    int32_t new_x = ren_x - 94;

    /* Path address bar */
    int32_t bar_w = new_x - 64;
    if (bar_w < 80) bar_w = 80;
    ui_draw_rect(win, 54, 8, (uint32_t)bar_w, 32, UI_COLOR_BG_CANVAS);
    ui_draw_border(win, 54, 8, (uint32_t)bar_w, 32, UI_COLOR_BORDER);
    ui_draw_text(win, 64, 15, 13, UI_FONT_WEIGHT_REGULAR, false, true, app->cwd, UI_COLOR_TEXT_PRIMARY);

    ui_draw_button(win, new_x, 9, 88, 30, "+ Folder", acc, 0xFFFFFFFFu,
                   app->hover_id == 2, app->pressed_id == 2);

    bool has_sel = (app->selected_idx >= 0 && (size_t)app->selected_idx < app->count);
    ui_draw_button(win, ren_x, 9, 68, 30, "Rename",
                   has_sel ? UI_COLOR_BG_HOVER : UI_COLOR_BG_SURFACE,
                   has_sel ? UI_COLOR_TEXT_PRIMARY : UI_COLOR_TEXT_MUTED,
                   has_sel && app->hover_id == 3, has_sel && app->pressed_id == 3);
    ui_draw_button(win, del_x, 9, 62, 30, "Delete",
                   has_sel ? UI_COLOR_DANGER : UI_COLOR_BG_SURFACE,
                   has_sel ? 0xFFFFFFFFu : UI_COLOR_TEXT_MUTED,
                   has_sel && app->hover_id == 4, has_sel && app->pressed_id == 4);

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
        if (active_dir) ui_draw_rect(win, 0, ry, 3, 36, acc);
        ui_draw_icon(win, 16, ry + 9, 18, k_places[i].icon, active_dir ? acc : UI_COLOR_TEXT_SECONDARY);
        ui_draw_text(win, 42, ry + 10, 13, active_dir ? UI_FONT_WEIGHT_SEMIBOLD : UI_FONT_WEIGHT_LIGHT,
                     false, false, k_places[i].label, UI_COLOR_TEXT_PRIMARY);
    }

    /* Inline prompt bar for New Folder / Rename */
    int32_t list_top = 56;
    if (app->prompt != PROMPT_NONE) {
        list_top = 94;
        ui_draw_rect(win, 161, 49, w - 161, 42, UI_COLOR_BG_SURFACE);
        ui_draw_rect(win, 161, 90, w - 161, 1, UI_COLOR_BORDER);
        const char* plbl = (app->prompt == PROMPT_NEW_FOLDER) ? "New folder:" : "Rename to:";
        ui_draw_text(win, 174, 62, 13, UI_FONT_WEIGHT_SEMIBOLD, false, false, plbl, UI_COLOR_TEXT_PRIMARY);

        int32_t cx = (int32_t)w - 76;
        int32_t ox = cx - 64;
        int32_t ix = 258;
        int32_t iw = ox - ix - 10;
        if (iw < 80) iw = 80;
        ui_draw_rect(win, ix, 56, (uint32_t)iw, 28, UI_COLOR_BG_CANVAS);
        ui_draw_border(win, ix, 56, (uint32_t)iw, 28, acc);
        char display[132];
        snprintf(display, sizeof(display), "%s_", app->prompt_buf);
        ui_draw_text(win, ix + 8, 62, 13, UI_FONT_WEIGHT_REGULAR, false, true, display, UI_COLOR_TEXT_PRIMARY);

        ui_draw_button(win, ox, 56, 58, 28, "OK", acc, 0xFFFFFFFFu,
                       app->hover_id == 5, app->pressed_id == 5);
        ui_draw_button(win, cx, 56, 66, 28, "Cancel", UI_COLOR_BG_HOVER, UI_COLOR_TEXT_PRIMARY,
                       app->hover_id == 6, app->pressed_id == 6);
    }

    /* Main File List */
    int32_t max_rows = ((int32_t)h - list_top - 32) / 32;
    if (app->count == 0) {
        ui_draw_text(win, 184, list_top + 16, 14, UI_FONT_WEIGHT_LIGHT, false, false,
                     "This folder is empty.", UI_COLOR_TEXT_SECONDARY);
    } else {
        for (size_t i = 0; i < app->count && (int32_t)i < max_rows; ++i) {
            int id = 100 + (int)i;
            int32_t ry = list_top + (int32_t)i * 32;
            bool sel = ((int)i == app->selected_idx);
            bool hov = (app->hover_id == id);
            bool act = (app->pressed_id == id && hov);
            if (sel)      ui_draw_rect(win, 161, ry, w - 161, 32, UI_COLOR_BG_ACTIVE);
            else if (act) ui_draw_rect(win, 161, ry, w - 161, 32, UI_COLOR_BG_ACTIVE);
            else if (hov) ui_draw_rect(win, 161, ry, w - 161, 32, UI_COLOR_BG_HOVER);
            if (sel)      ui_draw_rect(win, 161, ry, 3, 32, acc);

            const fs_entry_t* e = &app->entries[i];
            ui_draw_icon(win, 176, ry + 7, 18, e->is_dir ? ICON_FOLDER : ICON_FILE,
                         e->is_dir ? acc : UI_COLOR_TEXT_SECONDARY);
            ui_draw_text(win, 204, ry + 8, 13,
                         (e->is_dir || sel) ? UI_FONT_WEIGHT_REGULAR : UI_FONT_WEIGHT_LIGHT,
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

    /* Bottom status bar */
    ui_draw_rect(win, 0, (int32_t)h - 28, w, 28, UI_COLOR_BG_SURFACE);
    ui_draw_rect(win, 0, (int32_t)h - 28, w, 1, UI_COLOR_BORDER);
    char foot[192];
    if (app->status_msg[0] != '\0') {
        snprintf(foot, sizeof(foot), "%zu items  |  %s", app->count, app->status_msg);
    } else {
        snprintf(foot, sizeof(foot), "%zu items  (click to select, click selected folder to open)", app->count);
    }
    ui_draw_text(win, 14, (int32_t)h - 20, 12, UI_FONT_WEIGHT_REGULAR, false, false,
                 foot, app->status_is_err ? UI_COLOR_DANGER : UI_COLOR_TEXT_SECONDARY);
}

static void on_pointer(ui_window_t* win, int32_t x, int32_t y, bool pressed, bool released, void* user) {
    files_app_t* app = (files_app_t*)user;
    int hit = hit_test(app, ui_window_width(win), ui_window_height(win), x, y);
    bool changed = (hit != app->hover_id);
    app->hover_id = hit;
    ui_window_set_cursor(win, hit != 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);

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
            } else if (hit == 2) {
                app->prompt = PROMPT_NEW_FOLDER;
                snprintf(app->prompt_buf, sizeof(app->prompt_buf), "New Folder");
                app->prompt_len = strlen(app->prompt_buf);
            } else if (hit == 3 && app->selected_idx >= 0 && (size_t)app->selected_idx < app->count) {
                app->prompt = PROMPT_RENAME;
                snprintf(app->prompt_buf, sizeof(app->prompt_buf), "%s", app->entries[app->selected_idx].name);
                app->prompt_len = strlen(app->prompt_buf);
            } else if (hit == 4) {
                delete_selected(app);
            } else if (hit == 5) {
                commit_prompt(app);
            } else if (hit == 6) {
                app->prompt = PROMPT_NONE;
            } else if (hit == 10) {
                load_directory(app, "/");
            } else if (hit == 11) {
                load_directory(app, "/System");
            } else if (hit == 12) {
                load_directory(app, "/Users");
            } else if (hit == 13) {
                load_directory(app, "/Applications");
            } else if (hit >= 100 && (size_t)(hit - 100) < app->count) {
                int idx = hit - 100;
                const fs_entry_t* e = &app->entries[idx];
                if (app->selected_idx == idx && e->is_dir) {
                    char next[256];
                    build_child_path(app->cwd, e->name, next, sizeof(next));
                    load_directory(app, next);
                } else {
                    app->selected_idx = idx;
                }
            }
        }
    }
    if (changed) ui_window_invalidate(win);
}

static void on_key(ui_window_t* win, uint32_t key, bool pressed, void* user) {
    files_app_t* app = (files_app_t*)user;
    if (key == 42u || key == 54u) { /* LSHIFT / RSHIFT */
        app->shift_down = pressed;
        return;
    }
    if (!pressed) return;

    if (app->prompt != PROMPT_NONE) {
        if (key == 1u) { /* ESC */
            app->prompt = PROMPT_NONE;
        } else if (key == 28u) { /* ENTER */
            commit_prompt(app);
        } else if (key == 14u) { /* BACKSPACE */
            if (app->prompt_len > 0) {
                app->prompt_buf[--app->prompt_len] = '\0';
            }
        } else {
            char ch = evdev_to_ascii(key, app->shift_down);
            if (ch != 0 && app->prompt_len + 1 < sizeof(app->prompt_buf)) {
                app->prompt_buf[app->prompt_len++] = ch;
                app->prompt_buf[app->prompt_len] = '\0';
            }
        }
        ui_window_invalidate(win);
        return;
    }

    if (key == 111u && app->selected_idx >= 0) { /* DELETE */
        delete_selected(app);
        ui_window_invalidate(win);
    } else if (key == 28u && app->selected_idx >= 0 && (size_t)app->selected_idx < app->count) { /* ENTER */
        const fs_entry_t* e = &app->entries[app->selected_idx];
        if (e->is_dir) {
            char next[256];
            build_child_path(app->cwd, e->name, next, sizeof(next));
            load_directory(app, next);
            ui_window_invalidate(win);
        }
    } else if (key == 14u) { /* BACKSPACE -> Up */
        navigate_up(app);
        ui_window_invalidate(win);
    }
}

int main(void) {
    ui_window_t* win = ui_window_create("Files", 720u, 460u);
    if (!win) return 1;

    files_app_t app;
    memset(&app, 0, sizeof(app));
    app.selected_idx = -1;
    load_directory(&app, "/");

    ui_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_draw    = on_draw;
    cb.on_pointer = on_pointer;
    cb.on_key     = on_key;

    ui_window_run(win, &cb, &app, 1000);
    free(app.entries);
    ui_window_destroy(win);
    return 0;
}
