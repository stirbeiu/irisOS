/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/displayd/src/input.c
 * Purpose: VirtIO Input (keyboard/tablet) and UART Serial event processing,
 *          pointer grabs, hover-leave tracking, per-window cursor restoration,
 *          and evdev+UTF-8 keyboard routing.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include "compositor.h"
#include "login.h"

/* Window-level pointer grab & hover tracking */
static uint32_t s_win_grab_id  = 0;
static uint32_t s_win_hover_id = 0;

void input_reset_window_state(uint32_t removed_window_id) {
    if (removed_window_id == 0) {
        g_drag_window_id   = 0;
        g_resize_window_id = 0;
        g_resize_edges     = 0;
        g_resize_preview_w = 0;
        g_resize_preview_h = 0;
        s_win_grab_id      = 0;
        s_win_hover_id     = 0;
        g_drag_crash       = false;
        return;
    }
    if (g_drag_window_id == removed_window_id) g_drag_window_id = 0;
    if (g_resize_window_id == removed_window_id) {
        g_resize_window_id = 0;
        g_resize_edges     = 0;
        g_resize_preview_w = 0;
        g_resize_preview_h = 0;
        compositor_set_cursor_shape(WL_CURSOR_ARROW);
    }
    if (s_win_grab_id == removed_window_id)  s_win_grab_id  = 0;
    if (s_win_hover_id == removed_window_id) s_win_hover_id = 0;
}

static void clear_win_hover(void) {
    if (s_win_hover_id == 0) return;
    comp_window_t* prev = find_window(s_win_hover_id, NULL);
    if (prev && prev->is_wayland) {
        wl_compositor_send_window_leave(prev);
    }
    s_win_hover_id = 0;
}

/* ==============================================================================
 * UART Serial Console RX Thread
 * ============================================================================== */

static void uart_lock(void) {
    while (__atomic_test_and_set(&g_uart_lock, __ATOMIC_ACQUIRE)) {}
}

static void uart_unlock(void) {
    __atomic_clear(&g_uart_lock, __ATOMIC_RELEASE);
}

static void uart_rx_thread_entry(uintptr_t arg) {
    zx_handle_t rsrc = (zx_handle_t)arg;
    while (!g_shutdown) {
        char rx_c = 0;
        size_t len = 1;
        zx_status_t st = zx_debug_read(rsrc, &rx_c, &len);
        if (st == ZX_OK && len > 0) {
            uart_lock();
            if (g_uart_count < sizeof(g_uart_fifo)) {
                g_uart_fifo[g_uart_tail] = rx_c;
                g_uart_tail = (g_uart_tail + 1u) % sizeof(g_uart_fifo);
                g_uart_count++;
            }
            uart_unlock();
        } else {
            zx_nanosleep(zx_deadline_after(ZX_MSEC(2)));
        }
    }
    zx_thread_exit();
}

/* ==============================================================================
 * Input Subsystems Initialization
 * ============================================================================== */

