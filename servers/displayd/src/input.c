/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/displayd/src/input.c
 * Purpose: VirtIO Input (keyboard/tablet) and UART Serial event processing.
 *
 * Licensing: MIT License. Permissive Zone 1 / Ring 3 system server.
 */

#include "compositor.h"
#include "login.h"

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
    if (g_root_resource == ZX_HANDLE_INVALID) {
        return;
    }

    /* 1. Discover and bind all PCIe VirtIO Input devices (keyboard + tablet) */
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
        }
    }

    /* 2. Start UART serial console reader thread */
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
 * Keyboard Event Routing (Decoupled from Rendering)
 * ============================================================================== */

void route_key_to_focused_window(char ch) {
    if (taskbar_wake_from_sleep()) {
        compositor_invalidate_crossfade_target();
        return;
    }

    if (login_is_active()) {
        login_handle_key(ch);
        return;
    }

    if (g_crash_dialog_active) {
        if (ch == '\r' || ch == '\n' || ch == ' ' || (uint8_t)ch == 27) {
            close_crash_dialog();
            return;
        }
    }

    if (g_num_windows > 0) {
        comp_window_t* focused = &g_windows[g_num_windows - 1];
        if (focused->is_wayland) {
            wl_compositor_send_key(focused, ch);
        } else {
            window_push_key(focused, ch);
        }
    }
}

/* ==============================================================================
 * Mouse Button Handling
 * ============================================================================== */

