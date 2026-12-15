#include "sony_uart_link.h"
#ifdef CONFIG_SONY_AUDIO_PLAYER
#include "sony_audio_io.h"
#include "sony_startup_sound.h"
#endif
#include "sony_uart_protocol.h"
#include "driver/gpio.h"
#include "hal/uart_ll.h"
#include "esp_private/esp_clk.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#include "esp_timer.h"
#ifdef CONFIG_SONY_AUDIO_PLAYER
#include "esp_random.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef CONFIG_SONY_AUDIO_PLAYER
#include "freertos/semphr.h"
#include "sony_split_protocol.h"
#include "sony_audio_meter.h"
#include "audio_output.h"
#include "radio.h"
#include "settings.h"
#include "wifi.h"
#include "esp_wifi.h"
#include "cJSON.h"
#include "nvs.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#endif
#if defined(CONFIG_SONY_UART_AUDIO_NODE) || defined(CONFIG_SONY_AUDIO_PLAYER)
#include "driver/uart.h"
#include "esp_log.h"
#endif

#ifdef CONFIG_SONY_AUDIO_PLAYER
static atomic_bool audio_ready;
static uint32_t audio_boot_id;
static uint32_t audio_last_selection;
static bool audio_has_selection;
static unsigned audio_meter_mode;
static int64_t last_meter_request;
static atomic_bool presets_changed;
static portMUX_TYPE preset_link_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t preset_last_reply;
static sony_split_message_t preset_request;
static radio_preset_t preset_sent;
static uint32_t preset_sequence;
static unsigned preset_cursor = 1;
static int64_t preset_next_send;
static SemaphoreHandle_t settings_lock;
static atomic_bool settings_dirty = true;
static atomic_bool settings_confirmed;
static portMUX_TYPE settings_link_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t settings_last_hello;
static bool settings_have_controller;
static uint32_t settings_controller_nonce, settings_sequence;
static sony_split_message_t settings_request;
static int64_t settings_next_send;

void sony_uart_settings_lock(void) { xSemaphoreTake(settings_lock, portMAX_DELAY); }
void sony_uart_settings_unlock(void) { xSemaphoreGive(settings_lock); }
void sony_uart_settings_changed(void) {
  atomic_store(&settings_confirmed, false);
  atomic_store(&settings_dirty, true);
}

bool sony_uart_settings_synced(void) {
  portENTER_CRITICAL(&settings_link_lock);
  int64_t last = settings_last_hello;
  portEXIT_CRITICAL(&settings_link_lock);
  return atomic_load(&settings_confirmed) && last &&
         esp_timer_get_time() - last < 15000000;
}

void sony_uart_controller_hostname(char *out, size_t size) {
  if (!out || !size) return;
  char name[65], player[32], prefix[28], controller[32];
  settings_get_device_name(name, sizeof(name));
  settings_device_name_to_hostname(name, player, sizeof(player));
  settings_device_name_to_hostname(name, prefix, sizeof(prefix));
  snprintf(controller, sizeof(controller), "%s-CRL", prefix);
  if (!strcasecmp(controller, player)) {
    size_t len = strlen(prefix);
    if (len > 1) prefix[len - 1] = 0;
    while (strlen(prefix) > 1 && prefix[strlen(prefix) - 1] == '-')
      prefix[strlen(prefix) - 1] = 0;
    snprintf(controller, sizeof(controller), "%s-CRL", prefix);
  }
  strlcpy(out, controller, size);
}

void sony_uart_presets_changed(void) { atomic_store(&presets_changed, true); }

bool sony_uart_preset_sync_connected(void) {
  portENTER_CRITICAL(&preset_link_lock);
  int64_t last = preset_last_reply;
  portEXIT_CRITICAL(&preset_link_lock);
  return last && esp_timer_get_time() - last < 5000000;
}

void sony_uart_audio_ready(void) {
  atomic_store(&audio_ready, true);
}

