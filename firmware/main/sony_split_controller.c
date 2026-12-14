#include "sony_uart_link.h"
#include "sony_split_protocol.h"
#include "radio.h"
#include "sony_screen.h"
#include "sony_vfd.h"
#include "settings.h"
#include "cJSON.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static char wanted_name[64], wanted_url[512];
static uint32_t wanted_sequence, sent_count, received_count, bad_frames;
static bool acknowledged;
static bool wanted_standby;
static int64_t last_status;
static char last_status_payload[SONY_SPLIT_MAX_PAYLOAD + 1];
static uint32_t last_status_sequence;
static bool last_status_playing, last_status_can_start;
static sony_audio_network_t last_network;
static atomic_bool settings_ready;
static bool settings_reboot_needed;
static uint32_t settings_nonce;
enum startup_phase { STARTUP_IDLE, STARTUP_WAIT, STARTUP_ARMED,
                     STARTUP_RUNNING, STARTUP_DONE };
static enum startup_phase startup_phase;
static uint32_t startup_token;
static bool startup_ready, startup_started;
static int64_t startup_deadline, startup_at, startup_next_send;

void sony_uart_settings_ready(void) { atomic_store(&settings_ready, true); }

esp_err_t sony_uart_select(const char *name, const char *url) {
  if (!name || !url || !*name || !*url || strlen(name) >= sizeof(wanted_name) ||
      strlen(url) >= sizeof(wanted_url))
    return ESP_ERR_INVALID_ARG;
  portENTER_CRITICAL(&lock);
  memcpy(wanted_name, name, strlen(name) + 1);
  memcpy(wanted_url, url, strlen(url) + 1);
  wanted_standby = false;
  if (!++wanted_sequence) ++wanted_sequence;
  acknowledged = false;
  portEXIT_CRITICAL(&lock);
  return ESP_OK;
}

esp_err_t sony_uart_set_standby(bool enabled) {
  radio_preset_t current;
  bool have_current = enabled && radio_controller_current(&current);
  portENTER_CRITICAL(&lock);
  if (have_current) {
    strlcpy(wanted_name, current.name, sizeof(wanted_name));
    strlcpy(wanted_url, current.url, sizeof(wanted_url));
  }
  if (!wanted_name[0] || !wanted_url[0]) {
    portEXIT_CRITICAL(&lock);
    return ESP_ERR_INVALID_STATE;
  }
  wanted_standby = enabled;
  if (!++wanted_sequence) ++wanted_sequence;
  acknowledged = false;
  portEXIT_CRITICAL(&lock);
  return ESP_OK;
}

bool sony_uart_standby_requested(void) {
  portENTER_CRITICAL(&lock);
  bool result = wanted_standby;
  portEXIT_CRITICAL(&lock);
  return result;
}

bool sony_uart_selection_is_current(uint32_t sequence) {
  portENTER_CRITICAL(&lock);
  bool current = sequence == wanted_sequence;
  portEXIT_CRITICAL(&lock);
  return current;
}

bool sony_uart_audio_network(sony_audio_network_t *network) {
  if (!network) return false;
  portENTER_CRITICAL(&lock);
  bool connected = last_status && esp_timer_get_time() - last_status < 3000000 &&
                   last_status_sequence == wanted_sequence;
  *network = connected ? last_network : (sony_audio_network_t){0};
  network->connected = connected;
  portEXIT_CRITICAL(&lock);
  return connected;
}

static bool send_selection(void) {
  char name[sizeof(wanted_name)], url[sizeof(wanted_url)];
  uint32_t sequence;
  bool done, standby;
  portENTER_CRITICAL(&lock);
  memcpy(name, wanted_name, sizeof(name));
  memcpy(url, wanted_url, sizeof(url));
  sequence = wanted_sequence;
  done = acknowledged;
  standby = wanted_standby;
  portEXIT_CRITICAL(&lock);
  if (!*name || done) return false;
  cJSON *root = cJSON_CreateObject();
  if (!root) return false;
  if (standby) {
    cJSON_AddBoolToObject(root, "standby", true);
  } else {
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddStringToObject(root, "url", url);
  }
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json) return false;
  size_t length = strlen(json);
  bool ok = false;
  if (length <= SONY_SPLIT_MAX_PAYLOAD) {
    sony_split_message_t message = {.type = SONY_SPLIT_SELECT,
                                    .sequence = sequence,
                                    .length = (uint16_t)length};
    uint8_t bytes[SONY_SPLIT_FRAME_MAX];
    memcpy(message.payload, json, length);
    size_t size = sony_split_encode(&message, bytes, sizeof(bytes));
    ok = size && uart_write_bytes(UART_NUM_1, bytes, size) == (int)size;
  }
  free(json);
  return ok;
}