void handle_mouse_button(bool pressed) {
    g_btn_left_down = pressed;
    if (!pressed) {
        g_drag_window_id = 0;
        g_drag_crash     = false;
        if (login_is_active()) {
            login_handle_mouse_up(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
            return;
        }
        if (g_num_wl_layers > 0 && wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, true, false)) {
            return;
        }
        if (g_num_windows > 0) {
            comp_window_t* top = &g_windows[g_num_windows - 1];
            if (top->is_wayland && !top->is_minimized) {
                int32_t lx = g_cursor_x - (top->x + IRIS_WIN_BORDER_PX);
                int32_t ly = g_cursor_y - (top->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H);
                wl_compositor_send_window_pointer(top, lx, ly, true, false);
            }
        }
        return;
    }

    if (taskbar_wake_from_sleep()) {
        compositor_invalidate_crossfade_target();
        return;
    }

    if (login_is_active()) {
        login_handle_click(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
        return;
    }

    if (g_crash_dialog_active && g_crash_surface != NULL) {
        uint32_t fw = g_crash_win.client_w + (2u * IRIS_WIN_BORDER_PX);
        int32_t  tb_bottom = g_crash_win.y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;

        /* Check right-aligned close button on title bar (tb_x + cw - 28, tb_y + 4, size 26x22) */
        int32_t tb_x = g_crash_win.x + IRIS_WIN_BORDER_PX;
        int32_t tb_y = g_crash_win.y + IRIS_WIN_BORDER_PX;
        int32_t btn_cls_x = tb_x + (int32_t)g_crash_win.client_w - 28;
        int32_t btn_y     = tb_y + 4;
        if (g_cursor_x >= btn_cls_x && g_cursor_x < btn_cls_x + 26 &&
            g_cursor_y >= btn_y && g_cursor_y < btn_y + 22) {
            close_crash_dialog();
            return;
        }

        /* Check "OK" / "Close" button in client area (btn_x = cw - 110, btn_y = ch - 44, size 90x28) */
        int32_t client_top_x = g_crash_win.x + IRIS_WIN_BORDER_PX;
        int32_t client_top_y = g_crash_win.y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;
        if (g_oom_dialog_active &&
            oom_dialog_handle_click(g_cursor_x - client_top_x, g_cursor_y - client_top_y)) {
            return;
        }
        int32_t btn_x = client_top_x + (int32_t)g_crash_win.client_w - 110;
        int32_t btn_y_ok = client_top_y + (int32_t)g_crash_win.client_h - 44;
        if (g_cursor_x >= btn_x && g_cursor_x < btn_x + 90 &&
            g_cursor_y >= btn_y_ok && g_cursor_y < btn_y_ok + 28) {
            close_crash_dialog();
            return;
        }

        /* Check if dragging title bar */
        if (g_cursor_x >= g_crash_win.x && g_cursor_x < g_crash_win.x + (int32_t)fw &&
            g_cursor_y >= g_crash_win.y && g_cursor_y < tb_bottom) {
            g_drag_crash = true;
            g_drag_off_x = g_cursor_x - g_crash_win.x;
            g_drag_off_y = g_cursor_y - g_crash_win.y;
        }
        return;
    }

    /* Check standalone Wayland shell layers (legacy built-in taskbar removed) */
    if (g_num_wl_layers > 0 && wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, true, true)) {
        return;
    }

    /* Hit-test windows from top of Z-order down to bottom */
    for (size_t idx = g_num_windows; idx > 0; --idx) {
        size_t i = idx - 1;
        comp_window_t* w = &g_windows[i];
        if (w->is_minimized) continue;
        uint32_t fw = w->client_w + (2u * IRIS_WIN_BORDER_PX);
        uint32_t fh = w->client_h + IRIS_WIN_TITLEBAR_H + (2u * IRIS_WIN_BORDER_PX);

        if (g_cursor_x >= w->x && g_cursor_x < w->x + (int32_t)fw &&
            g_cursor_y >= w->y && g_cursor_y < w->y + (int32_t)fh) {
            /* Bring window to front of Z-order if not already top */
            if (i + 1 < g_num_windows) {
                comp_window_t picked = g_windows[i];
                for (size_t j = i; j + 1 < g_num_windows; ++j) {
                    g_windows[j] = g_windows[j + 1];
                }
                g_windows[g_num_windows - 1] = picked;
                w = &g_windows[g_num_windows - 1];
                dirty_rect_union(0, 0, g_fb_width, g_fb_height);
            }

            /* Check if click is inside the 30px title bar */
            int32_t tb_x = w->x + IRIS_WIN_BORDER_PX;
            int32_t tb_y = w->y + IRIS_WIN_BORDER_PX;
            if (g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                int32_t btn_min_x = tb_x + (int32_t)w->client_w - 88;
                int32_t btn_max_x = tb_x + (int32_t)w->client_w - 58;
                int32_t btn_cls_x = tb_x + (int32_t)w->client_w - 28;
                if (w->client_w >= 110u && g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                    if (g_cursor_x >= btn_min_x - 2 && g_cursor_x < btn_min_x + 28) {
                        w->is_minimized = true;
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                    if (g_cursor_x >= btn_max_x - 2 && g_cursor_x < btn_max_x + 28) {
                        if (!w->is_maximized) {
                            w->saved_x = w->x;
                            w->saved_y = w->y;
                            w->is_maximized = true;
                            w->x = ((int32_t)g_fb_width - (int32_t)fw) / 2;
                            w->y = 0;
                        } else {
                            w->is_maximized = false;
                            w->x = w->saved_x;
                            w->y = w->saved_y;
                        }
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                    if (g_cursor_x >= btn_cls_x - 2 && g_cursor_x < btn_cls_x + 28) {
                        /* Close and destroy the window cleanly:
                         * - Wayland windows: disconnect client socket (triggers POLLHUP -> clean exit)
                         * - Legacy windows: close event_channel (triggers PEER_CLOSED -> clean exit) */
                        if (g_drag_window_id == w->window_id) {
                            g_drag_window_id = 0;
                        }
                        if (w->is_wayland && g_wl_server != NULL) {
                            int wfd = w->wl_client_fd;
                            wl_server_close_client(g_wl_server, wfd);
                        } else {
                            size_t widx = 0;
                            if (find_window(w->window_id, &widx) != NULL) {
                                release_window_resources(&g_windows[widx]);
                                for (size_t j = widx; j + 1 < g_num_windows; ++j) {
                                    g_windows[j] = g_windows[j + 1];
                                }
                                g_num_windows--;
                            }
                        }
                        dirty_rect_union(0, 0, g_fb_width, g_fb_height);
                        break;
                    }
                }
                g_drag_window_id = w->window_id;
                g_drag_off_x     = g_cursor_x - w->x;
                g_drag_off_y     = g_cursor_y - w->y;
            } else if (w->is_wayland) {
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

void poll_input_devices(void) {
    bool cursor_moved = false;

    for (size_t d = 0; d < g_num_input_devs; ++d) {
        virtio_input_dev_t* dev = &g_input_devs[d];
        if (!dev->active) continue;

        virtio_input_event_t evs[32];
        size_t n_evs = 0;
        /* Coalesce: drain all pending events on this device */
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
                        if (nx != g_cursor_x) {
                            g_cursor_x = nx;
                            cursor_moved = true;
                        }
                    } else if (code == ABS_Y) {
                        if (val > ABS_MAX_VAL) val = ABS_MAX_VAL;
                        int32_t ny = (int32_t)(((uint64_t)val * (uint64_t)g_fb_height) / (ABS_MAX_VAL + 1ULL));
                        if (ny < 0) ny = 0;
                        if ((uint32_t)ny >= g_fb_height) ny = (int32_t)g_fb_height - 1;
                        if (ny != g_cursor_y) {
                            g_cursor_y = ny;
                            cursor_moved = true;
                        }
                    }
                } else if (type == EV_REL) {
                    int32_t delta = (int32_t)val;
                    if (code == REL_X && delta != 0) {
                        int32_t nx = g_cursor_x + delta;
                        if (nx < 0) nx = 0;
                        if ((uint32_t)nx >= g_fb_width) nx = (int32_t)g_fb_width - 1;
                        g_cursor_x = nx;
                        cursor_moved = true;
                    } else if (code == REL_Y && delta != 0) {
                        int32_t ny = g_cursor_y + delta;
                        if (ny < 0) ny = 0;
                        if ((uint32_t)ny >= g_fb_height) ny = (int32_t)g_fb_height - 1;
                        g_cursor_y = ny;
                        cursor_moved = true;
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
                    } else if (code == KEY_RIGHTSHIFT) {
                        dev->shift_r = (val != 0);
                        dev->shift_down = (dev->shift_l || dev->shift_r);
                    } else if (code == KEY_LEFTCTRL) {
                        dev->ctrl_l = (val != 0);
                        dev->ctrl_down = (dev->ctrl_l || dev->ctrl_r);
                    } else if (code == KEY_RIGHTCTRL) {
                        dev->ctrl_r = (val != 0);
                        dev->ctrl_down = (dev->ctrl_l || dev->ctrl_r);
                    } else if (code == KEY_LEFTALT) {
                        dev->alt_l = (val != 0);
                        dev->alt_down = (dev->alt_l || dev->alt_r);
                    } else if (code == KEY_RIGHTALT) {
                        dev->alt_r = (val != 0);
                        dev->alt_down = (dev->alt_l || dev->alt_r);
                    } else if (code == KEY_CAPSLOCK && val == 1) {
                        dev->caps_lock = !dev->caps_lock;
                    } else if (val == 1 || val == 2) {
                        const char* esc_seq = NULL;
                        switch (code) {
                            case KEY_UP:     esc_seq = "\033[A"; break;
                            case KEY_DOWN:   esc_seq = "\033[B"; break;
                            case KEY_RIGHT:  esc_seq = "\033[C"; break;
                            case KEY_LEFT:   esc_seq = "\033[D"; break;
                            case KEY_HOME:   esc_seq = "\033[H"; break;
                            case KEY_END:    esc_seq = "\033[F"; break;
                            case KEY_DELETE: esc_seq = "\033[3~"; break;
                            default: break;
                        }
                        if (esc_seq != NULL) {
                            if (login_is_active()) {
                                login_handle_special_key(code);
                            } else {
                                for (size_t si = 0; esc_seq[si] != '\0'; si++) {
                                    route_key_to_focused_window(esc_seq[si]);
                                }
                            }
                        } else {
                            int ch = virtio_input_translate_key(code, dev->shift_down, dev->ctrl_down, dev->caps_lock);
                            if (ch >= 0) {
                                route_key_to_focused_window((char)ch);
                            }
                        }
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
        route_key_to_focused_window(uch);
    }

    /* Update drag state and dirty rects on cursor move */
    if (cursor_moved) {
        g_cursor_dirty = true;

        int32_t max_win_y = (int32_t)g_fb_height - IRIS_TASKBAR_H - IRIS_WIN_TITLEBAR_H;
        if (g_btn_left_down && taskbar_handle_mouse_move(g_cursor_x, g_cursor_y)) {
            /* Taskbar dock/Start-Menu drag-and-drop ghost moved */
        } else if (g_btn_left_down && g_drag_crash && g_crash_dialog_active && g_crash_surface != NULL) {
            dirty_rect_union_window(&g_crash_win);
            g_crash_win.x = g_cursor_x - g_drag_off_x;
            g_crash_win.y = g_cursor_y - g_drag_off_y;
            if (g_crash_win.y < 0) g_crash_win.y = 0;
            if (g_crash_win.y > max_win_y) g_crash_win.y = max_win_y;
            dirty_rect_union_window(&g_crash_win);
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
        } else if (login_is_active()) {
            login_handle_hover(g_cursor_x, g_cursor_y, g_fb_width, g_fb_height);
        } else {
            bool over_layer = (g_num_wl_layers > 0) &&
                              wl_compositor_handle_pointer(g_cursor_x, g_cursor_y, false, false);
            if (!over_layer && g_num_windows > 0) {
                comp_window_t* top = &g_windows[g_num_windows - 1];
                if (top->is_wayland && !top->is_minimized) {
                    int32_t cx = top->x + IRIS_WIN_BORDER_PX;
                    int32_t cy = top->y + IRIS_WIN_BORDER_PX + IRIS_WIN_TITLEBAR_H;
                    if (g_cursor_x >= cx && g_cursor_x < cx + (int32_t)top->client_w &&
                        g_cursor_y >= cy && g_cursor_y < cy + (int32_t)top->client_h) {
                        wl_compositor_send_window_pointer(top, g_cursor_x - cx, g_cursor_y - cy, false, false);
                    }
                }
            }

            /* 2. Focused window caption button hover state (only dirties 96x30 strip when hovered button changes) */
            static int     s_prev_cap_btn = -1;
            static int32_t s_prev_cap_bx  = 0;
            static int32_t s_prev_cap_by  = 0;

            const comp_window_t* top_w = NULL;
            if (g_num_windows > 0 && !g_windows[g_num_windows - 1].is_minimized) {
                top_w = &g_windows[g_num_windows - 1];
            }

            int     cur_cap_btn = -1;
            int32_t cur_cap_bx  = 0;
            int32_t cur_cap_by  = 0;
            if (top_w && top_w->client_w >= 110u && !taskbar_has_active_flyout()) {
                int32_t tb_x      = top_w->x + IRIS_WIN_BORDER_PX;
                int32_t tb_y      = top_w->y + IRIS_WIN_BORDER_PX;
                int32_t btn_min_x = tb_x + (int32_t)top_w->client_w - 88;
                int32_t btn_max_x = tb_x + (int32_t)top_w->client_w - 58;
                int32_t btn_cls_x = tb_x + (int32_t)top_w->client_w - 28;
                cur_cap_bx        = btn_min_x - 2;
                cur_cap_by        = tb_y;
                if (g_cursor_y >= tb_y && g_cursor_y < tb_y + IRIS_WIN_TITLEBAR_H) {
                    if (g_cursor_x >= btn_min_x - 2 && g_cursor_x < btn_min_x + 28) {
                        cur_cap_btn = 0;
                    } else if (g_cursor_x >= btn_max_x - 2 && g_cursor_x < btn_max_x + 28) {
                        cur_cap_btn = 1;
                    } else if (g_cursor_x >= btn_cls_x - 2 && g_cursor_x < btn_cls_x + 28) {
                        cur_cap_btn = 2;
                    }
                }
            }

            if (cur_cap_btn != s_prev_cap_btn) {
                if (s_prev_cap_btn >= 0) {
                    dirty_rect_union(s_prev_cap_bx, s_prev_cap_by, 96u, IRIS_WIN_TITLEBAR_H);
                }
                if (cur_cap_btn >= 0 && (cur_cap_bx != s_prev_cap_bx || cur_cap_by != s_prev_cap_by || s_prev_cap_btn < 0)) {
                    dirty_rect_union(cur_cap_bx, cur_cap_by, 96u, IRIS_WIN_TITLEBAR_H);
                }
                s_prev_cap_btn = cur_cap_btn;
                s_prev_cap_bx  = cur_cap_bx;
                s_prev_cap_by  = cur_cap_by;
            }
        }
    }
}