static bool send_split(sony_split_message_t *message) {
  uint8_t bytes[SONY_SPLIT_FRAME_MAX];
  size_t size = sony_split_encode(message, bytes, sizeof(bytes));
  return size && uart_write_bytes(UART_NUM_1, bytes, size) == (int)size;
}

static void settings_sync_hello(const sony_split_message_t *message) {
  if (message->length) return;
  if (!settings_have_controller || settings_controller_nonce != message->sequence) {
    settings_have_controller = true;
    settings_controller_nonce = message->sequence;
    sony_uart_settings_changed();
  }
  portENTER_CRITICAL(&settings_link_lock);
  settings_last_hello = esp_timer_get_time();
  portEXIT_CRITICAL(&settings_link_lock);
}

static void settings_sync_tick(int64_t now) {
  if (!atomic_load(&audio_ready) || !settings_have_controller) return;
  portENTER_CRITICAL(&settings_link_lock);
  int64_t last = settings_last_hello;
  portEXIT_CRITICAL(&settings_link_lock);
  if (!last || now - last >= 15000000) {
    if (settings_request.type) {
      memset(&settings_request, 0, sizeof(settings_request));
      atomic_store(&settings_dirty, true);
    }
    return;
  }
  if (atomic_load(&settings_dirty) && now < settings_next_send) return;
  if (atomic_exchange(&settings_dirty, false)) {
    memset(&settings_request, 0, sizeof(settings_request));
    settings_next_send = 0;
    sony_split_settings_t settings = {0};
    sony_uart_settings_lock();
    sony_uart_controller_hostname(settings.hostname, sizeof(settings.hostname));
    esp_err_t err = settings_get_wifi_ssid(settings.ssid, sizeof(settings.ssid));
    if (err == ESP_OK && settings.ssid[0]) {
      settings.has_wifi = true;
      err = settings_get_wifi_password(settings.password, sizeof(settings.password));
    } else if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_NVS_NOT_FOUND) {
      err = ESP_OK;
      settings.ssid[0] = 0;
    }
    sony_uart_settings_unlock();
    if (err == ESP_OK) {
      settings_request.type = SONY_SPLIT_SETTINGS_SET;
      settings_request.sequence = ++settings_sequence;
      settings_request.length = sony_split_settings_encode(
          settings_request.payload, sizeof(settings_request.payload), &settings);
    }
    memset(&settings, 0, sizeof(settings));
    if (err != ESP_OK || !settings_request.length) {
      memset(&settings_request, 0, sizeof(settings_request));
      atomic_store(&settings_dirty, true);
      settings_next_send = now + 2000000;
      return;
    }
  }
  if (settings_request.type && now >= settings_next_send) {
    send_split(&settings_request);
    settings_next_send = now + 2000000;
  }
}

static void settings_sync_ack(const sony_split_message_t *message) {
  if (settings_request.type != SONY_SPLIT_SETTINGS_SET ||
      message->sequence != settings_request.sequence || message->length != 1 ||
      message->payload[0] || atomic_load(&settings_dirty)) return;
  memset(&settings_request, 0, sizeof(settings_request));
  atomic_store(&settings_confirmed, true);
}

static void preset_sync_tick(int64_t now) {
  if (!atomic_load(&audio_ready)) return;
  if (atomic_exchange(&presets_changed, false)) {
    preset_request.type = 0;
    preset_next_send = 0;
  }
  if (now < preset_next_send) return;
  if (!preset_request.type) {
    unsigned number = preset_cursor;
    bool pending = false;
    radio_preset_t preset;
    for (unsigned i = 0; i < 16; ++i) {
      unsigned candidate = (preset_cursor + i - 1) % 16 + 1;
      if (radio_preset_read(candidate, &preset, &pending) != ESP_OK) return;
      if (pending) {
        number = candidate;
        break;
      }
    }
    memset(&preset_request, 0, sizeof(preset_request));
    preset_request.sequence = ++preset_sequence;
    if (pending) {
      preset_sent = preset;
      preset_request.type = SONY_SPLIT_PRESET_SET;
      preset_request.length = sony_split_preset_encode(
          preset_request.payload, sizeof(preset_request.payload), number,
          preset.name, preset.url);
      if (!preset_request.length) {
        preset_request.type = 0;
        return;
      }
    } else {
      preset_request.type = SONY_SPLIT_PRESET_GET;
      preset_request.length = 1;
      preset_request.payload[0] = number;
    }
  }
  send_split(&preset_request);
  preset_next_send = now + 1000000;
}

