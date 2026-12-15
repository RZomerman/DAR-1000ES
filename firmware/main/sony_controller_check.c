#include "sony_controller_check.h"
#include "sony_screen.h"
#include "sony_uart_link.h"
#include "wifi.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static QueueHandle_t commands;

static int64_t check_message(unsigned stage, const sony_audio_network_t *audio,
                             const char *controller_ip, char text[64]) {
  switch (stage) {
  case 0:
    snprintf(text, 64, "UART %s", audio->connected ? "CONNECTED" : "OFFLINE");
    break;
  case 1:
    snprintf(text, 64, "CTRL %s",
             controller_ip[0] && strcmp(controller_ip, "0.0.0.0") ? controller_ip : "NO IP");
    break;
  case 2:
    snprintf(text, 64, "AUDIO %s",
             audio->connected && audio->ip[0] ? audio->ip : "IP UNKNOWN");
    break;
  case 3:
    snprintf(text, 64, "WIFI %s",
             !audio->connected || !audio->wifi_info_available ? "UNKNOWN" :
             !audio->wifi_connected ? "DISCONNECTED" :
             audio->ssid[0] ? audio->ssid : "NAME UNKNOWN");
    break;
  default:
    if (audio->connected && audio->wifi_connected && audio->rssi_available)
      snprintf(text, 64, "SIGNAL %d dBm", audio->rssi);
    else
      snprintf(text, 64, "SIGNAL UNKNOWN");
    break;
  }
  return stage == 3 ? 7000000 : 2500000;
}

static void check_task(void *unused) {
  (void)unused;
  sony_audio_network_t audio = {0};
  char controller_ip[16] = {0};
  char text[64];
  unsigned stage = 6, command;
  int64_t next = 0;
  for (;;) {
    if (xQueueReceive(commands, &command, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (!command) {
        stage = 6;
        sony_screen_check_text(NULL);
        continue;
      }
      sony_uart_audio_network(&audio);
      controller_ip[0] = 0;
      if (wifi_is_connected() &&
          wifi_get_ip_str(controller_ip, sizeof(controller_ip)) != ESP_OK)
        controller_ip[0] = 0;
      if (!wifi_is_connected()) {
        wifi_mode_t mode;
        esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        esp_netif_ip_info_t info;
        if (ap && esp_wifi_get_mode(&mode) == ESP_OK &&
            (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) &&
            esp_netif_get_ip_info(ap, &info) == ESP_OK)
          snprintf(controller_ip, sizeof(controller_ip), IPSTR, IP2STR(&info.ip));
      }
      stage = 0;
      next = 0;
    }
    if (stage >= 6 || esp_timer_get_time() < next)
      continue;
    if (stage == 5) {
      sony_screen_check_text(NULL);
      stage = 6;
      continue;
    }
    int64_t duration = check_message(stage, &audio, controller_ip, text);
    sony_screen_check_text(text);
    next = esp_timer_get_time() + duration;
    ++stage;
  }
}

esp_err_t sony_controller_check_init(void) {
  commands = xQueueCreate(1, sizeof(unsigned));
  if (!commands) return ESP_ERR_NO_MEM;
  return xTaskCreate(check_task, "panel_check", 4096, NULL, 2, NULL) == pdPASS
             ? ESP_OK : ESP_ERR_NO_MEM;
}

void sony_controller_check_start(void) {
  unsigned command = 1;
  if (commands) xQueueOverwrite(commands, &command);
}

void sony_controller_check_cancel(void) {
  unsigned command = 0;
  if (commands) xQueueOverwrite(commands, &command);
}