static void receive_preset(sony_split_message_t *message) {
  if (message->type == SONY_SPLIT_PRESET_GET && message->length == 1) {
    radio_preset_t preset;
    unsigned number = message->payload[0];
    if (radio_preset_read(number, &preset, NULL) != ESP_OK) return;
    sony_split_message_t response = {.type = SONY_SPLIT_PRESET_VALUE,
                                     .sequence = message->sequence};
    response.length = sony_split_preset_encode(response.payload, sizeof(response.payload),
                                              number, preset.name, preset.url);
    uint8_t bytes[SONY_SPLIT_FRAME_MAX];
    size_t size = sony_split_encode(&response, bytes, sizeof(bytes));
    if (response.length && size) uart_write_bytes(UART_NUM_1, bytes, size);
  } else if (message->type == SONY_SPLIT_PRESET_SET) {
    radio_preset_t preset;
    unsigned number;
    if (!sony_split_preset_decode(message->payload, message->length, &number,
                                  preset.name, sizeof(preset.name),
                                  preset.url, sizeof(preset.url))) return;
    esp_err_t err = radio_preset_write(number, &preset, false);
    sony_split_message_t response = {.type = SONY_SPLIT_PRESET_ACK,
                                     .sequence = message->sequence, .length = 2};
    response.payload[0] = number;
    response.payload[1] = err == ESP_OK ? 0 : 1;
    uint8_t bytes[SONY_SPLIT_FRAME_MAX];
    size_t size = sony_split_encode(&response, bytes, sizeof(bytes));
    if (size) uart_write_bytes(UART_NUM_1, bytes, size);
  }
}

static void receive_settings(sony_split_message_t *message) {
  if (!atomic_load(&settings_ready)) return;
  sony_split_settings_t incoming;
  if (!sony_split_settings_decode(message->payload, message->length, &incoming)) return;
  char name[65], ssid[33] = {0}, password[65] = {0};
  settings_get_device_name(name, sizeof(name));
  esp_err_t err = ESP_OK;
  if (incoming.has_wifi) {
    bool same = settings_get_wifi_ssid(ssid, sizeof(ssid)) == ESP_OK &&
                settings_get_wifi_password(password, sizeof(password)) == ESP_OK &&
                !strcmp(ssid, incoming.ssid) && !strcmp(password, incoming.password);
    if (!same) {
      settings_reboot_needed = true;
      err = settings_set_wifi_credentials(incoming.ssid, incoming.password);
    }
  }
  if (err == ESP_OK && strcmp(name, incoming.hostname)) {
    settings_reboot_needed = true;
    err = settings_set_device_name(incoming.hostname);
  }
  memset(password, 0, sizeof(password));
  memset(&incoming, 0, sizeof(incoming));
  sony_split_message_t response = {.type = SONY_SPLIT_SETTINGS_ACK,
                                   .sequence = message->sequence, .length = 1};
  response.payload[0] = err == ESP_OK ? 0 : 1;
  uint8_t bytes[SONY_SPLIT_FRAME_MAX];
  size_t size = sony_split_encode(&response, bytes, sizeof(bytes));
  if (size) uart_write_bytes(UART_NUM_1, bytes, size);
  if (err == ESP_OK && settings_reboot_needed) {
    uart_wait_tx_done(UART_NUM_1, pdMS_TO_TICKS(1000));
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
  }
}