static void preset_sync_receive(sony_split_message_t *message) {
  if (!preset_request.type || message->sequence != preset_request.sequence) return;
  unsigned expected = preset_request.payload[0];
  if (preset_request.type == SONY_SPLIT_PRESET_GET &&
      message->type == SONY_SPLIT_PRESET_VALUE) {
    unsigned number;
    radio_preset_t preset;
    if (!sony_split_preset_decode(message->payload, message->length, &number,
                                  preset.name, sizeof(preset.name),
                                  preset.url, sizeof(preset.url)) || number != expected) return;
    esp_err_t err = radio_preset_write(number, &preset, false);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return;
  } else if (preset_request.type == SONY_SPLIT_PRESET_SET &&
             message->type == SONY_SPLIT_PRESET_ACK &&
             message->length == 2 && message->payload[0] == expected &&
             message->payload[1] == 0) {
    esp_err_t err = radio_preset_ack(expected, &preset_sent);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return;
  } else {
    return;
  }
  portENTER_CRITICAL(&preset_link_lock);
  preset_last_reply = esp_timer_get_time();
  portEXIT_CRITICAL(&preset_link_lock);
  preset_cursor = expected % 16 + 1;
  preset_request.type = 0;
  preset_next_send = esp_timer_get_time() + 1000000;
}

static void audio_receive_selection(sony_split_message_t *message) {
  if (!atomic_load(&audio_ready) || !message->length ||
      memchr(message->payload, 0, message->length))
    return;
  char text[SONY_SPLIT_MAX_PAYLOAD + 1];
  memcpy(text, message->payload, message->length);
  text[message->length] = 0;
  cJSON *root = cJSON_Parse(text);
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  const cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
  const cJSON *standby = cJSON_GetObjectItemCaseSensitive(root, "standby");
  esp_err_t result = ESP_ERR_INVALID_ARG;
  if (cJSON_IsTrue(standby)) {
    if (!audio_has_selection || message->sequence != audio_last_selection)
      radio_audio_set_standby(true);
    audio_last_selection = message->sequence;
    audio_has_selection = true;
    result = ESP_OK;
  } else if (cJSON_IsString(name) && cJSON_IsString(url)) {
    if (audio_has_selection && message->sequence == audio_last_selection)
      result = ESP_OK;
    else {
      result = radio_select_url(name->valuestring, url->valuestring);
      if (result == ESP_OK) {
        radio_audio_set_standby(false);
        audio_meter_mode = 0;
        sony_audio_meter_mode(0);
        audio_last_selection = message->sequence;
        audio_has_selection = true;
      }
    }
  }
  cJSON_Delete(root);
  sony_split_message_t ack = {.type = SONY_SPLIT_ACK,
                              .sequence = message->sequence,
                              .length = 1};
  ack.payload[0] = result == ESP_OK ? 0 : 1;
  send_split(&ack);
}

