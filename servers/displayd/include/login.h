#ifndef IRIS_COMPOSITOR_LOGIN_H
#define IRIS_COMPOSITOR_LOGIN_H

#include <stdbool.h>
#include <stdint.h>
#include <pixman.h>
#include <zircon/types.h>
#include <iris/ipc.h>

#ifdef __cplusplus
extern "C" {
#endif

void login_init(zx_handle_t fs_ch, zx_handle_t sys_ctrl_ch);
void login_set_fs_channel(zx_handle_t fs_ch);
void login_show(void);
bool login_is_active(void);

const char* login_active_username(void);
const char* login_active_display_name(void);
bool        login_active_is_guest(void);

void login_render(uint32_t* dst_pixels, pixman_image_t* dst_surface,
                  uint32_t fb_w, uint32_t fb_h);
bool login_handle_click(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h);
void login_handle_key(char ch);
void login_trigger_logout(void);
zx_status_t login_spawn_session_app(const char* app_id, const char* bin_path);
zx_status_t login_list_running_apps(iris_sys_app_info_t* out, uint32_t max_count, uint32_t* out_count);
zx_status_t login_kill_app(uint64_t pid);
void login_handle_mouse_up(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h);
void login_handle_hover(int32_t mx, int32_t my, uint32_t fb_w, uint32_t fb_h);
void login_handle_special_key(uint16_t code);
void login_tick_caret(void);

#ifdef __cplusplus
}
#endif

#endif /* IRIS_COMPOSITOR_LOGIN_H */
