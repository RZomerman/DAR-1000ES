#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

esp_err_t sony_uart_link_init(void);

#ifdef CONFIG_SONY_AUDIO_PLAYER
void sony_uart_audio_ready(void);
void sony_uart_presets_changed(void);
bool sony_uart_preset_sync_connected(void);
void sony_uart_settings_lock(void);
void sony_uart_settings_unlock(void);
void sony_uart_settings_changed(void);
bool sony_uart_settings_synced(void);
void sony_uart_controller_hostname(char *out, size_t size);
#endif

#ifdef CONFIG_SONY_SPLIT_CONTROLLER
typedef struct {
  bool connected, wifi_connected, wifi_info_available, rssi_available;
  char ip[16], ssid[33];
  int rssi;
} sony_audio_network_t;
bool sony_uart_audio_network(sony_audio_network_t *network);
void sony_uart_settings_ready(void);
esp_err_t sony_uart_select(const char *name, const char *url);
bool sony_uart_selection_is_current(uint32_t sequence);
esp_err_t sony_uart_set_standby(bool enabled);
bool sony_uart_standby_requested(void);
void sony_uart_toggle_analog(void);
#endif

#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
#include "esp_http_server.h"
esp_err_t sony_uart_link_register_http(httpd_handle_t server);
#endif