static void audio_send_status(void) {
  radio_audio_snapshot_t state;
  radio_audio_snapshot(&state);
  cJSON *root = cJSON_CreateObject();
  if (!root) return;
  cJSON_AddStringToObject(root, "station", state.station);
  cJSON_AddStringToObject(root, "title", state.title);
  cJSON_AddStringToObject(root, "artist", state.artist);
  cJSON_AddStringToObject(root, "album", state.album);
  cJSON_AddStringToObject(root, "genre", state.genre);
  cJSON_AddStringToObject(root, "bitrate", state.bitrate);
  cJSON_AddStringToObject(root, "codec", state.codec);
  cJSON_AddStringToObject(root, "error", state.error);
  cJSON_AddStringToObject(root, "url", state.url);
  cJSON_AddNumberToObject(root, "generation", state.generation);
  cJSON_AddNumberToObject(root, "rate", state.sample_rate);
  cJSON_AddNumberToObject(root, "channels", state.channels);
  cJSON_AddBoolToObject(root, "airplay", state.airplay);
  cJSON_AddBoolToObject(root, "playing", state.playing);
  cJSON_AddBoolToObject(root, "standby", radio_audio_in_standby());
  cJSON_AddBoolToObject(root, "filter_ready", sony_audio_io_filter_ready());
  cJSON_AddBoolToObject(root, "startup_ready", sony_startup_sound_ready());
  cJSON_AddNumberToObject(root, "boot_id", audio_boot_id);
  bool wifi_connected = wifi_is_connected();
  cJSON_AddBoolToObject(root, "wifi_connected", wifi_connected);
  if (wifi_connected) {
    char ip[16] = {0};
    wifi_ap_record_t ap = {0};
    if (wifi_get_ip_str(ip, sizeof(ip)) == ESP_OK && strcmp(ip, "0.0.0.0"))
      cJSON_AddStringToObject(root, "wifi_ip", ip);
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      char ssid[33];
      memcpy(ssid, ap.ssid, 32);
      ssid[32] = 0;
      for (unsigned i = 0; ssid[i]; ++i)
        if ((unsigned char)ssid[i] < 32 || (unsigned char)ssid[i] >= 127)
          ssid[i] = '?';
      cJSON_AddStringToObject(root, "wifi_ssid", ssid);
      cJSON_AddNumberToObject(root, "wifi_rssi", ap.rssi);
    }
  }
  char *json = cJSON_PrintUnformatted(root);
  const char *optional[] = {"album", "artist", "title", "genre", "error", "codec", "bitrate"};
  for (unsigned i = 0; json && strlen(json) > SONY_SPLIT_MAX_PAYLOAD &&
                       i < sizeof(optional) / sizeof(optional[0]); ++i) {
    free(json);
    cJSON_DeleteItemFromObjectCaseSensitive(root, optional[i]);
    json = cJSON_PrintUnformatted(root);
  }
  cJSON_Delete(root);
  if (!json) return;
  size_t length = strlen(json);
  if (length <= SONY_SPLIT_MAX_PAYLOAD) {
    sony_split_message_t status = {.type = SONY_SPLIT_STATUS,
                                   .sequence = audio_last_selection,
                                   .length = (uint16_t)length};
    memcpy(status.payload, json, length);
    send_split(&status);
  }
  free(json);
}

static void audio_send_meters(void) {
  sony_audio_meter_snapshot_t meter;
  sony_audio_meter_snapshot(&meter);
  sony_split_message_t message = {.type = SONY_SPLIT_METERS,
                                  .sequence = audio_last_selection,
                                  .length = 46};
  memcpy(message.payload, meter.levels, 22);
  const uint32_t values[] = {meter.rms[0], meter.rms[1], meter.peak[0],
                             meter.peak[1], meter.held[0], meter.held[1]};
  for (unsigned i = 0; i < 6; ++i)
    for (unsigned j = 0; j < 4; ++j)
      message.payload[22 + i * 4 + j] = (uint8_t)(values[i] >> (j * 8));
  send_split(&message);
}
#endif

#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#endif

#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
static uart_dev_t *const link_hw = UART_LL_GET_HW(UART_NUM_1);
#endif
#ifndef CONFIG_SONY_AUDIO_PLAYER
static const unsigned map_pins[] = {6, 4, 7, 15};

static bool valid_map_pin(unsigned pin) {
  for (unsigned i = 0; i < 4; ++i)
    if (pin == map_pins[i])
      return true;
  return false;
}
#endif