static void receive(sony_split_message_t *message) {
  if (!message->length && message->sequence == startup_token) {
    if (message->type == SONY_SPLIT_STARTUP_READY && startup_phase == STARTUP_WAIT)
      startup_ready = true;
    else if (message->type == SONY_SPLIT_STARTUP_STARTED && startup_phase == STARTUP_ARMED)
      startup_started = true;
  }
  if (message->type == SONY_SPLIT_SETTINGS_SET) {
    receive_settings(message);
    return;
  }
  if (message->type == SONY_SPLIT_PRESET_GET || message->type == SONY_SPLIT_PRESET_SET) {
    receive_preset(message);
    return;
  }
  portENTER_CRITICAL(&lock);
  uint32_t expected = wanted_sequence;
  if (message->type == SONY_SPLIT_ACK && message->sequence == expected &&
      message->length == 1 && message->payload[0] == 0)
    acknowledged = true;
  if (message->type == SONY_SPLIT_STATUS && message->sequence != expected)
    acknowledged = false;
  portEXIT_CRITICAL(&lock);
  if (message->type == SONY_SPLIT_METERS && message->sequence == expected &&
      message->length == 46) {
    uint8_t levels[22];
    memcpy(levels, message->payload, sizeof(levels));
    for (unsigned i = 0; i < 22; ++i)
      if (levels[i] > 7) return;
    uint32_t values[6] = {0};
    for (unsigned i = 0; i < 6; ++i) {
      for (unsigned j = 0; j < 4; ++j)
        values[i] |= (uint32_t)message->payload[22 + i * 4 + j] << (j * 8);
      if (values[i] > 32768) return;
    }
    radio_remote_meters(levels, values, message->sequence);
    return;
  }
  if (message->type != SONY_SPLIT_STATUS || message->sequence != expected ||
      !message->length || memchr(message->payload, 0, message->length))
    return;
  char text[SONY_SPLIT_MAX_PAYLOAD + 1];
  memcpy(text, message->payload, message->length);
  text[message->length] = 0;
  cJSON *root = cJSON_Parse(text);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return;
  }
  radio_audio_snapshot_t state = {0};
#define COPY_FIELD(field, key) do { \
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key); \
    if (cJSON_IsString(item)) strlcpy(state.field, item->valuestring, sizeof(state.field)); \
  } while (0)
  COPY_FIELD(station, "station");
  COPY_FIELD(title, "title");
  COPY_FIELD(artist, "artist");
  COPY_FIELD(album, "album");
  COPY_FIELD(genre, "genre");
  COPY_FIELD(bitrate, "bitrate");
  COPY_FIELD(codec, "codec");
  COPY_FIELD(error, "error");
  COPY_FIELD(url, "url");
#undef COPY_FIELD
  const cJSON *rate = cJSON_GetObjectItemCaseSensitive(root, "rate");
  const cJSON *channels = cJSON_GetObjectItemCaseSensitive(root, "channels");
  if (cJSON_IsNumber(rate) && rate->valuedouble >= 0 && rate->valuedouble <= 192000)
    state.sample_rate = (uint32_t)rate->valuedouble;
  if (cJSON_IsNumber(channels) && channels->valueint >= 0 && channels->valueint <= 2)
    state.channels = channels->valueint;
  state.airplay = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "airplay"));
  const cJSON *playing = cJSON_GetObjectItemCaseSensitive(root, "playing");
  const cJSON *standby = cJSON_GetObjectItemCaseSensitive(root, "standby");
  state.playing = cJSON_IsTrue(playing);
  bool can_start = cJSON_IsFalse(standby);
  bool output_playing = cJSON_IsTrue(playing) && can_start;
  sony_audio_network_t network = {0};
  const cJSON *wifi = cJSON_GetObjectItemCaseSensitive(root, "wifi_connected");
  const cJSON *ip = cJSON_GetObjectItemCaseSensitive(root, "wifi_ip");
  const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(root, "wifi_ssid");
  const cJSON *rssi = cJSON_GetObjectItemCaseSensitive(root, "wifi_rssi");
  network.wifi_info_available = cJSON_IsBool(wifi);
  network.wifi_connected = cJSON_IsTrue(wifi);
  if (network.wifi_connected && cJSON_IsString(ip))
    strlcpy(network.ip, ip->valuestring, sizeof(network.ip));
  if (network.wifi_connected && cJSON_IsString(ssid))
    strlcpy(network.ssid, ssid->valuestring, sizeof(network.ssid));
  if (network.wifi_connected && cJSON_IsNumber(rssi) &&
      rssi->valuedouble >= -127 && rssi->valuedouble <= 0) {
    network.rssi_available = true;
    network.rssi = rssi->valueint;
  }
  cJSON_Delete(root);
  if (!radio_remote_status(&state, message->sequence)) return;
  portENTER_CRITICAL(&lock);
  last_status = esp_timer_get_time();
  memcpy(last_status_payload, text, message->length + 1);
  last_status_sequence = message->sequence;
  last_status_playing = output_playing;
  last_status_can_start = can_start;
  last_network = network;
  ++received_count;
  portEXIT_CRITICAL(&lock);
}