void init_input_subsystems(void) {
    if (g_root_resource == ZX_HANDLE_INVALID) return;

    uint64_t ecam_phys = pci_get_default_ecam_base();
    zx_handle_t ecam_vmo = ZX_HANDLE_INVALID;
    if (ecam_phys != 0 &&
        zx_vmo_create_physical(g_root_resource, ecam_phys, PCI_ECAM_SIZE_16_BUSES, &ecam_vmo) == ZX_OK) {
        zx_vaddr_t ecam_vaddr = 0;
        zx_status_t st = zx_vmar_map(zx_vmar_root_self(),
                                     ZX_VM_PERM_READ | ZX_VM_PERM_WRITE | ZX_VM_MAP_RANGE,
                                     0, ecam_vmo, 0, PCI_ECAM_SIZE_16_BUSES, &ecam_vaddr);
        zx_handle_close(ecam_vmo);
        if (st == ZX_OK && ecam_vaddr != 0) {
            for (uint32_t idx = 0; idx < MAX_INPUT_DEVS; ++idx) {
                if (virtio_input_init_nth(ecam_vaddr, g_root_resource, idx,
                                          &g_input_devs[g_num_input_devs]) == ZX_OK) {
                    virtio_pci_dev_t* pdev = &g_input_devs[g_num_input_devs].pci_dev;
                    log_status(STATUS_OKAY, "displayd",
                               "Bound VirtIO Input device #%zu at PCI %02x:%02x.%x.",
                               g_num_input_devs, pdev->bus, pdev->dev, pdev->func);
                    g_num_input_devs++;
                } else {
                    break;
                }
            }
            zx_vmar_unmap(zx_vmar_root_self(), ecam_vaddr, PCI_ECAM_SIZE_16_BUSES);
        }
    }

    zx_handle_t proc = zx_process_self();
    if (proc == ZX_HANDLE_INVALID) proc = iris_process_self();
    if (proc != ZX_HANDLE_INVALID) {
        zx_handle_t thrd = ZX_HANDLE_INVALID;
        if (zx_thread_create(proc, "comp_uart_rx", 12, 0, &thrd) == ZX_OK) {
            zx_handle_t stack_vmo = ZX_HANDLE_INVALID;
            zx_vmo_create(65536, 0, &stack_vmo);
            zx_vaddr_t stack_base = 0;
            zx_vmar_map(zx_vmar_root_self(), ZX_VM_PERM_READ | ZX_VM_PERM_WRITE,
                        0, stack_vmo, 0, 65536, &stack_base);
            zx_handle_close(stack_vmo);
            uintptr_t sp = (stack_base + 65536) & ~(uintptr_t)0xF;
#if defined(__x86_64__)
            sp -= 8;
#endif
            zx_thread_start(thrd, (uintptr_t)uart_rx_thread_entry, sp, (uintptr_t)g_root_resource, 0);
            zx_handle_close(thrd);
            log_status(STATUS_OKAY, "displayd", "Routing VirtIO Input & UART serial events to focused window.");
        }
    }
}

/* ==============================================================================
 * Keyboard Event Routing
 * ============================================================================== */

void route_key_to_focused_window(uint32_t keycode, uint32_t state, uint32_t mods, char ch) {
    if (login_is_active()) {
        if (state != 0u) {
            if (ch != 0) login_handle_key(ch);
            else if (keycode != 0) login_handle_special_key(keycode);
        }
        return;
    }

    if (g_crash_dialog_active) {
        if (state != 0u && !g_unresp_dialog_active &&
            (ch == '\r' || ch == '\n' || ch == ' ' || (uint8_t)ch == 27 || keycode == 1u || keycode == 28u)) {
            close_crash_dialog();
        }
        return;
    }

    for (size_t i = g_num_windows; i > 0; --i) {
        comp_window_t* focused = &g_windows[i - 1];
        if (g_active_session_id != 0u && focused->session_id != g_active_session_id) continue;
        if (focused->is_minimized || focused->pending_close || focused->anim_kind == 2u || focused->anim_kind == 4u) continue;
        if (focused->is_wayland) {
            wl_compositor_send_key_ex(focused, keycode, state, mods, (uint32_t)(uint8_t)ch);
        }
        break;
    }
}

/* ==============================================================================
 * Mouse Button Handling
 * ============================================================================== */

static uint32_t hit_test_resize_edges(const comp_window_t* w, int32_t mx, int32_t my) {
    if (!w || w->is_minimized || w->is_maximized || w->pending_close || w->anim_kind == 2u || w->anim_kind == 4u) return 0u;
    uint32_t caps = (w->win_caps != 0u) ? w->win_caps : WL_WIN_CAP_ALL;
    if (!(caps & WL_WIN_CAP_RESIZABLE)) return 0u;
    int32_t fw = (int32_t)(w->client_w + 2u * (uint32_t)IRIS_WIN_BORDER_PX);
    int32_t fh = (int32_t)(w->client_h + (uint32_t)IRIS_WIN_TITLEBAR_H + 2u * (uint32_t)IRIS_WIN_BORDER_PX);
    const int32_t pad = 6;
    if (mx < w->x - pad || mx > w->x + fw + pad || my < w->y - pad || my > w->y + fh + pad) return 0u;
    uint32_t edges = 0u;
    if (mx <= w->x + pad)      edges |= 1u; /* Left */
    if (mx >= w->x + fw - pad) edges |= 2u; /* Right */
    if (my <= w->y + pad)      edges |= 4u; /* Top */
    if (my >= w->y + fh - pad) edges |= 8u; /* Bottom */
    return edges;
}