#ifndef CONFIG_SONY_AUDIO_PLAYER
static bool send_message(sony_uart_message_t message) {
  uint8_t frame[SONY_UART_FRAME_SIZE];
  sony_uart_encode(&message, frame);
#if defined(CONFIG_SONY_UART_AUDIO_NODE) || defined(CONFIG_SONY_AUDIO_PLAYER)
  return uart_write_bytes(UART_NUM_1, frame, sizeof(frame)) == sizeof(frame);
#else
  if (uart_ll_get_txfifo_len(link_hw) < sizeof(frame))
    return false;
  uart_ll_write_txfifo(link_hw, frame, sizeof(frame));
  return true;
#endif
}
#endif

#ifdef CONFIG_SONY_UART_AUDIO_NODE
static void map_pin(unsigned pin) {
  for (unsigned i = 0; i < 4; ++i)
    gpio_set_level(map_pins[i], 0);
  gpio_set_level(GPIO_NUM_5, 0);
  for (unsigned i = 0; i < 6; ++i) {
    gpio_set_level(pin, 1);
    vTaskDelay(pdMS_TO_TICKS(250));
    gpio_set_level(pin, 0);
    vTaskDelay(pdMS_TO_TICKS(250));
  }
  gpio_set_level(GPIO_NUM_5, 1);
}
#elif !defined(CONFIG_SONY_AUDIO_PLAYER)
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t sent, replies, timeouts, bad_frames, last_map_pin;
static uint32_t requested_pin;
static bool mapping;
static int64_t last_reply_us;
#endif