static bool audio_output_requested(int64_t now) {
  portENTER_CRITICAL(&lock);
  bool playing = last_status && now >= last_status &&
                 now - last_status < 3000000 &&
                 last_status_sequence == wanted_sequence &&
                 !wanted_standby && last_status_playing;
  portEXIT_CRITICAL(&lock);
  return playing;
}

static bool audio_status_fresh(int64_t now) {
  portENTER_CRITICAL(&lock);
  bool fresh = last_status && now >= last_status &&
               now - last_status < 3000000 &&
               last_status_sequence == wanted_sequence && !wanted_standby &&
               last_status_can_start;
  portEXIT_CRITICAL(&lock);
  return fresh;
}

static void startup_send(uint8_t type, unsigned lead_ms) {
  sony_split_message_t message = {.type = type, .sequence = startup_token};
  if (type == SONY_SPLIT_STARTUP_START) {
    message.length = 2;
    message.payload[0] = lead_ms;
    message.payload[1] = lead_ms >> 8;
  }
  uint8_t bytes[SONY_SPLIT_HEADER_SIZE + 4];
  size_t size = sony_split_encode(&message, bytes, sizeof(bytes));
  if (size)
    uart_write_bytes(UART_NUM_1, bytes, size);
}

static void startup_tick(int64_t now, int64_t boot_deadline) {
  unsigned screen = sony_screen_startup_state();
  if (startup_phase == STARTUP_DONE && screen == 1) {
    (void)sony_screen_startup_begin(now);
    return;
  }
  if (startup_phase == STARTUP_IDLE) {
    if (screen == 1) {
      startup_token = esp_random();
      if (!startup_token) startup_token = 1;
      startup_deadline = now + 10000000;
      startup_next_send = 0;
      startup_phase = STARTUP_WAIT;
    } else if (now >= boot_deadline) {
      startup_phase = STARTUP_DONE;
    }
  }
  if ((startup_phase == STARTUP_WAIT || startup_phase == STARTUP_ARMED) &&
      screen != 1) {
    startup_send(SONY_SPLIT_STARTUP_CANCEL, 0);
    startup_phase = STARTUP_DONE;
  }
  if (startup_phase == STARTUP_WAIT) {
    if (now >= startup_deadline) {
      startup_send(SONY_SPLIT_STARTUP_CANCEL, 0);
      (void)sony_screen_startup_begin(now);
      startup_phase = STARTUP_DONE;
    } else if (startup_ready && audio_status_fresh(now) &&
               sony_screen_audio_output(true) == ESP_OK) {
      startup_at = now + 500000;
      startup_next_send = 0;
      startup_phase = STARTUP_ARMED;
    } else if (now >= startup_next_send) {
      startup_send(SONY_SPLIT_STARTUP_PREPARE, 0);
      startup_next_send = now + 250000;
    }
  }
  if (startup_phase == STARTUP_ARMED) {
    if (!audio_status_fresh(now) || now >= startup_at - 100000) {
      startup_send(SONY_SPLIT_STARTUP_CANCEL, 0);
      (void)sony_screen_startup_begin(now);
      startup_phase = STARTUP_DONE;
    } else if (startup_started) {
      if (sony_screen_startup_begin(startup_at)) {
        startup_phase = STARTUP_RUNNING;
        startup_next_send = now;
      } else {
        startup_send(SONY_SPLIT_STARTUP_CANCEL, 0);
        startup_phase = STARTUP_DONE;
      }
    } else if (now >= startup_next_send) {
      startup_send(SONY_SPLIT_STARTUP_START,
                   (unsigned)((startup_at - now) / 1000));
      startup_next_send = now + 50000;
    }
  }
  if (startup_phase == STARTUP_RUNNING) {
    if (screen == 0 || !audio_status_fresh(now)) {
      startup_send(SONY_SPLIT_STARTUP_CANCEL, 0);
      startup_phase = STARTUP_DONE;
    } else if (now >= startup_next_send) {
      startup_send(SONY_SPLIT_STARTUP_PREPARE, 0);
      startup_next_send = now + 1000000;
    }
  }
}

