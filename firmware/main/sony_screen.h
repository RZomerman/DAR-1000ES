#pragma once

#include "esp_err.h"
#include "esp_http_server.h"
#include "sony_display_modes.h"

esp_err_t sony_screen_init(void);
esp_err_t sony_screen_register_http(httpd_handle_t server);
sony_display_mode_t sony_screen_display_mode(void);
esp_err_t sony_screen_set_display_mode(sony_display_mode_t mode);
/* Call from a debounced button task, not an ISR. Never starts stopped output. */
esp_err_t sony_screen_display_mode_press(bool long_press);
esp_err_t sony_screen_display_button_press(bool long_press);
/* CHECK is an explicit manual authorization; it never replaces a running scan. */
esp_err_t sony_screen_start_from_check(void);
bool sony_screen_is_running(void);
void sony_screen_stop(void);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
esp_err_t sony_screen_startup(void);
unsigned sony_screen_startup_state(void);
bool sony_screen_startup_begin(int64_t start_us);
esp_err_t sony_screen_audio_output(bool playing);
esp_err_t sony_screen_start_from_boot(void);
bool sony_screen_is_preview(void);
esp_err_t sony_screen_virtual_check(void);
esp_err_t sony_screen_virtual_display_button(bool long_press);
void sony_screen_menu_text(const char *text);
void sony_screen_menu_indicators(bool browsing, bool storing);
void sony_screen_check_text(const char *text);
#endif