static uint32_t cursor_for_resize_edges(uint32_t edges) {
    if (edges == (1u | 4u) || edges == (2u | 8u)) return WL_CURSOR_RESIZE_NWSE;
    if (edges == (2u | 4u) || edges == (1u | 8u)) return WL_CURSOR_RESIZE_NESW;
    if (edges & (1u | 2u))                        return WL_CURSOR_RESIZE_EW;
    if (edges & (4u | 8u))                        return WL_CURSOR_RESIZE_NS;
    return WL_CURSOR_ARROW;
}

void handle_mouse_button(bool pressed) {
    g_btn_left_down = pressed;
    if (!pressed) {
        if (g_resize_window_id != 0u) {
            comp_window_t* rw = find_window(g_resize_window_id, NULL);
            if (rw && rw->is_wayland && g_resize_preview_w >= 280u && g_resize_preview_h >= 180u) {
                dirty_rect_union_window(rw);
                rw->x = g_resize_preview_x;
                rw->y = g_resize_preview_y;
                uint32_t new_cw = g_resize_preview_w - 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                uint32_t new_ch = g_resize_preview_h - (uint32_t)IRIS_WIN_TITLEBAR_H - 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                if (g_wl_server && rw->wl_client_fd >= 0) {
                    wl_server_send_surface_configure(g_wl_server, rw->wl_client_fd, rw->wl_surface_id, new_cw, new_ch);
                }
            }
            g_resize_window_id = 0u;
            g_resize_edges     = 0u;
            g_resize_preview_w = 0u;
            g_resize_preview_h = 0u;
            compositor_set_cursor_shape(WL_CURSOR_ARROW);
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            return;
        }
        if (g_drag_window_id != 0u || g_drag_crash) {
            g_drag_window_id = 0u;
            g_drag_crash     = false;
            return;
        }
        if (login_is_active()) {
            login_handle_mouse_up(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
            return;
        }
        if (s_win_grab_id != 0u) {
            comp_window_t* gw = find_window(s_win_grab_id, NULL);
            s_win_grab_id = 0u;
            if (gw && gw->is_wayland && !gw->is_minimized) {
                int32_t lx = g_cursor_x - (gw->x + IRIS_WIN_BORDER_PX);
                int32_t ly = g_cursor_y - (gw->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H);
                wl_compositor_send_window_pointer(gw, lx, ly, true, false);
            }
            return;
        }
        if (g_num_wl_layers > 0 && wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, true, false)) {
            return;
        }
        return;
    }

    if (login_is_active()) {
        login_handle_click(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
        return;
    }

    if (g_crash_dialog_active && g_crash_surface != NULL) {
        uint32_t fw = g_crash_win.client_w + (2u * (uint32_t)IRIS_WIN_BORDER_PX);
        int32_t  tb_bottom = g_crash_win.y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;

        int32_t tb_x = g_crash_win.x + IRIS_WIN_BORDER_PX;
        int32_t tb_y = g_crash_win.y + IRIS_WIN_BORDER_PX;
        int32_t btn_cls_x = tb_x + (int32_t)g_crash_win.client_w - 30;
        if (g_cursor_x >= btn_cls_x && g_cursor_x < tb_x + (int32_t)g_crash_win.client_w &&
            g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
            if (g_unresp_dialog_active) {
                /* Treat [X] on the Not Responding dialog as "Wait" */
                unresp_dialog_handle_click(-1, -1);
            } else {
                close_crash_dialog();
            }
            return;
        }

        int32_t client_top_x = g_crash_win.x + IRIS_WIN_BORDER_PX;
        int32_t client_top_y = g_crash_win.y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;
        if (g_unresp_dialog_active) {
            if (unresp_dialog_handle_click(g_cursor_x - client_top_x, g_cursor_y - client_top_y)) {
                return;
            }
        } else if (g_oom_dialog_active &&
                   oom_dialog_handle_click(g_cursor_x - client_top_x, g_cursor_y - client_top_y)) {
            return;
        } else {
            int32_t btn_x = client_top_x + (int32_t)g_crash_win.client_w - 110;
            int32_t btn_y_ok = client_top_y + (int32_t)g_crash_win.client_h - 44;
            if (g_cursor_x >= btn_x && g_cursor_x < btn_x + 90 &&
                g_cursor_y >= btn_y_ok && g_cursor_y < btn_y_ok + 28) {
                close_crash_dialog();
                return;
            }
        }

        if (g_cursor_x >= g_crash_win.x && g_cursor_x < g_crash_win.x + (int32_t)fw &&
            g_cursor_y >= g_crash_win.y && g_cursor_y < tb_bottom) {
            g_drag_crash = true;
            g_drag_off_x = g_cursor_x - g_crash_win.x;
            g_drag_off_y = g_cursor_y - g_crash_win.y;
        }
        return;
    }

    /* Check standalone Wayland shell layers (TOP & OVERLAY) */
    if (g_num_wl_layers > 0 && wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, true, true)) {
        clear_win_hover();
        return;
    }

    /* Hit-test windows from top of Z-order down to bottom */
    for (size_t idx = g_num_windows; idx > 0; --idx) {
        size_t i = idx - 1;
        comp_window_t* w = &g_windows[i];
        if (g_active_session_id != 0u && w->session_id != g_active_session_id) continue;
        if (w->is_minimized || w->pending_close || w->anim_kind == 2u || w->anim_kind == 4u) continue;
        uint32_t fw = w->client_w + (2u * (uint32_t)IRIS_WIN_BORDER_PX);
        uint32_t fh = w->client_h + (uint32_t)IRIS_WIN_TITLEBAR_H + (2u * (uint32_t)IRIS_WIN_BORDER_PX);

        uint32_t redges = hit_test_resize_edges(w, g_cursor_x, g_cursor_y);
        if (redges != 0u) {
            clear_win_hover();
            if (i + 1 < g_num_windows) {
                comp_window_t picked = g_windows[i];
                for (size_t j = i; j + 1 < g_num_windows; ++j) g_windows[j] = g_windows[j + 1];
                g_windows[g_num_windows - 1] = picked;
                w = &g_windows[g_num_windows - 1];
            }
            g_resize_window_id = w->window_id;
            g_resize_edges     = redges;
            g_resize_start_mx  = g_cursor_x;
            g_resize_start_my  = g_cursor_y;
            g_resize_orig_x    = w->x;
            g_resize_orig_y    = w->y;
            g_resize_orig_w    = fw;
            g_resize_orig_h    = fh;
            g_resize_preview_x = w->x;
            g_resize_preview_y = w->y;
            g_resize_preview_w = fw;
            g_resize_preview_h = fh;
            compositor_set_cursor_shape(cursor_for_resize_edges(redges));
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            break;
        }

        if (g_cursor_x >= w->x && g_cursor_x < w->x + (int32_t)fw &&
            g_cursor_y >= w->y && g_cursor_y < w->y + (int32_t)fh) {
            if (i + 1 < g_num_windows) {
                comp_window_t picked = g_windows[i];
                for (size_t j = i; j + 1 < g_num_windows; ++j) g_windows[j] = g_windows[j + 1];
                g_windows[g_num_windows - 1] = picked;
                w = &g_windows[g_num_windows - 1];
                dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            }

            int32_t tb_x = w->x + IRIS_WIN_BORDER_PX;
            int32_t tb_y = w->y + IRIS_WIN_BORDER_PX;
            uint32_t caps = (w->win_caps != 0u) ? w->win_caps : WL_WIN_CAP_ALL;
            if (g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                clear_win_hover();
                int32_t btn_min_x = tb_x + (int32_t)w->client_w - 90;
                int32_t btn_max_x = tb_x + (int32_t)w->client_w - 60;
                int32_t btn_cls_x = tb_x + (int32_t)w->client_w - 30;
                if (w->client_w >= 110u && g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                    if ((caps & WL_WIN_CAP_MINIMIZABLE) && g_cursor_x >= btn_min_x && g_cursor_x < btn_max_x) {
                        w->anim_kind     = 4u;
                        w->anim_start_ns = zx_clock_get_monotonic();
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                    if ((caps & WL_WIN_CAP_MAXIMIZABLE) && g_cursor_x >= btn_max_x && g_cursor_x < btn_cls_x) {
                        dirty_rect_union_window(w);
                        w->anim_kind     = 3u;
                        w->anim_start_ns = zx_clock_get_monotonic();
                        w->anim_from_x   = w->x;
                        w->anim_from_y   = w->y;
                        if (!w->is_maximized) {
                            w->saved_x = w->x;
                            w->saved_y = w->y;
                            w->saved_w = w->client_w;
                            w->saved_h = w->client_h;
                            w->is_maximized = true;
                            w->x = 0;
                            w->y = 0;
                            uint32_t max_cw = g_fb_width - 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                            uint32_t max_ch = g_fb_height - (uint32_t)IRIS_TASKBAR_H - (uint32_t)IRIS_WIN_TITLEBAR_H - 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                            if (g_wl_server && w->is_wayland && w->wl_client_fd >= 0) {
                                wl_server_send_surface_configure(g_wl_server, w->wl_client_fd, w->wl_surface_id, max_cw, max_ch);
                            }
                        } else {
                            w->is_maximized = false;
                            w->x = w->saved_x;
                            w->y = w->saved_y;
                            if (g_wl_server && w->is_wayland && w->wl_client_fd >= 0 && w->saved_w > 0 && w->saved_h > 0) {
                                wl_server_send_surface_configure(g_wl_server, w->wl_client_fd, w->wl_surface_id, w->saved_w, w->saved_h);
                            }
                        }
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                    if ((caps & WL_WIN_CAP_CLOSABLE) && g_cursor_x >= btn_cls_x && g_cursor_x < tb_x + (int32_t)w->client_w) {
                        if (w->is_unresponsive) {
                            compositor_show_unresponsive_dialog(w);
                            break;
                        }
                        if (g_drag_window_id == w->window_id) g_drag_window_id = 0;
                        w->anim_kind     = 2u;
                        w->anim_start_ns = zx_clock_get_monotonic();
                        w->pending_close = true;
                        wl_compositor_ping_window(w, true);
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                }
                if (!w->is_maximized) {
                    g_drag_window_id = w->window_id;
                    g_drag_off_x     = g_cursor_x - w->x;
                    g_drag_off_y     = g_cursor_y - w->y;
                }
            } else if (w->is_wayland) {
                s_win_grab_id = w->window_id;
                int32_t lx = g_cursor_x - (w->x + IRIS_WIN_BORDER_PX);
                int32_t ly = g_cursor_y - (w->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H);
                wl_compositor_send_window_pointer(w, lx, ly, true, true);
            }
            break;
        }
    }
}

/* ==============================================================================
 * Input Device Polling & Event Coalescing
 * ============================================================================== */

static uint32_t build_mod_mask(const virtio_input_dev_t* dev) {
    uint32_t m = 0u;
    if (dev->shift_down) m |= WL_MOD_SHIFT;
    if (dev->ctrl_down)  m |= WL_MOD_CTRL;
    if (dev->alt_down)   m |= WL_MOD_ALT;
    if (dev->caps_lock)  m |= WL_MOD_CAPS;
    return m;
}

void poll_input_devices(void) {
    bool cursor_moved = false;

    for (size_t d = 0; d < g_num_input_devs; ++d) {
        virtio_input_dev_t* dev = &g_input_devs[d];
        if (!dev->active) continue;

        virtio_input_event_t evs[32];
        size_t n_evs = 0;
        while (virtio_input_poll_raw(dev, evs, 32, &n_evs) == ZX_OK && n_evs > 0) {
            for (size_t i = 0; i < n_evs; ++i) {
                uint16_t type = evs[i].type;
                uint16_t code = evs[i].code;
                uint32_t val  = evs[i].value;

                if (type == EV_ABS) {
                    if (code == ABS_X) {
                        if (val > ABS_MAX_VAL) val = ABS_MAX_VAL;
                        int32_t nx = (int32_t)(((uint64_t)val * (uint64_t)g_fb_width) / (ABS_MAX_VAL + 1ULL));
                        if (nx < 0) nx = 0;
                        if ((uint32_t)nx >= g_fb_width) nx = (int32_t)g_fb_width - 1;
                        if (nx != g_cursor_x) { g_cursor_x = nx; cursor_moved = true; }
                    } else if (code == ABS_Y) {
                        if (val > ABS_MAX_VAL) val = ABS_MAX_VAL;
                        int32_t ny = (int32_t)(((uint64_t)val * (uint64_t)g_fb_height) / (ABS_MAX_VAL + 1ULL));
                        if (ny < 0) ny = 0;
                        if ((uint32_t)ny >= g_fb_height) ny = (int32_t)g_fb_height - 1;
                        if (ny != g_cursor_y) { g_cursor_y = ny; cursor_moved = true; }
                    }
                } else if (type == EV_REL) {
                    int32_t delta = (int32_t)val;
                    if (code == REL_X && delta != 0) {
                        int32_t nx = g_cursor_x + delta;
                        if (nx < 0) nx = 0;
                        if ((uint32_t)nx >= g_fb_width) nx = (int32_t)g_fb_width - 1;
                        g_cursor_x = nx; cursor_moved = true;
                    } else if (code == REL_Y && delta != 0) {
                        int32_t ny = g_cursor_y + delta;
                        if (ny < 0) ny = 0;
                        if ((uint32_t)ny >= g_fb_height) ny = (int32_t)g_fb_height - 1;
                        g_cursor_y = ny; cursor_moved = true;
                    }
                } else if (type == EV_KEY) {
                    if (code == BTN_LEFT) {
                        handle_mouse_button(val != 0);
                    } else if (code == 0x111u /* BTN_RIGHT */) {
                        if (!login_is_active() && g_num_wl_layers > 0) {
                            wl_compositor_handle_right_click(g_cursor_x, g_cursor_y, val != 0);
                        }
                    } else if (code == KEY_LEFTSHIFT) {
                        dev->shift_l = (val != 0);
                        dev->shift_down = (dev->shift_l || dev->shift_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_RIGHTSHIFT) {
                        dev->shift_r = (val != 0);
                        dev->shift_down = (dev->shift_l || dev->shift_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_LEFTCTRL) {
                        dev->ctrl_l = (val != 0);
                        dev->ctrl_down = (dev->ctrl_l || dev->ctrl_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_RIGHTCTRL) {
                        dev->ctrl_r = (val != 0);
                        dev->ctrl_down = (dev->ctrl_l || dev->ctrl_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_LEFTALT) {
                        dev->alt_l = (val != 0);
                        dev->alt_down = (dev->alt_l || dev->alt_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_RIGHTALT) {
                        dev->alt_r = (val != 0);
                        dev->alt_down = (dev->alt_l || dev->alt_r);
                        route_key_to_focused_window(code, val != 0 ? 1u : 0u, build_mod_mask(dev), 0);
                    } else if (code == KEY_CAPSLOCK && val == 1) {
                        dev->caps_lock = !dev->caps_lock;
                    } else if (val == 0 || val == 1 || val == 2) {
                        uint32_t mods = build_mod_mask(dev);
                        int ch = (val != 0) ? virtio_input_translate_key(code, dev->shift_down, dev->ctrl_down, dev->caps_lock) : -1;
                        route_key_to_focused_window(code, (val != 0) ? 1u : 0u, mods, (ch >= 0) ? (char)ch : 0);
                    }
                }
            }
        }
    }

    /* Drain any UART serial input characters */
    for (;;) {
        char uch = 0;
        bool has_uch = false;
        uart_lock();
        if (g_uart_count > 0) {
            uch = g_uart_fifo[g_uart_head];
            g_uart_head = (g_uart_head + 1u) % sizeof(g_uart_fifo);
            g_uart_count--;
            has_uch = true;
        }
        uart_unlock();
        if (!has_uch) break;
        route_key_to_focused_window(0u, 1u, 0u, uch);
    }

    /* Update drag/resize/hover state and dirty rects on cursor move */
    if (cursor_moved) {
        g_cursor_dirty = true;

        int32_t max_win_y = (int32_t)g_fb_height - IRIS_TASKBAR_H - IRIS_WIN_TITLEBAR_H;
        if (g_btn_left_down && g_drag_crash && g_crash_dialog_active && g_crash_surface != NULL) {
            dirty_rect_union_window(&g_crash_win);
            g_crash_win.x = g_cursor_x - g_drag_off_x;
            g_crash_win.y = g_cursor_y - g_drag_off_y;
            if (g_crash_win.y < 0) g_crash_win.y = 0;
            if (g_crash_win.y > max_win_y) g_crash_win.y = max_win_y;
            dirty_rect_union_window(&g_crash_win);
        } else if (g_btn_left_down && g_resize_window_id != 0u) {
            int32_t dx = g_cursor_x - g_resize_start_mx;
            int32_t dy = g_cursor_y - g_resize_start_my;
            int32_t nx = g_resize_orig_x;
            int32_t ny = g_resize_orig_y;
            int32_t nw = (int32_t)g_resize_orig_w;
            int32_t nh = (int32_t)g_resize_orig_h;
            if (g_resize_edges & 1u) { nx += dx; nw -= dx; if (nw < 280) { nx -= (280 - nw); nw = 280; } }
            if (g_resize_edges & 2u) { nw += dx; if (nw < 280) nw = 280; }
            if (g_resize_edges & 4u) { ny += dy; nh -= dy; if (nh < 180) { ny -= (180 - nh); nh = 180; } }
            if (g_resize_edges & 8u) { nh += dy; if (nh < 180) nh = 180; }
            if (ny < 0) ny = 0;
            g_resize_preview_x = nx;
            g_resize_preview_y = ny;
            g_resize_preview_w = (uint32_t)nw;
            g_resize_preview_h = (uint32_t)nh;
            dirty_rect_union(0, 0, g_fb_width, g_fb_height);
        } else if (g_btn_left_down && g_drag_window_id != 0) {
            comp_window_t* win = find_window(g_drag_window_id, NULL);
            if (win) {
                dirty_rect_union_window(win);
                win->x = g_cursor_x - g_drag_off_x;
                win->y = g_cursor_y - g_drag_off_y;
                if (win->y < 0) win->y = 0;
                if (win->y > max_win_y) win->y = max_win_y;
                dirty_rect_union_window(win);
            }
        } else if (g_btn_left_down && s_win_grab_id != 0) {
            comp_window_t* gw = find_window(s_win_grab_id, NULL);
            if (gw && gw->is_wayland && !gw->is_minimized) {
                int32_t lx = g_cursor_x - (gw->x + IRIS_WIN_BORDER_PX);
                int32_t ly = g_cursor_y - (gw->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H);
                wl_compositor_send_window_pointer(gw, lx, ly, false, false);
            }
        } else if (login_is_active()) {
            login_handle_hover(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
        } else {
            bool over_layer = (g_num_wl_layers > 0) &&
                              wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, false, false);
            if (over_layer) {
                clear_win_hover();
            } else if (g_num_windows > 0 && !g_crash_dialog_active) {
                bool hit_any = false;
                for (size_t i = g_num_windows; i > 0; --i) {
                    comp_window_t* top = &g_windows[i - 1];
                    if (g_active_session_id != 0u && top->session_id != g_active_session_id) continue;
                    if (top->is_minimized || top->pending_close || top->anim_kind == 2u || top->anim_kind == 4u) continue;

                    uint32_t re = hit_test_resize_edges(top, g_cursor_x, g_cursor_y);
                    if (re != 0u) {
                        clear_win_hover();
                        compositor_set_cursor_shape(cursor_for_resize_edges(re));
                        hit_any = true;
                        break;
                    }

                    uint32_t fw = top->client_w + 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                    uint32_t fh = top->client_h + (uint32_t)IRIS_WIN_TITLEBAR_H + 2u * (uint32_t)IRIS_WIN_BORDER_PX;
                    if (g_cursor_x >= top->x && g_cursor_x < top->x + (int32_t)fw &&
                        g_cursor_y >= top->y && g_cursor_y < top->y + (int32_t)fh) {
                        hit_any = true;
                        int32_t tb_x = top->x + IRIS_WIN_BORDER_PX;
                        int32_t tb_y = top->y + IRIS_WIN_BORDER_PX;
                        int32_t cx   = top->x + IRIS_WIN_BORDER_PX;
                        int32_t cy   = top->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;

                        if (g_cursor_y < cy) {
                            clear_win_hover();
                            if (g_cursor_x >= tb_x + (int32_t)top->client_w - 90 &&
                                g_cursor_x < tb_x + (int32_t)top->client_w &&
                                g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                                compositor_set_cursor_shape(WL_CURSOR_HAND);
                                dirty_rect_union(tb_x + (int32_t)top->client_w - 92, tb_y, 94u, (uint32_t)IRIS_WIN_TITLEBAR_H);
                            } else {
                                compositor_set_cursor_shape(WL_CURSOR_ARROW);
                            }
                        } else if (top->is_wayland) {
                            if (s_win_hover_id != top->window_id) {
                                clear_win_hover();
                                s_win_hover_id = top->window_id;
                            }
                            compositor_set_cursor_shape(top->cursor_shape);
                            wl_compositor_send_window_pointer(top, g_cursor_x - cx, g_cursor_y - cy, false, false);
                        }
                        break; /* Stop at topmost window covering cursor (no bleed-through) */
                    }
                }
                if (!hit_any) {
                    clear_win_hover();
                    compositor_set_cursor_shape(WL_CURSOR_ARROW);
                }
            } else {
                clear_win_hover();
                compositor_set_cursor_shape(WL_CURSOR_ARROW);
            }

            /* Focused window caption button hover state (dirty only 96x30 strip when changed) */
            static int     s_prev_cap_btn = -1;
            static int32_t s_prev_cap_bx  = 0;
            static int32_t s_prev_cap_by  = 0;

            const comp_window_t* top_w = NULL;
            for (size_t i = g_num_windows; i > 0; --i) {
                if ((g_active_session_id == 0u || g_windows[i - 1].session_id == g_active_session_id) &&
                    !g_windows[i - 1].is_minimized) {
                    top_w = &g_windows[i - 1];
                    break;
                }
            }

            int     cur_cap_btn = -1;
            int32_t cur_cap_bx  = 0;
            int32_t cur_cap_by  = 0;
            if (top_w && top_w->client_w >= 110u && !over_layer && !g_crash_dialog_active) {
                int32_t tb_x      = top_w->x + IRIS_WIN_BORDER_PX;
                int32_t tb_y      = top_w->y + IRIS_WIN_BORDER_PX;
                int32_t btn_min_x = tb_x + (int32_t)top_w->client_w - 90;
                int32_t btn_max_x = tb_x + (int32_t)top_w->client_w - 60;
                int32_t btn_cls_x = tb_x + (int32_t)top_w->client_w - 30;
                cur_cap_bx        = btn_min_x - 2;
                cur_cap_by        = tb_y;
                if (g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                    if (g_cursor_x >= btn_min_x && g_cursor_x < btn_max_x) cur_cap_btn = 0;
                    else if (g_cursor_x >= btn_max_x && g_cursor_x < btn_cls_x) cur_cap_btn = 1;
                    else if (g_cursor_x >= btn_cls_x && g_cursor_x < tb_x + (int32_t)top_w->client_w) cur_cap_btn = 2;
                }
            }

            if (cur_cap_btn != s_prev_cap_btn) {
                if (s_prev_cap_btn >= 0) {
                    dirty_rect_union(s_prev_cap_bx, s_prev_cap_by, 96u, (uint32_t)IRIS_WIN_TITLEBAR_H);
                }
                if (cur_cap_btn >= 0 && (cur_cap_bx != s_prev_cap_bx || cur_cap_by != s_prev_cap_by || s_prev_cap_btn < 0)) {
                    dirty_rect_union(cur_cap_bx, cur_cap_by, 96u, (uint32_t)IRIS_WIN_TITLEBAR_H);
                }
                s_prev_cap_btn = cur_cap_btn;
                s_prev_cap_bx  = cur_cap_bx;
                s_prev_cap_by  = cur_cap_by;
            }
        }
    }
}