static void link_task(void *unused) {
  (void)unused;
  sony_split_parser_t parser = {0};
  int64_t next_send = 0;
  int64_t last_byte = 0;
  int64_t next_settings_hello = 0;
  bool disconnected = false;
  esp_err_t output_error = ESP_OK;
  int64_t boot_deadline = esp_timer_get_time() + 12000000;
  for (;;) {
    int64_t now = esp_timer_get_time();
    if (atomic_load(&settings_ready) && now >= next_settings_hello) {
      sony_split_message_t hello = {.type = SONY_SPLIT_SETTINGS_HELLO,
                                    .sequence = settings_nonce};
      uint8_t wire[SONY_SPLIT_HEADER_SIZE + 2];
      size_t size = sony_split_encode(&hello, wire, sizeof(wire));
      if (size) uart_write_bytes(UART_NUM_1, wire, size);
      next_settings_hello = now + 5000000;
    }
    if (now >= next_send) {
      if (send_selection()) {
        portENTER_CRITICAL(&lock);
        ++sent_count;
        portEXIT_CRITICAL(&lock);
      }
      sony_display_mode_t display = sony_screen_display_mode();
      unsigned meter = !sony_screen_is_running() ? 0 :
                       display == SONY_DISPLAY_EQUALIZER ? 1 :
                       (display == SONY_DISPLAY_VU_STEREO ||
                        display == SONY_DISPLAY_VU_CENTER) ? 2 : 0;
      portENTER_CRITICAL(&lock);
      uint32_t sequence = wanted_sequence;
      portEXIT_CRITICAL(&lock);
      sony_split_message_t request = {.type = SONY_SPLIT_METER_MODE,
                                      .sequence = sequence, .length = 1};
      request.payload[0] = meter;
      uint8_t wire[SONY_SPLIT_FRAME_MAX];
      size_t size = sony_split_encode(&request, wire, sizeof(wire));
      if (size) uart_write_bytes(UART_NUM_1, wire, size);
      next_send = now + 1000000;
    }
    uint8_t bytes[128];
    int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(20));
    int64_t received_at = esp_timer_get_time();
    if (parser.used && last_byte && received_at - last_byte > 500000) {
      parser.used = 0;
      ++parser.bad_frames;
    }
    if (count > 0) last_byte = received_at;
    for (int i = 0; i < count; ++i) {
      sony_split_message_t message;
      if (sony_split_feed(&parser, bytes[i], &message))
        receive(&message);
    }
    portENTER_CRITICAL(&lock);
    int64_t seen = last_status;
    bad_frames = parser.bad_frames;
    portEXIT_CRITICAL(&lock);
    now = esp_timer_get_time();
    startup_tick(now, boot_deadline);
    bool output = startup_phase == STARTUP_DONE ? audio_output_requested(now)
                  : (startup_phase == STARTUP_ARMED ||
                     startup_phase == STARTUP_RUNNING) && audio_status_fresh(now);
    esp_err_t next_output_error = sony_screen_audio_output(output);
    if (next_output_error != output_error) {
      if (next_output_error != ESP_OK)
        ESP_LOGW("split_link", "Audio control failed: %s",
                 esp_err_to_name(next_output_error));
      else
        ESP_LOGI("split_link", "Audio control recovered");
      output_error = next_output_error;
    }
    if (!seen || now - seen > 3000000) {
      if (!disconnected) {
        portENTER_CRITICAL(&lock);
        acknowledged = false;
        portEXIT_CRITICAL(&lock);
        radio_remote_disconnected();
        const uint8_t levels[22] = {0};
        const uint32_t zero[2] = {0};
        sony_vfd_show_spectrum(levels);
        sony_vfd_show_vu(zero, zero, zero);
      }
      disconnected = true;
    } else {
      disconnected = false;
    }
  }
}