static void link_task(void *unused) {
  (void)unused;
#ifndef CONFIG_SONY_AUDIO_PLAYER
  sony_uart_parser_t parser = {0};
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
  sony_split_parser_t split_parser = {0};
  int64_t next_status = 0;
  int64_t next_meter = 0;
  int64_t split_last_byte = 0;
#endif
#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
  uint32_t sequence = 0;
  sony_uart_message_t pending = {0};
  int64_t next_send = 0, deadline = 0;
#endif
  for (;;) {
#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
    int64_t now = esp_timer_get_time();
    if (pending.type && now >= deadline) {
      portENTER_CRITICAL(&state_lock);
      ++timeouts;
      mapping = false;
      portEXIT_CRITICAL(&state_lock);
      pending.type = 0;
    }
    if (!pending.type && now >= next_send) {
      portENTER_CRITICAL(&state_lock);
      unsigned pin = requested_pin;
      requested_pin = 0;
      mapping = pin != 0;
      portEXIT_CRITICAL(&state_lock);
      pending = (sony_uart_message_t){
          .type = pin ? SONY_UART_MAP : SONY_UART_PING,
          .sequence = ++sequence, .value = pin ? pin : 0x434f4e54};
      bool written = send_message(pending);
      portENTER_CRITICAL(&state_lock);
      if (written)
        ++sent;
      portEXIT_CRITICAL(&state_lock);
      deadline = now + (pin ? 6000000 : 1000000);
      next_send = now + 1000000;
    }
#endif
    uint8_t bytes[64];
#if defined(CONFIG_SONY_UART_AUDIO_NODE) || defined(CONFIG_SONY_AUDIO_PLAYER)
    int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(20));
#else
    unsigned count = uart_ll_get_rxfifo_len(link_hw);
    if (count > sizeof(bytes))
      count = sizeof(bytes);
    uart_ll_read_rxfifo(link_hw, bytes, count);
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
    int64_t received_at = esp_timer_get_time();
    if (split_parser.used && split_last_byte && received_at - split_last_byte > 500000) {
      split_parser.used = 0;
      ++split_parser.bad_frames;
    }
    if (count > 0) split_last_byte = received_at;
#endif
    for (int i = 0; i < count; ++i) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
      sony_split_message_t split;
      if (sony_split_feed(&split_parser, bytes[i], &split)) {
        if (split.type == SONY_SPLIT_SETTINGS_HELLO) {
          settings_sync_hello(&split);
        } else if (split.type == SONY_SPLIT_SETTINGS_ACK) {
          settings_sync_ack(&split);
        } else if (split.type == SONY_SPLIT_PRESET_VALUE || split.type == SONY_SPLIT_PRESET_ACK) {
          preset_sync_receive(&split);
        } else if (split.type == SONY_SPLIT_SELECT) {
          audio_receive_selection(&split);
        } else if (split.type == SONY_SPLIT_ANALOG_SET && split.length == 5 &&
                   split.payload[0] <= 1 && atomic_load(&audio_ready) &&
                   ((uint32_t)split.payload[1] | (uint32_t)split.payload[2] << 8 |
                    (uint32_t)split.payload[3] << 16 | (uint32_t)split.payload[4] << 24)
                       == audio_boot_id) {
          audio_output_set_analog_enabled(split.payload[0] != 0);
          sony_split_message_t reply = {.type = SONY_SPLIT_ANALOG_ACK,
                                        .sequence = split.sequence, .length = 5};
          reply.payload[0] = audio_output_get_analog_enabled();
          memcpy(reply.payload + 1, split.payload + 1, 4);
          send_split(&reply);
        } else if (split.type == SONY_SPLIT_STARTUP_PREPARE && !split.length &&
                   !radio_audio_in_standby()) {
          sony_startup_sound_prepare(split.sequence, received_at);
          if (sony_startup_sound_ready()) {
            sony_split_message_t reply = {.type = SONY_SPLIT_STARTUP_READY,
                                          .sequence = split.sequence};
            send_split(&reply);
          }
        } else if (split.type == SONY_SPLIT_STARTUP_START && split.length == 2 &&
                   !radio_audio_in_standby()) {
          unsigned lead_ms = split.payload[0] | (unsigned)split.payload[1] << 8;
          if (lead_ms <= 1000 &&
              sony_startup_sound_start(split.sequence,
                                       received_at + (int64_t)lead_ms * 1000)) {
            sony_split_message_t reply = {.type = SONY_SPLIT_STARTUP_STARTED,
                                          .sequence = split.sequence};
            send_split(&reply);
          }
        } else if (split.type == SONY_SPLIT_STARTUP_CANCEL && !split.length) {
          sony_startup_sound_cancel(split.sequence);
        } else if (split.type == SONY_SPLIT_METER_MODE && audio_has_selection &&
                   split.sequence == audio_last_selection && split.length == 1 &&
                   split.payload[0] <= 2 && atomic_load(&audio_ready)) {
          audio_meter_mode = split.payload[0];
          last_meter_request = esp_timer_get_time();
          sony_audio_meter_mode(audio_meter_mode);
        }
      }
#else
      sony_uart_message_t message;
      if (!sony_uart_feed(&parser, bytes[i], &message))
        continue;
#ifdef CONFIG_SONY_UART_AUDIO_NODE
      if (message.type == SONY_UART_PING && message.value == 0x434f4e54) {
        message.type = SONY_UART_PONG;
        message.value = 0x41554449;
        send_message(message);
      } else if (message.type == SONY_UART_MAP && valid_map_pin(message.value)) {
        map_pin(message.value);
        message.type = SONY_UART_ACK;
        send_message(message);
      }
#else
      if (pending.type && message.sequence == pending.sequence &&
          ((pending.type == SONY_UART_PING && message.type == SONY_UART_PONG &&
            message.value == 0x41554449) ||
           (pending.type == SONY_UART_MAP && message.type == SONY_UART_ACK &&
            message.value == pending.value))) {
        portENTER_CRITICAL(&state_lock);
        ++replies;
        last_reply_us = esp_timer_get_time();
        if (pending.type == SONY_UART_MAP)
          last_map_pin = pending.value;
        mapping = false;
        portEXIT_CRITICAL(&state_lock);
        pending.type = 0;
      }
#endif
#endif
    }
#ifdef CONFIG_SONY_AUDIO_PLAYER
    int64_t now = esp_timer_get_time();
    settings_sync_tick(now);
    preset_sync_tick(now);
    if (atomic_load(&audio_ready) && now >= next_status) {
      audio_send_status();
      next_status = now + 1000000;
    }
    if (audio_meter_mode && now - last_meter_request > 3000000) {
      audio_meter_mode = 0;
      sony_audio_meter_mode(0);
    }
    if (audio_meter_mode && now >= next_meter) {
      audio_send_meters();
      next_meter = now + 100000;
    }
