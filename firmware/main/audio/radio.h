#pragma once

#include "esp_err.h"
#include "esp_http_server.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

esp_err_t radio_init(void);
bool radio_airplay_active(void);
uint32_t radio_generation(void);
size_t radio_read(int16_t *pcm, size_t frames, uint32_t *rate);
esp_err_t radio_register_http(httpd_handle_t server);
/* Selects a configured physical preset, numbered 1-16. */
esp_err_t radio_select_preset(unsigned number);

#if defined(CONFIG_SONY_AUDIO_PLAYER) || defined(CONFIG_SONY_SPLIT_CONTROLLER)
typedef struct {
  char name[64];
  char url[512];
} radio_preset_t;

esp_err_t radio_preset_read(unsigned number, radio_preset_t *preset, bool *pending);
esp_err_t radio_preset_write(unsigned number, const radio_preset_t *preset, bool local);
#ifdef CONFIG_SONY_AUDIO_PLAYER
esp_err_t radio_preset_ack(unsigned number, const radio_preset_t *sent);
#endif

typedef struct {
  char station[64];
  char title[160];
  char artist[64];
  char album[64];
  char genre[48];
  char bitrate[16];
  char codec[32];
  char error[96];
  char url[512];
  uint32_t generation;
  uint32_t sample_rate;
  unsigned channels;
  bool airplay;
  bool playing;
} radio_audio_snapshot_t;

#ifdef CONFIG_SONY_AUDIO_PLAYER
typedef enum {
  RADIO_SOURCE_RADIO, RADIO_SOURCE_AIRPLAY
} radio_source_t;
radio_source_t radio_source(void);
void radio_source_take(radio_source_t source);
void radio_source_release(radio_source_t source);
esp_err_t radio_select_url(const char *name, const char *url);
void radio_audio_snapshot(radio_audio_snapshot_t *snapshot);
void radio_audio_set_standby(bool enabled);
bool radio_audio_in_standby(void);
bool radio_airplay_artwork(const uint8_t *data, size_t length, bool png);
#endif
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
esp_err_t radio_controller_select(const char *name, const char *url);
bool radio_controller_current(radio_preset_t *preset);
bool radio_remote_status(const radio_audio_snapshot_t *snapshot, uint32_t sequence);
void radio_remote_meters(const uint8_t levels[22], const uint32_t values[6],
                         uint32_t sequence);
void radio_remote_disconnected(void);
#endif
#endif