esp_err_t sony_uart_link_init(void) {
  wanted_sequence = esp_random();
  settings_nonce = esp_random();
  uart_config_t config = {
      .baud_rate = 115200, .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_XTAL};
  esp_err_t err = uart_param_config(UART_NUM_1, &config);
  if (err == ESP_OK)
    err = uart_set_pin(UART_NUM_1, 43, 44, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  if (err == ESP_OK)
    err = uart_driver_install(UART_NUM_1, 4096, 2048, 0, NULL, 0);
  if (err != ESP_OK) return err;
  return xTaskCreatePinnedToCore(link_task, "split_link", 16384, NULL, 2, NULL, 0)
      == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t status_handler(httpd_req_t *req) {
  portENTER_CRITICAL(&lock);
  uint32_t sent = sent_count, received = received_count, bad = bad_frames;
  int64_t age = last_status ? esp_timer_get_time() - last_status : -1;
  portEXIT_CRITICAL(&lock);
  char body[160];
  snprintf(body, sizeof(body),
           "{\"connected\":%s,\"sent\":%lu,\"replies\":%lu,\"bad_frames\":%lu,"
           "\"last_reply_age_ms\":%lld,\"mapping\":false,\"last_map_pin\":0}",
           age >= 0 && age < 3000000 ? "true" : "false",
           (unsigned long)sent, (unsigned long)received, (unsigned long)bad,
           (long long)(age < 0 ? -1 : age / 1000));
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, body);
}

static esp_err_t mapping_handler(httpd_req_t *req) {
  return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Mapping disabled for the audio player");
}

static esp_err_t audio_status_handler(httpd_req_t *req) {
  char payload[sizeof(last_status_payload)];
  portENTER_CRITICAL(&lock);
  memcpy(payload, last_status_payload, sizeof(payload));
  uint32_t sequence = last_status_sequence, received = received_count;
  uint32_t bad = bad_frames;
  int64_t age = last_status ? esp_timer_get_time() - last_status : -1;
  portEXIT_CRITICAL(&lock);
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  cJSON_AddBoolToObject(root, "connected", age >= 0 && age < 3000000);
  cJSON_AddNumberToObject(root, "age_ms", age < 0 ? -1 : age / 1000);
  cJSON_AddNumberToObject(root, "received", received);
  cJSON_AddNumberToObject(root, "bad_frames", bad);
  cJSON_AddNumberToObject(root, "sequence", sequence);
  cJSON *status = payload[0] ? cJSON_Parse(payload) : NULL;
  if (status)
    cJSON_AddItemToObject(root, "status", status);
  else
    cJSON_AddNullToObject(root, "status");
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_sendstr(req, json);
  free(json);
  return err;
}

esp_err_t sony_uart_link_register_http(httpd_handle_t server) {
  httpd_uri_t status = {.uri = "/api/audio-link", .method = HTTP_GET,
                        .handler = status_handler};
  httpd_uri_t mapping = {.uri = "/api/audio-link", .method = HTTP_POST,
                         .handler = mapping_handler};
  httpd_uri_t audio_status = {.uri = "/api/controller/audio", .method = HTTP_GET,
                              .handler = audio_status_handler};
  esp_err_t err = httpd_register_uri_handler(server, &status);
  if (err == ESP_OK)
    err = httpd_register_uri_handler(server, &mapping);
  if (err == ESP_OK)
    err = httpd_register_uri_handler(server, &audio_status);
  return err;
}