#endif
#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
    portENTER_CRITICAL(&state_lock);
    bad_frames = parser.bad_frames;
    portEXIT_CRITICAL(&state_lock);
#endif
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

esp_err_t sony_uart_link_init(void) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
  audio_boot_id = esp_random();
  if (!audio_boot_id) audio_boot_id = 1;
  preset_sequence = esp_random();
  settings_sequence = esp_random();
  settings_lock = xSemaphoreCreateMutex();
  if (!settings_lock) return ESP_ERR_NO_MEM;
  esp_err_t err = sony_audio_io_init();
  if (err != ESP_OK) return err;
  uart_config_t config = {
      .baud_rate = 115200, .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_XTAL};
  err = uart_param_config(UART_NUM_1, &config);
  if (err == ESP_OK)
    err = uart_set_pin(UART_NUM_1, 43, 44, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  if (err == ESP_OK)
    err = uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0);
  if (err != ESP_OK) return err;
#elif defined(CONFIG_SONY_UART_AUDIO_NODE)
  ESP_LOGI("sony_audio_bench", "Disabling chip4 outputs");
  esp_err_t err = gpio_set_level(GPIO_NUM_5, 1);
  if (err != ESP_OK)
    return err;
  gpio_config_t oe = {.pin_bit_mask = 1ULL << 5, .mode = GPIO_MODE_OUTPUT};
  err = gpio_config(&oe);
  if (err != ESP_OK)
    return err;
  err = gpio_set_level(GPIO_NUM_5, 1);
  if (err != ESP_OK)
    return err;
  gpio_config_t signals = {.mode = GPIO_MODE_OUTPUT};
  for (unsigned i = 0; i < 4; ++i) {
    signals.pin_bit_mask |= 1ULL << map_pins[i];
    err = gpio_set_level(map_pins[i], 0);
    if (err != ESP_OK)
      return err;
  }
  err = gpio_config(&signals);
  if (err != ESP_OK)
    return err;
  for (unsigned i = 0; i < 4; ++i) {
    err = gpio_set_level(map_pins[i], 0);
    if (err != ESP_OK)
      return err;
  }
  ESP_LOGI("sony_audio_bench", "Chip4 initialized; configuring UART1");
  uart_config_t config = {
      .baud_rate = 115200, .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_XTAL};
  err = uart_param_config(UART_NUM_1, &config);
  if (err == ESP_OK)
    err = uart_set_pin(UART_NUM_1, 43, 44, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  if (err == ESP_OK)
    err = uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0);
  if (err != ESP_OK)
    return err;
#else
  esp_err_t err;
  // This finite bench protocol sends 14-byte frames at most once per second.
  // Poll UART1's FIFO instead of pulling in the full buffered UART driver.
  PERIPH_RCC_ATOMIC() {
    uart_ll_enable_bus_clock(UART_NUM_1, true);
    uart_ll_reset_register(UART_NUM_1);
  }
  uart_ll_disable_intr_mask(link_hw, UINT32_MAX);
  uart_ll_set_sclk(link_hw, UART_SCLK_XTAL);
  if (!uart_ll_set_baudrate(link_hw, 115200, esp_clk_xtal_freq()))
    return ESP_ERR_INVALID_ARG;
  uart_ll_set_data_bit_num(link_hw, UART_DATA_8_BITS);
  uart_ll_set_mode(link_hw, UART_MODE_UART);
  uart_ll_set_tx_idle_num(link_hw, 0);
  uart_ll_set_parity(link_hw, UART_PARITY_DISABLE);
  uart_ll_set_stop_bits(link_hw, UART_STOP_BITS_1);
  uart_ll_set_hw_flow_ctrl(link_hw, UART_HW_FLOWCTRL_DISABLE, 100);
  uart_ll_rxfifo_rst(link_hw);
  uart_ll_txfifo_rst(link_hw);
  gpio_set_level(GPIO_NUM_43, 1);
  gpio_config_t tx = {.pin_bit_mask = 1ULL << 43, .mode = GPIO_MODE_OUTPUT};
  err = gpio_config(&tx);
  gpio_config_t rx = {.pin_bit_mask = 1ULL << 44, .mode = GPIO_MODE_INPUT,
                      .pull_up_en = GPIO_PULLUP_ENABLE};
  if (err == ESP_OK)
    err = gpio_config(&rx);
  if (err != ESP_OK)
    return err;
  esp_rom_gpio_connect_out_signal(43, U1TXD_OUT_IDX, false, false);
  esp_rom_gpio_connect_in_signal(44, U1RXD_IN_IDX, false);
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
  const unsigned task_stack = 16384;
#else
  const unsigned task_stack = 4096;
#endif
  return xTaskCreatePinnedToCore(link_task, "sony_uart", task_stack, NULL, 2, NULL, 0)
      == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

#if !defined(CONFIG_SONY_UART_AUDIO_NODE) && !defined(CONFIG_SONY_AUDIO_PLAYER)
static esp_err_t status_handler(httpd_req_t *req) {
  portENTER_CRITICAL(&state_lock);
  uint32_t tx = sent, rx = replies, lost = timeouts, bad = bad_frames;
  uint32_t pin = last_map_pin;
  bool busy = mapping || requested_pin;
  int64_t age = last_reply_us ? esp_timer_get_time() - last_reply_us : -1;
  portEXIT_CRITICAL(&state_lock);
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
  cJSON_AddBoolToObject(root, "connected", age >= 0 && age < 3000000);
  cJSON_AddNumberToObject(root, "sent", tx);
  cJSON_AddNumberToObject(root, "replies", rx);
  cJSON_AddNumberToObject(root, "timeouts", lost);
  cJSON_AddNumberToObject(root, "bad_frames", bad);
  cJSON_AddNumberToObject(root, "last_reply_age_ms", age < 0 ? -1 : age / 1000);
  cJSON_AddBoolToObject(root, "mapping", busy);
  cJSON_AddNumberToObject(root, "last_map_pin", pin);
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_sendstr(req, json);
  free(json);
  return err;
}

static esp_err_t mapping_handler(httpd_req_t *req) {
  char body[128];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid size");
  size_t used = 0;
  while (used < req->content_len) {
    int count = httpd_req_recv(req, body + used, req->content_len - used);
    if (count <= 0)
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete body");
    used += count;
  }
  body[used] = 0;
  cJSON *root = cJSON_Parse(body);
  cJSON *pin = cJSON_GetObjectItemCaseSensitive(root, "map_pin");
  cJSON *confirmed = cJSON_GetObjectItemCaseSensitive(root, "bench_confirmed");
  bool valid = cJSON_IsTrue(confirmed) && cJSON_IsNumber(pin) &&
      pin->valuedouble == pin->valueint && pin->valueint >= 0 &&
      valid_map_pin((unsigned)pin->valueint);
  unsigned value = valid ? (unsigned)pin->valueint : 0;
  cJSON_Delete(root);
  if (!valid)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
        "Confirm Sony audio wires disconnected and choose GPIO4/6/7/15");
  portENTER_CRITICAL(&state_lock);
  bool busy = mapping || requested_pin;
  if (!busy)
    requested_pin = value;
  portEXIT_CRITICAL(&state_lock);
  if (busy) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, "Mapping busy");
  }
  return status_handler(req);
}

esp_err_t sony_uart_link_register_http(httpd_handle_t server) {
  httpd_uri_t status = {.uri = "/api/audio-link", .method = HTTP_GET,
                        .handler = status_handler};
  httpd_uri_t mapping_uri = {.uri = "/api/audio-link", .method = HTTP_POST,
                             .handler = mapping_handler};
  esp_err_t err = httpd_register_uri_handler(server, &status);
  return err == ESP_OK ? httpd_register_uri_handler(server, &mapping_uri) : err;
}
#endif
