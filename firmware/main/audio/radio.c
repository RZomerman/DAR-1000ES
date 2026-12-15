#include "radio.h"
#include "audio_output.h"
#include "audio_receiver.h"
#include "icy_metadata.h"
#include "radio_display_text.h"
#ifdef CONFIG_SONY_I2S_MIRROR
#include "sony_pcm_resample.h"
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
#include "sony_vfd.h"
#include "sony_screen.h"
#endif

#ifdef CONFIG_SONY_MANUAL_CONTROLS
#include "sony_manual_controls.h"
#endif
#if defined(CONFIG_SONY_SPLIT_CONTROLLER) || defined(CONFIG_SONY_AUDIO_PLAYER)
#include "sony_uart_link.h"
#endif

#include "cJSON.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "nvs.h"
#include "rtsp_events.h"
#ifdef CONFIG_SONY_AUDIO_PLAYER
#include "rtsp_server.h"
#include "artwork_policy.h"
#include "sony_audio_io.h"
#include "sony_startup_sound.h"
#endif
#include "wifi.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define URL_SIZE 512
#define COMPRESSED_BYTES (192 * 1024)
#define PREBUFFER_BYTES (48 * 1024)
#define PCM_BYTES (128 * 1024)
#define PCM_MAX_BYTES 16384
#ifdef CONFIG_SONY_AUDIO_PLAYER
#define RADIO_DECODE_CORE 0
#else
#define RADIO_DECODE_CORE 1
#endif

static const char *TAG = "radio";
static const char *names[] = {"NPO Radio 2", "BNR Radio", "Radio 538", "SLAM! FM"};
static const char *urls[] = {
    "http://icecast.omroep.nl/radio2-bb-mp3",
    "http://playerservices.streamtheworld.com/api/livestream-redirect/BNR_NIEUWSRADIO.mp3",
    "http://playerservices.streamtheworld.com/api/livestream-redirect/RADIO538.mp3",
    "http://playerservices.streamtheworld.com/api/livestream-redirect/SLAM_MP3.mp3"};

static SemaphoreHandle_t lock;
static SemaphoreHandle_t fetch_start;
static StreamBufferHandle_t compressed;
static StaticStreamBuffer_t compressed_control;
static RingbufHandle_t pcm_queue;
static atomic_bool airplay;
static atomic_uint generation = 1;
#ifdef CONFIG_SONY_AUDIO_PLAYER
static atomic_bool audio_standby;
static atomic_int active_source = RADIO_SOURCE_RADIO;

radio_source_t radio_source(void) { return atomic_load(&active_source); }

void radio_source_take(radio_source_t source) {
  radio_source_t previous = atomic_exchange(&active_source, source);
  if (previous != source) atomic_fetch_add(&generation, 1);
  if (source != RADIO_SOURCE_AIRPLAY &&
      (previous == RADIO_SOURCE_AIRPLAY || atomic_load(&airplay)))
    rtsp_server_disconnect_client();
}

void radio_source_release(radio_source_t source) {
  int expected = source;
  if (atomic_compare_exchange_strong(&active_source, &expected, RADIO_SOURCE_RADIO))
    atomic_fetch_add(&generation, 1);
}
#endif
static atomic_bool fetching;
static atomic_bool ready;
static atomic_bool decoding;
static atomic_uint stream_generation;
static atomic_uint sessions;
static atomic_uint decoder_errors;
static atomic_uint underflows;
static atomic_uint frames_played;
static atomic_int codec;
static uint32_t metadata_interval;
static char radio_title[512];
static char stream_name[160];
static char stream_content_type[96];
static char stream_bitrate[32];
static char stream_genre[128];
static uint32_t radio_rate;
static int radio_channels;
static rtsp_metadata_t airplay_metadata;
#ifdef CONFIG_SONY_AUDIO_PLAYER
#define ARTWORK_MAX_BYTES (240 * 1024)
static uint8_t *artwork;
static size_t artwork_length;
static bool artwork_png;
static uint32_t artwork_revision;
static int64_t artwork_received_us;

static void clear_artwork(void) {
  free(artwork);
  artwork = NULL;
  artwork_length = 0;
  artwork_received_us = 0;
  ++artwork_revision;
}

bool radio_airplay_artwork(const uint8_t *data, size_t length, bool png) {
  static const uint8_t png_signature[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  if (!lock || !data || length > ARTWORK_MAX_BYTES ||
      (png ? length < sizeof(png_signature) ||
                 memcmp(data, png_signature, sizeof(png_signature)) != 0
           : length < 3 || data[0] != 0xff || data[1] != 0xd8 || data[2] != 0xff)) {
    ESP_LOGW(TAG, "AirPlay artwork rejected: size=%u type=%s",
             (unsigned)length, png ? "PNG" : "JPEG");
    return false;
  }
  uint8_t *copy = heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!copy) {
    ESP_LOGW(TAG, "AirPlay artwork allocation failed: %u bytes", (unsigned)length);
    return false;
  }
  memcpy(copy, data, length);
  xSemaphoreTake(lock, portMAX_DELAY);
  free(artwork);
  artwork = copy;
  artwork_length = length;
  artwork_png = png;
  artwork_received_us = esp_timer_get_time();
  ++artwork_revision;
  xSemaphoreGive(lock);
  ESP_LOGI(TAG, "AirPlay artwork stored: %u bytes, %s", (unsigned)length,
           png ? "PNG" : "JPEG");
  return true;
}
#endif
static int selected;
static char custom_url[URL_SIZE];
static char preset_url[URL_SIZE];
static char preset_name[64];
static char stream_url[URL_SIZE];
static char stream_artwork_url[URL_SIZE];
static char error_text[160];
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
static char remote_codec[32];
static char remote_artist[64];
static char remote_album[64];
static char remote_current_url[URL_SIZE];
static int64_t remote_current_seen;
static radio_preset_t remembered_radio;
#endif

typedef struct {
  uint32_t generation;
  uint32_t rate;
  uint32_t bytes;
  int16_t samples[];
} pcm_item_t;

static bool current(unsigned gen) {
  return gen == atomic_load(&generation) && !atomic_load(&airplay) &&
      !radio_airplay_active()
#ifdef CONFIG_SONY_AUDIO_PLAYER
      && !atomic_load(&audio_standby)
#endif
      ;
}

static void error(const char *message) {
  ESP_LOGE(TAG, "%s", message);
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(error_text, message, sizeof(error_text));
  xSemaphoreGive(lock);
}

static void airplay_event(rtsp_event_t event, const rtsp_event_data_t *data, void *ctx) {
  (void)ctx;
  if (event == RTSP_EVENT_METADATA && data) {
    xSemaphoreTake(lock, portMAX_DELAY);
    if (data->metadata.has_track_info) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
      if (strcmp(airplay_metadata.title, data->metadata.title) ||
          strcmp(airplay_metadata.artist, data->metadata.artist) ||
          strcmp(airplay_metadata.album, data->metadata.album)) {
        if (!artwork_precedes_metadata(artwork_received_us, esp_timer_get_time())) {
          if (artwork_length) ESP_LOGI(TAG, "AirPlay artwork cleared on metadata change");
          clear_artwork();
        }
      }
#endif
      airplay_metadata = data->metadata;
    }
    xSemaphoreGive(lock);
  }
  if (event == RTSP_EVENT_CLIENT_CONNECTED || event == RTSP_EVENT_PLAYING) {
    if (!atomic_exchange(&airplay, true)) {
      xSemaphoreTake(lock, portMAX_DELAY);
      memset(&airplay_metadata, 0, sizeof(airplay_metadata));
#ifdef CONFIG_SONY_AUDIO_PLAYER
      clear_artwork();
#endif
      xSemaphoreGive(lock);
      atomic_fetch_add(&generation, 1);
      ESP_LOGI(TAG, "AirPlay connected; radio yields the output");
    }
#ifdef CONFIG_SONY_AUDIO_PLAYER
    if (event == RTSP_EVENT_PLAYING && !radio_audio_in_standby())
      radio_source_take(RADIO_SOURCE_AIRPLAY);
#endif
  } else if (event == RTSP_EVENT_DISCONNECTED && atomic_exchange(&airplay, false)) {
    xSemaphoreTake(lock, portMAX_DELAY);
    memset(&airplay_metadata, 0, sizeof(airplay_metadata));
#ifdef CONFIG_SONY_AUDIO_PLAYER
    clear_artwork();
#endif
    xSemaphoreGive(lock);
    atomic_fetch_add(&generation, 1);
#ifdef CONFIG_SONY_AUDIO_PLAYER
    radio_source_release(RADIO_SOURCE_AIRPLAY);
#endif
    ESP_LOGI(TAG, "AirPlay disconnected; resuming selected radio");
  }
}

static esp_err_t http_event(esp_http_client_event_t *event) {
  if (event->event_id == HTTP_EVENT_ON_HEADER) {
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!strcasecmp(event->header_key, "Content-Type")) {
      strlcpy(stream_content_type, event->header_value, sizeof(stream_content_type));
      if (!strncasecmp(event->header_value, "audio/mpeg", 10) ||
          !strncasecmp(event->header_value, "audio/mp3", 9))
        atomic_store(&codec, ESP_AUDIO_SIMPLE_DEC_TYPE_MP3);
      else if (!strncasecmp(event->header_value, "audio/aac", 9))
        atomic_store(&codec, ESP_AUDIO_SIMPLE_DEC_TYPE_AAC);
      else
        atomic_store(&codec, ESP_AUDIO_SIMPLE_DEC_TYPE_NONE);
    } else if (!strcasecmp(event->header_key, "icy-metaint")) {
      char *end;
      unsigned long interval = strtoul(event->header_value, &end, 10);
      if (*end || !interval || interval > UINT32_MAX) {
        ESP_LOGW(TAG, "Invalid ICY metadata interval");
        metadata_interval = UINT32_MAX;
      } else metadata_interval = (uint32_t)interval;
    } else if (!strcasecmp(event->header_key, "icy-name")) {
      radio_display_text(stream_name, sizeof(stream_name), event->header_value,
                         "", true, false);
    } else if (!strcasecmp(event->header_key, "icy-br")) {
      strlcpy(stream_bitrate, event->header_value, sizeof(stream_bitrate));
    } else if (!strcasecmp(event->header_key, "icy-genre")) {
      radio_display_text(stream_genre, sizeof(stream_genre), event->header_value,
                         "", true, false);
    }
    xSemaphoreGive(lock);
  }
  return ESP_OK;
}

static void fetch_task(void *unused) {
  (void)unused;
  uint8_t chunk[2048];
  for (;;) {
    xSemaphoreTake(fetch_start, portMAX_DELAY);
    unsigned gen = atomic_load(&stream_generation);
    char url[URL_SIZE];
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(url, stream_url, sizeof(url));
    xSemaphoreGive(lock);
    atomic_store(&codec, ESP_AUDIO_SIMPLE_DEC_TYPE_NONE);
    esp_http_client_config_t cfg = {
        .url = url, .timeout_ms = 2500, .event_handler = http_event,
        .crt_bundle_attach = esp_crt_bundle_attach, .buffer_size = 2048,
        .max_redirection_count = 5};
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
      error("Cannot allocate stream HTTP client");
    } else {
      esp_http_client_set_header(http, "Icy-MetaData", "1");
      esp_err_t result = ESP_FAIL;
      int status = 0;
      for (unsigned redirects = 0; redirects <= 5 && current(gen); ++redirects) {
        atomic_store(&codec, ESP_AUDIO_SIMPLE_DEC_TYPE_NONE);
        xSemaphoreTake(lock, portMAX_DELAY);
        metadata_interval = 0;
        stream_name[0] = stream_content_type[0] = stream_bitrate[0] =
            stream_genre[0] = 0;
        xSemaphoreGive(lock);
        result = esp_http_client_open(http, 0);
        if (result != ESP_OK) break;
        if (esp_http_client_fetch_headers(http) < 0) {
          result = ESP_FAIL;
          break;
        }
        status = esp_http_client_get_status_code(http);
        if (status < 300 || status >= 400) break;
        result = esp_http_client_set_redirection(http);
        esp_http_client_close(http);
        if (result != ESP_OK) break;
      }
      if (current(gen)) {
        if (result != ESP_OK || status != 200) {
          char message[120];
          snprintf(message, sizeof(message), "Stream HTTP failed (%d, %s)",
                   status, esp_err_to_name(result));
          error(message);
        } else if (atomic_load(&codec) <= 0 || metadata_interval == UINT32_MAX) {
          error("Use a direct MP3/AAC stream with a valid ICY metadata interval");
        } else {
          icy_metadata_t *icy = malloc(sizeof(*icy));
          if (!icy) {
            error("Cannot allocate stream metadata parser");
            esp_http_client_close(http);
            esp_http_client_cleanup(http);
            atomic_store(&ready, false);
            atomic_store(&fetching, false);
            continue;
          }
          icy_metadata_init(icy, metadata_interval);
          atomic_store(&ready, true);
          ESP_LOGI(TAG, "Stream connected; prebuffering");
          int64_t last_data = esp_timer_get_time();
          while (current(gen) && wifi_is_connected()) {
            int n = esp_http_client_read(http, (char *)chunk, sizeof(chunk));
            if (n > 0) {
              last_data = esp_timer_get_time();
              bool updated;
              char title[sizeof(radio_title)];
              n = (int)icy_metadata_filter(icy, chunk, (size_t)n, &updated, title, sizeof(title));
              if ((updated || icy->artwork_updated) && current(gen)) {
                char normalized[sizeof(radio_title)];
                if (updated)
                  radio_display_text(normalized, sizeof(normalized), title, "",
                                     true, false);
                xSemaphoreTake(lock, portMAX_DELAY);
                if (current(gen)) {
                  if (updated) {
                    if (strcmp(radio_title, normalized)) stream_artwork_url[0] = 0;
                    strlcpy(radio_title, normalized, sizeof(radio_title));
                  }
                  if (icy->artwork_updated)
                    strlcpy(stream_artwork_url, icy->artwork_url, sizeof(stream_artwork_url));
                }
                xSemaphoreGive(lock);
              }
              size_t sent = 0;
              while (sent < (size_t)n && current(gen))
                sent += xStreamBufferSend(compressed, chunk + sent, n - sent,
                                          pdMS_TO_TICKS(50));
            } else if ((n < 0 && n != -ESP_ERR_HTTP_EAGAIN) ||
                       esp_http_client_is_complete_data_received(http) ||
                       esp_timer_get_time() - last_data > 10000000) {
              ESP_LOGW(TAG, "Stream ended: read=%d errno=%d", n,
                       esp_http_client_get_errno(http));
              error("Radio stream disconnected or timed out; reconnecting");
              break;
            } else {
              vTaskDelay(pdMS_TO_TICKS(10));
            }
          }
          free(icy);
        }
      }
      esp_http_client_close(http);
      esp_http_client_cleanup(http);
    }
    ESP_LOGI(TAG, "Stream task stack reserve: %u bytes",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    atomic_store(&ready, false);
    atomic_store(&fetching, false);
  }
}

static void decode_session(unsigned gen) {
  esp_audio_simple_dec_handle_t dec = NULL;
  esp_audio_simple_dec_cfg_t cfg = {.dec_type = atomic_load(&codec)};
  esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
  if (cfg.dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC) {
    aac.aac_plus_enable = true;
    cfg.dec_cfg = &aac;
    cfg.cfg_size = sizeof(aac);
  }
  if (esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
    error("Cannot open radio MP3/AAC decoder");
    return;
  }
  uint8_t *input = malloc(8192);
  pcm_item_t *item = malloc(sizeof(*item) + PCM_MAX_BYTES);
  if (!input || !item) {
    error("Cannot allocate radio decoding buffers");
  } else {
    size_t buffered = 0;
    unsigned stalled = 0;
    int64_t last_yield = esp_timer_get_time();
    while (current(gen)) {
      if (buffered < 4096 || stalled) {
        size_t n = xStreamBufferReceive(compressed, input + buffered,
                                       8192 - buffered, pdMS_TO_TICKS(100));
        buffered += n;
        if (!n && !buffered) {
          atomic_fetch_add(&underflows, 1);
          error("Radio buffer empty; reconnecting");
          break;
        }
      }
      esp_audio_simple_dec_raw_t raw = {.buffer = input, .len = buffered};
      esp_audio_simple_dec_out_t out = {
          .buffer = (uint8_t *)item->samples, .len = PCM_MAX_BYTES};
      esp_audio_err_t result = esp_audio_simple_dec_process(dec, &raw, &out);
      if (raw.consumed > buffered) {
        error("Decoder reported invalid consumed byte count");
        break;
      }
      buffered -= raw.consumed;
      memmove(input, input + raw.consumed, buffered);
      if (result != ESP_AUDIO_ERR_OK && result != ESP_AUDIO_ERR_DATA_LACK) {
        atomic_fetch_add(&decoder_errors, 1);
        ESP_LOGW(TAG, "Radio decoder status: %d", result);
        if (result == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
          error("Radio codec output exceeds supported frame size");
          break;
        }
      }
      if (out.decoded_size) {
        esp_audio_simple_dec_info_t info = {0};
        if (esp_audio_simple_dec_get_info(dec, &info) != ESP_AUDIO_ERR_OK ||
            info.bits_per_sample != 16 || (info.channel != 1 && info.channel != 2) ||
            (info.sample_rate != 32000 && info.sample_rate != 44100 &&
             info.sample_rate != 48000)) {
          error("Radio must be 16-bit MP3/AAC at 32, 44.1 or 48 kHz");
          break;
        }
        if (info.channel == 1) {
          if (out.decoded_size * 2 > PCM_MAX_BYTES) {
            error("Mono radio frame exceeds buffer capacity");
            break;
          }
          for (size_t i = out.decoded_size / 2; i-- > 0;) {
            item->samples[i * 2] = item->samples[i];
            item->samples[i * 2 + 1] = item->samples[i];
          }
          out.decoded_size *= 2;
        }
        item->generation = gen;
        item->rate = info.sample_rate;
        item->bytes = out.decoded_size;
        xSemaphoreTake(lock, portMAX_DELAY);
        radio_rate = info.sample_rate;
        radio_channels = info.channel;
        xSemaphoreGive(lock);
        atomic_store(&decoding, true);
        while (current(gen) &&
               xRingbufferSend(pcm_queue, item, sizeof(*item) + item->bytes,
                               pdMS_TO_TICKS(50)) != pdTRUE) {}
      }
      if (!raw.consumed && !out.decoded_size) {
        if (++stalled > 10 || buffered == 8192) {
          error("Radio decoder made no progress");
          break;
        }
      } else stalled = 0;
      /* Bound decoder bursts so the core-1 idle watchdog can run. */
      if (esp_timer_get_time() - last_yield >= 250000) {
        vTaskDelay(1);
        last_yield = esp_timer_get_time();
      }
    }
  }
  free(input);
  free(item);
  esp_audio_simple_dec_close(dec);
}

static void decode_task(void *unused) {
  (void)unused;
  for (;;) {
    if (atomic_load(&airplay) || radio_airplay_active() || !wifi_is_connected()
#ifdef CONFIG_SONY_AUDIO_PLAYER
        || atomic_load(&audio_standby)
#endif
       ) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    unsigned gen = atomic_load(&generation);
    if (xStreamBufferReset(compressed) != pdPASS) {
      error("Cannot reset compressed buffer");
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    atomic_store(&stream_generation, gen);
    atomic_store(&fetching, true);
    atomic_store(&ready, false);
    atomic_fetch_add(&sessions, 1);
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(stream_url, selected == 5 ? preset_url : selected == 4 ? custom_url : urls[selected], sizeof(stream_url));
    error_text[0] = 0;
    radio_title[0] = 0;
    stream_artwork_url[0] = 0;
    stream_genre[0] = stream_bitrate[0] = 0;
    radio_rate = 0;
    radio_channels = 0;
    xSemaphoreGive(lock);
    xSemaphoreGive(fetch_start);
    int64_t start = esp_timer_get_time();
    while (current(gen) && atomic_load(&fetching) &&
           xStreamBufferBytesAvailable(compressed) < PREBUFFER_BYTES &&
           esp_timer_get_time() - start < 15000000)
      vTaskDelay(pdMS_TO_TICKS(20));
    if (current(gen) && atomic_load(&ready) &&
        xStreamBufferBytesAvailable(compressed) >= PREBUFFER_BYTES)
      decode_session(gen);
    else if (current(gen) && atomic_load(&fetching))
      error("Radio prebuffer timeout");
    atomic_store(&decoding, false);
    // End this fetch session without overriding a newer station selection.
    unsigned expected = gen;
    atomic_compare_exchange_strong(&generation, &expected, gen + 1);
    while (atomic_load(&fetching)) vTaskDelay(pdMS_TO_TICKS(10));
    if (expected == gen && !atomic_load(&airplay)) vTaskDelay(pdMS_TO_TICKS(5000));
  }
}

bool radio_airplay_active(void) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
  return radio_source() == RADIO_SOURCE_AIRPLAY;
#else
  return atomic_load(&airplay);
#endif
}
uint32_t radio_generation(void) { return atomic_load(&generation); }

#ifdef CONFIG_SONY_SCREEN_BENCH
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
static bool audio_wifi_connecting(void) {
  sony_audio_network_t network;
  return sony_uart_audio_network(&network) && network.wifi_info_available &&
         !network.wifi_connected;
}
#endif

static void display_task(void *unused) {
  (void)unused;
  for (;;) {
    char text[768];
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    char display_title[sizeof(radio_title)];
    bool wifi_connecting = audio_wifi_connecting();
#endif
    char station_id[sizeof(stream_name)] = "";
    char ip[16] = "";
    if (wifi_is_connected())
      wifi_get_ip_str(ip, sizeof(ip));
    sony_display_mode_t mode = sony_screen_display_mode();
    xSemaphoreTake(lock, portMAX_DELAY);
    const char *station = *stream_name ? stream_name :
                          selected == 5 ? preset_name : selected == 4 ? "Custom stream" : names[selected];
    sony_display_metadata_t metadata = {
        .title = radio_title, .station = station, .source = "Radio",
        .codec = atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3 ? "MP3" :
                 atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC ? "AAC" : "",
        .bitrate = stream_bitrate, .genre = stream_genre, .url = stream_url,
        .ip = ip, .sample_rate = radio_rate, .channels = radio_channels,
        .receiving = atomic_load(&ready), .failed = error_text[0] != 0};
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    metadata.source = atomic_load(&airplay) ? "AirPlay" : "Radio";
    metadata.codec = remote_codec;
    if (atomic_load(&airplay) && remote_artist[0] && radio_title[0]) {
      strlcpy(display_title, remote_artist, sizeof(display_title));
      strlcat(display_title, " - ", sizeof(display_title));
      strlcat(display_title, radio_title, sizeof(display_title));
      metadata.title = display_title;
    }
#endif
    sony_display_mode_text(mode, text, sizeof(text), &metadata);
    sony_radio_status_t status = sony_radio_status(
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
        atomic_load(&decoding) && !error_text[0],
#else
        atomic_load(&decoding) && !atomic_load(&airplay) && !error_text[0],
#endif
        radio_channels, stream_bitrate, stream_genre);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    status.searching = !atomic_load(&decoding) && !error_text[0] &&
                       !atomic_load(&airplay);
    status.wifi_connecting = wifi_connecting;
#else
    status.searching = !atomic_load(&airplay) && !atomic_load(&decoding) &&
                       !error_text[0];
#endif
    status.generation = atomic_load(&generation);
    bool preset_connected = selected == 5 && !atomic_load(&airplay) &&
        atomic_load(&decoding) && !error_text[0] &&
        atomic_load(&stream_generation) == status.generation &&
        (radio_channels == 1 || radio_channels == 2);
    if (preset_connected)
      strlcpy(station_id, station, sizeof(station_id));
    xSemaphoreGive(lock);
    sony_vfd_show_radio_mode(text, &status, mode);
    if (preset_connected)
      sony_vfd_preset_connected(status.generation, station_id);
    vTaskDelay(pdMS_TO_TICKS(status.searching ? 100 : 500));
  }
}
#endif

size_t radio_read(int16_t *pcm, size_t frames, uint32_t *rate) {
  static pcm_item_t *item;
  static size_t offset;
  for (unsigned discarded = 0; discarded < 32; ++discarded) {
    if (item && (!current(item->generation) || offset == item->bytes)) {
      vRingbufferReturnItem(pcm_queue, item);
      item = NULL;
    }
    if (!item) {
      size_t length;
      item = xRingbufferReceive(pcm_queue, &length, 0);
      offset = 0;
      if (!item) return 0;
      if (length < sizeof(*item) || length != sizeof(*item) + item->bytes ||
          item->bytes % 4) {
        error("Invalid queued PCM frame");
        vRingbufferReturnItem(pcm_queue, item);
        item = NULL;
        return 0;
      }
    }
    if (!current(item->generation)) continue;
    size_t n = (item->bytes - offset) / 4;
    if (n > frames) n = frames;
    memcpy(pcm, (uint8_t *)item->samples + offset, n * 4);
    offset += n * 4;
    *rate = item->rate;
    atomic_fetch_add(&frames_played, n);
    return n;
  }
  return 0;
}

static bool valid_url(const char *url) {
  if (!url || strlen(url) >= URL_SIZE) return false;
  const char *host = !strncmp(url, "http://", 7) ? url + 7 :
                     (!strncmp(url, "https://", 8) ? url + 8 : NULL);
  if (!host || !*host || *host == '/') return false;
  for (const unsigned char *p = (const unsigned char *)url; *p; ++p)
    if (*p <= 32 || *p >= 127 || *p == '\\' || *p == '#' || *p == '@') return false;
  return true;
}

#if !defined(CONFIG_SONY_AUDIO_PLAYER) && !defined(CONFIG_SONY_SPLIT_CONTROLLER)
typedef struct {
  char name[64];
  char url[URL_SIZE];
} radio_preset_t;
#endif

static SemaphoreHandle_t preset_lock;

static void preset_key(unsigned number, char key[8]) {
  snprintf(key, 8, "p%02u", number);
}

static esp_err_t read_preset_namespace(const char *space, unsigned number,
                                       radio_preset_t *preset) {
  memset(preset, 0, sizeof(*preset));
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(space, NVS_READONLY, &nvs);
  if (err != ESP_OK) return err;
  char key[8], data[sizeof(*preset) + 1];
  preset_key(number, key);
  size_t size = sizeof(data);
  err = nvs_get_blob(nvs, key, data, &size);
  nvs_close(nvs);
  if (err != ESP_OK) return err;
  char *end = memchr(data, 0, size);
  if (!end || (size_t)(end - data) >= sizeof(preset->name) ||
      size < (size_t)(end - data) + 2 ||
      data[size - 1] != 0 || strlen(end + 1) != size - (size_t)(end - data) - 2 ||
      strlen(end + 1) >= sizeof(preset->url) ||
      ((end == data) != (end[1] == 0)) ||
      (end != data && !valid_url(end + 1)))
    return ESP_ERR_INVALID_RESPONSE;
  strlcpy(preset->name, data, sizeof(preset->name));
  strlcpy(preset->url, end + 1, sizeof(preset->url));
  return ESP_OK;
}

static esp_err_t write_preset_namespace(const char *space, unsigned number,
                                        const radio_preset_t *preset, bool erase) {
  char key[8];
  preset_key(number, key);
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(space, NVS_READWRITE, &nvs);
  if (err != ESP_OK) return err;
  if (erase) {
    err = nvs_erase_key(nvs, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
  } else {
    char data[sizeof(radio_preset_t)];
    size_t name_len = strlen(preset->name) + 1;
    size_t url_len = strlen(preset->url) + 1;
    memcpy(data, preset->name, name_len);
    memcpy(data + name_len, preset->url, url_len);
    err = nvs_set_blob(nvs, key, data, name_len + url_len);
  }
  if (err == ESP_OK) err = nvs_commit(nvs);
  nvs_close(nvs);
  return err;
}

static esp_err_t preset_read_locked(unsigned number, radio_preset_t *preset, bool *pending) {
  if (pending) *pending = false;
#ifdef CONFIG_SONY_AUDIO_PLAYER
  esp_err_t err = read_preset_namespace("preset_pending", number, preset);
  if (err == ESP_OK) {
    if (pending) *pending = true;
    return ESP_OK;
  }
  if (err != ESP_ERR_NVS_NOT_FOUND) return err;
#endif
  esp_err_t result = read_preset_namespace("presets", number, preset);
  if (result == ESP_ERR_NVS_NOT_FOUND) {
    memset(preset, 0, sizeof(*preset));
    return ESP_OK;
  }
  return result;
}

static esp_err_t read_preset(unsigned number, radio_preset_t *preset) {
  if (!preset_lock || !preset || number < 1 || number > 16) return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(preset_lock, portMAX_DELAY);
  esp_err_t err = preset_read_locked(number, preset, NULL);
  xSemaphoreGive(preset_lock);
  return err;
}

#if defined(CONFIG_SONY_AUDIO_PLAYER) || defined(CONFIG_SONY_SPLIT_CONTROLLER)
esp_err_t radio_preset_read(unsigned number, radio_preset_t *preset, bool *pending) {
  if (!preset_lock || !preset || number < 1 || number > 16) return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(preset_lock, portMAX_DELAY);
  esp_err_t err = preset_read_locked(number, preset, pending);
  xSemaphoreGive(preset_lock);
  return err;
}
#endif

static esp_err_t save_preset(unsigned number, const radio_preset_t *preset, bool local) {
  if (!preset_lock || !preset || number < 1 || number > 16 ||
      !memchr(preset->name, 0, sizeof(preset->name)) ||
      !memchr(preset->url, 0, sizeof(preset->url)) ||
      ((!preset->name[0]) != (!preset->url[0])) ||
      (preset->url[0] && !valid_url(preset->url))) return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(preset_lock, portMAX_DELAY);
  esp_err_t err;
#ifdef CONFIG_SONY_AUDIO_PLAYER
  if (local) {
    err = write_preset_namespace("preset_pending", number, preset, false);
  } else {
    radio_preset_t pending;
    err = read_preset_namespace("preset_pending", number, &pending);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
      radio_preset_t existing;
      err = read_preset_namespace("presets", number, &existing);
      if (err == ESP_ERR_NVS_NOT_FOUND) memset(&existing, 0, sizeof(existing));
      if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        err = (!strcmp(existing.name, preset->name) && !strcmp(existing.url, preset->url))
                  ? ESP_OK
                  : write_preset_namespace("presets", number, preset, !preset->name[0]);
      }
    }
    else if (err == ESP_OK)
      err = ESP_ERR_INVALID_STATE;
  }
#else
  (void)local;
  radio_preset_t existing;
  err = read_preset_namespace("presets", number, &existing);
  if (err == ESP_ERR_NVS_NOT_FOUND) memset(&existing, 0, sizeof(existing));
  if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
    err = (!strcmp(existing.name, preset->name) && !strcmp(existing.url, preset->url))
              ? ESP_OK
              : write_preset_namespace("presets", number, preset, !preset->name[0]);
  }
#endif
  xSemaphoreGive(preset_lock);
  return err;
}

#if defined(CONFIG_SONY_AUDIO_PLAYER) || defined(CONFIG_SONY_SPLIT_CONTROLLER)
esp_err_t radio_preset_write(unsigned number, const radio_preset_t *preset, bool local) {
  return save_preset(number, preset, local);
}
#endif

#ifdef CONFIG_SONY_AUDIO_PLAYER
esp_err_t radio_preset_ack(unsigned number, const radio_preset_t *sent) {
  if (!preset_lock || !sent || number < 1 || number > 16) return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(preset_lock, portMAX_DELAY);
  radio_preset_t pending;
  esp_err_t err = read_preset_namespace("preset_pending", number, &pending);
  if (err == ESP_OK && (!strcmp(sent->name, pending.name) && !strcmp(sent->url, pending.url))) {
    err = write_preset_namespace("presets", number, &pending, !pending.name[0]);
    if (err == ESP_OK)
      err = write_preset_namespace("preset_pending", number, &pending, true);
  } else if (err == ESP_OK) {
    err = ESP_ERR_INVALID_STATE;
  }
  xSemaphoreGive(preset_lock);
  return err;
}
#endif

static void selection_changed(void) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
  radio_source_take(RADIO_SOURCE_RADIO);
#endif
  error_text[0] = 0;
  radio_title[0] = stream_name[0] = stream_content_type[0] = stream_bitrate[0] =
      stream_genre[0] = 0;
  stream_url[0] = 0;
  stream_artwork_url[0] = 0;
  metadata_interval = 0;
  radio_rate = 0;
  radio_channels = 0;
  atomic_store(&decoding, false);
  atomic_fetch_add(&generation, 1);
}

#ifdef CONFIG_SONY_SPLIT_CONTROLLER
static void remember_playing_station(const radio_audio_snapshot_t *state) {
  if (!state->playing || state->airplay || !state->station[0] ||
      !valid_url(state->url) ||
      (!strcmp(remembered_radio.name, state->station) &&
       !strcmp(remembered_radio.url, state->url)))
    return;
  radio_preset_t preset = {0};
  strlcpy(preset.name, state->station, sizeof(preset.name));
  strlcpy(preset.url, state->url, sizeof(preset.url));
  nvs_handle_t nvs;
  esp_err_t err = nvs_open("radio", NVS_READWRITE, &nvs);
  if (err == ESP_OK) {
    err = nvs_set_blob(nvs, "last_station", &preset, sizeof(preset));
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
  }
  if (err == ESP_OK)
    remembered_radio = preset;
}

esp_err_t radio_controller_select(const char *name, const char *url) {
  if (!name || !*name || strlen(name) >= sizeof(preset_name) || !valid_url(url))
    return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(preset_name, name, sizeof(preset_name));
  strlcpy(preset_url, url, sizeof(preset_url));
  selected = 5;
  selection_changed();
  strlcpy(stream_url, url, sizeof(stream_url));
  remote_current_url[0] = 0;
  uint32_t selected_generation = atomic_load(&generation);
  esp_err_t err = sony_uart_select(name, url);
  xSemaphoreGive(lock);
  if (err == ESP_OK)
    sony_vfd_radio_search(selected_generation);
  return err;
}

bool radio_controller_current(radio_preset_t *preset) {
  if (!preset || !lock)
    return false;
  xSemaphoreTake(lock, portMAX_DELAY);
  bool available = atomic_load(&decoding) && !atomic_load(&airplay) &&
                   remote_current_seen && esp_timer_get_time() - remote_current_seen <= 3000000 &&
                   stream_name[0] && valid_url(remote_current_url);
  if (available) {
    strlcpy(preset->name, stream_name, sizeof(preset->name));
    strlcpy(preset->url, remote_current_url, sizeof(preset->url));
  }
  xSemaphoreGive(lock);
  return available;
}

bool radio_remote_status(const radio_audio_snapshot_t *state, uint32_t sequence) {
  if (!state || !lock) return false;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!sony_uart_selection_is_current(sequence)) {
    xSemaphoreGive(lock);
    return false;
  }
  strlcpy(stream_name, state->station, sizeof(stream_name));
  strlcpy(radio_title, state->title, sizeof(radio_title));
  strlcpy(remote_artist, state->artist, sizeof(remote_artist));
  strlcpy(remote_album, state->album, sizeof(remote_album));
  strlcpy(stream_genre, state->genre, sizeof(stream_genre));
  strlcpy(stream_bitrate, state->bitrate, sizeof(stream_bitrate));
  strlcpy(remote_codec, state->codec, sizeof(remote_codec));
  strlcpy(remote_current_url, state->url, sizeof(remote_current_url));
  remote_current_seen = esp_timer_get_time();
  strlcpy(error_text, state->error, sizeof(error_text));
  radio_rate = state->sample_rate;
  radio_channels = state->channels;
  atomic_store(&airplay, state->airplay);
  atomic_store(&ready, state->playing);
  atomic_store(&decoding, state->playing);
  atomic_store(&stream_generation, atomic_load(&generation));
  xSemaphoreGive(lock);
  remember_playing_station(state);
  return true;
}

void radio_remote_meters(const uint8_t levels[22], const uint32_t values[6],
                         uint32_t sequence) {
  if (!lock) return;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (sony_uart_selection_is_current(sequence)) {
    sony_vfd_show_spectrum(levels);
    sony_vfd_show_vu(values, values + 2, values + 4);
  }
  xSemaphoreGive(lock);
}

void radio_remote_disconnected(void) {
  if (!lock) return;
  xSemaphoreTake(lock, portMAX_DELAY);
  stream_name[0] = radio_title[0] = remote_artist[0] = remote_album[0] =
      remote_codec[0] = stream_genre[0] = stream_bitrate[0] = 0;
  remote_current_url[0] = 0;
  remote_current_seen = 0;
  strlcpy(error_text, "Audio link disconnected", sizeof(error_text));
  radio_rate = radio_channels = 0;
  atomic_store(&airplay, false);
  atomic_store(&ready, false);
  atomic_store(&decoding, false);
  xSemaphoreGive(lock);
}
#endif

#ifdef CONFIG_SONY_AUDIO_PLAYER
static void snapshot_sanitize(char *text) {
  for (; *text; ++text)
    if ((unsigned char)*text < 0x20)
      *text = ' ';
}

bool radio_audio_in_standby(void) { return atomic_load(&audio_standby); }

void radio_audio_set_standby(bool enabled) {
  if (atomic_exchange(&audio_standby, enabled) == enabled)
    return;
  atomic_fetch_add(&generation, 1);
  rtsp_server_set_standby(enabled);
  if (enabled) {
    radio_source_take(RADIO_SOURCE_RADIO);
  }
}

esp_err_t radio_select_url(const char *name, const char *url) {
  if (!name || !*name || strlen(name) >= sizeof(preset_name) || !valid_url(url))
    return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(preset_name, name, sizeof(preset_name));
  strlcpy(preset_url, url, sizeof(preset_url));
  selected = 5;
  selection_changed();
  xSemaphoreGive(lock);
  return ESP_OK;
}

void radio_audio_snapshot(radio_audio_snapshot_t *snapshot) {
  if (!snapshot) return;
  memset(snapshot, 0, sizeof(*snapshot));
  audio_diagnostics_t diagnostics = {0};
  bool ap = radio_airplay_active();
  bool playing = ap ? audio_receiver_is_playing() : atomic_load(&decoding);
  if (ap) audio_receiver_get_diagnostics(&diagnostics);
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(snapshot->station, ap ? "AirPlay" : *stream_name ? stream_name :
          selected == 5 ? preset_name : selected == 4 ? "Custom stream" :
          names[selected], sizeof(snapshot->station));
  if (!ap)
    strlcpy(snapshot->url, selected == 5 ? preset_url :
            selected == 4 ? custom_url : urls[selected], sizeof(snapshot->url));
  strlcpy(snapshot->title, ap ? airplay_metadata.title : radio_title,
          sizeof(snapshot->title));
  if (ap) {
    strlcpy(snapshot->artist, airplay_metadata.artist, sizeof(snapshot->artist));
    strlcpy(snapshot->album, airplay_metadata.album, sizeof(snapshot->album));
  } else {
    strlcpy(snapshot->genre, stream_genre, sizeof(snapshot->genre));
    strlcpy(snapshot->bitrate, stream_bitrate, sizeof(snapshot->bitrate));
    strlcpy(snapshot->error, error_text, sizeof(snapshot->error));
  }
  snapshot->sample_rate = ap ? diagnostics.format.sample_rate : radio_rate;
  snapshot->channels = ap ? diagnostics.format.channels : radio_channels;
  strlcpy(snapshot->codec, ap ? diagnostics.format.codec :
          atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3 ? "MP3" :
          atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC ? "AAC" : "",
          sizeof(snapshot->codec));
  snapshot->generation = atomic_load(&generation);
  snapshot->airplay = ap;
  snapshot->playing = !radio_audio_in_standby() && playing;
  xSemaphoreGive(lock);
  snapshot_sanitize(snapshot->station);
  snapshot_sanitize(snapshot->title);
  snapshot_sanitize(snapshot->artist);
  snapshot_sanitize(snapshot->album);
  snapshot_sanitize(snapshot->genre);
  snapshot_sanitize(snapshot->bitrate);
  snapshot_sanitize(snapshot->codec);
  snapshot_sanitize(snapshot->error);
}
#endif

esp_err_t radio_select_preset(unsigned number) {
  radio_preset_t preset;
  esp_err_t err = read_preset(number, &preset);
  if (err != ESP_OK) return err;
  if (!preset.url[0]) {
#ifdef CONFIG_SONY_SCREEN_BENCH
    sony_vfd_preset_start(number, atomic_load(&generation), false);
#endif
    return ESP_ERR_NOT_FOUND;
  }
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(preset_name, preset.name, sizeof(preset_name));
  strlcpy(preset_url, preset.url, sizeof(preset_url));
  selected = 5;
  selection_changed();
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  strlcpy(stream_url, preset.url, sizeof(stream_url));
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
  uint32_t selected_generation = atomic_load(&generation);
#endif
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  err = sony_uart_select(preset.name, preset.url);
#endif
  xSemaphoreGive(lock);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  if (err != ESP_OK) return err;
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
  sony_vfd_preset_start(number, selected_generation, true);
#endif
  return ESP_OK;
}

static esp_err_t presets_get_handler(httpd_req_t *req) {
  cJSON *array = cJSON_CreateArray();
  if (!array) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  for (unsigned i = 1; i <= 16; ++i) {
    radio_preset_t preset;
    bool pending = false;
#ifdef CONFIG_SONY_AUDIO_PLAYER
    esp_err_t read_err = radio_preset_read(i, &preset, &pending);
#else
    esp_err_t read_err = read_preset(i, &preset);
#endif
    if (read_err != ESP_OK) {
      cJSON_Delete(array);
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot read presets");
    }
    cJSON *item = cJSON_CreateObject();
    if (!item) {
      cJSON_Delete(array);
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    }
    cJSON_AddNumberToObject(item, "number", i);
    cJSON_AddStringToObject(item, "name", preset.name);
    cJSON_AddStringToObject(item, "url", preset.url);
    cJSON_AddBoolToObject(item, "pending", pending);
    cJSON_AddItemToArray(array, item);
  }
  char *json = cJSON_PrintUnformatted(array);
  cJSON_Delete(array);
  if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
#ifdef CONFIG_SONY_AUDIO_PLAYER
  httpd_resp_set_hdr(req, "X-Preset-Controller",
                     sony_uart_preset_sync_connected() ? "online" : "offline");
#endif
  esp_err_t err = httpd_resp_sendstr(req, json);
  free(json);
  return err;
}

static esp_err_t presets_post_handler(httpd_req_t *req) {
  char body[1024];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t used = 0;
  while (used < req->content_len) {
    int n = httpd_req_recv(req, body + used, req->content_len - used);
    if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    used += n;
  }
  body[used] = 0;
  cJSON *root = cJSON_Parse(body);
  cJSON *number = cJSON_GetObjectItemCaseSensitive(root, "number");
  cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
  bool valid = cJSON_IsNumber(number) && number->valuedouble == number->valueint &&
      number->valueint >= 1 && number->valueint <= 16 && cJSON_IsString(name) &&
      cJSON_IsString(url) && strlen(name->valuestring) < sizeof(preset_name) &&
      ((!name->valuestring[0] && !url->valuestring[0]) ||
       (name->valuestring[0] && valid_url(url->valuestring)));
  if (!valid) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Enter a name and direct HTTP/HTTPS URL, or clear both");
  }
  radio_preset_t preset;
  strlcpy(preset.name, name->valuestring, sizeof(preset.name));
  strlcpy(preset.url, url->valuestring, sizeof(preset.url));
  esp_err_t err = save_preset((unsigned)number->valueint, &preset, true);
#ifdef CONFIG_SONY_AUDIO_PLAYER
  if (err == ESP_OK) sony_uart_presets_changed();
#endif
  cJSON_Delete(root);
  if (err != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot save preset");
  return httpd_resp_sendstr(req, "Saved");
}

static esp_err_t status_handler(httpd_req_t *req) {
  cJSON *root = cJSON_CreateObject();
  if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  audio_diagnostics_t diagnostics = {0};
#ifndef CONFIG_SONY_SCREEN_BENCH
  audio_receiver_get_diagnostics(&diagnostics);
#endif
  xSemaphoreTake(lock, portMAX_DELAY);
  cJSON_AddNumberToObject(root, "selected", selected);
  cJSON_AddStringToObject(root, "station", selected == 5 ? preset_name : selected == 4 ? "Custom stream" : names[selected]);
  cJSON_AddStringToObject(root, "custom_url", custom_url);
  cJSON_AddStringToObject(root, "error", error_text);
  bool ap = radio_airplay_active();
  cJSON *now_playing = cJSON_AddObjectToObject(root, "now_playing");
  if (!now_playing) {
    xSemaphoreGive(lock);
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  cJSON_AddStringToObject(now_playing, "title", radio_title);
  cJSON_AddStringToObject(now_playing, "artist", remote_artist);
  cJSON_AddStringToObject(now_playing, "album", remote_album);
#else
  cJSON_AddStringToObject(now_playing, "title", ap ? airplay_metadata.title : radio_title);
  cJSON_AddStringToObject(now_playing, "artist", ap ? airplay_metadata.artist : "");
  cJSON_AddStringToObject(now_playing, "album", ap ? airplay_metadata.album : "");
#endif
  cJSON_AddStringToObject(now_playing, "stream_name", ap ? "" : stream_name);
  cJSON_AddStringToObject(now_playing, "content_type", ap ? "" : stream_content_type);
  cJSON_AddStringToObject(now_playing, "bitrate_kbps", ap ? "" : stream_bitrate);
  cJSON_AddStringToObject(now_playing, "genre", ap ? "" : stream_genre);
  cJSON_AddStringToObject(now_playing, "url", ap ? "" : stream_url);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  cJSON_AddNumberToObject(now_playing, "sample_rate", radio_rate);
  cJSON_AddNumberToObject(now_playing, "channels", radio_channels);
#else
  cJSON_AddNumberToObject(now_playing, "sample_rate", ap ? diagnostics.format.sample_rate : radio_rate);
  cJSON_AddNumberToObject(now_playing, "channels", ap ? diagnostics.format.channels : radio_channels);
#endif
  cJSON_AddBoolToObject(now_playing, "metadata_supported", ap || metadata_interval > 0);
#ifdef CONFIG_SONY_AUDIO_PLAYER
  if (ap && artwork_length) {
    char artwork_url[64];
    snprintf(artwork_url, sizeof(artwork_url), "/api/radio/artwork?v=%lu",
             (unsigned long)artwork_revision);
    cJSON_AddStringToObject(now_playing, "artwork_url", artwork_url);
  } else
#endif
  if (!ap && stream_artwork_url[0])
    cJSON_AddStringToObject(now_playing, "artwork_url", stream_artwork_url);
  xSemaphoreGive(lock);
  cJSON_AddStringToObject(root, "source", ap ? "AirPlay" : "Radio");
  cJSON_AddBoolToObject(root, "screen_available",
#ifdef CONFIG_SONY_SCREEN_BENCH
                       true);
#else
                       false);
#endif
  cJSON_AddBoolToObject(root, "airplay_available",
#if defined(CONFIG_SONY_SCREEN_BENCH) && !defined(CONFIG_SONY_SPLIT_CONTROLLER)
                       false);
#else
                       true);
#endif
  cJSON_AddBoolToObject(root, "airplay_cancel_supported",
#ifdef CONFIG_SONY_AUDIO_PLAYER
                       true);
#else
                       false);
#endif
  cJSON_AddBoolToObject(root, "radio_playing", !ap && atomic_load(&decoding));
  cJSON_AddNumberToObject(root, "sessions", atomic_load(&sessions));
  cJSON_AddNumberToObject(root, "decoder_errors", atomic_load(&decoder_errors));
  cJSON_AddNumberToObject(root, "buffer_underflows", atomic_load(&underflows));
  cJSON_AddNumberToObject(root, "frames_played", atomic_load(&frames_played));
  cJSON_AddNumberToObject(root, "buffer_bytes", compressed ? xStreamBufferBytesAvailable(compressed) : 0);
  cJSON_AddNumberToObject(root, "uptime_seconds", esp_timer_get_time() / 1000000);
  cJSON_AddNumberToObject(root, "spdif_gpio", CONFIG_SPDIF_DO_IO);
#ifdef CONFIG_SONY_I2S_MIRROR
  cJSON *i2s = cJSON_AddObjectToObject(root, "i2s_output");
  if (!i2s) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
  cJSON_AddNumberToObject(i2s, "lrck_gpio", CONFIG_I2S_WS_IO);
  cJSON_AddNumberToObject(i2s, "data_gpio", CONFIG_I2S_DO_IO);
  cJSON_AddNumberToObject(i2s, "bck_gpio", CONFIG_I2S_BCK_IO);
  cJSON_AddNumberToObject(i2s, "sample_rate", SONY_PCM_RATE);
  cJSON_AddNumberToObject(i2s, "bits", 16);
#if (defined(CONFIG_SONY_AUDIO_PLAYER) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)) || defined(CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED)
  cJSON_AddStringToObject(i2s, "format", "left-justified");
#else
  cJSON_AddStringToObject(i2s, "format", "Philips I2S");
#endif
  cJSON_AddNumberToObject(i2s, "write_errors", audio_output_get_i2s_write_errors());
  cJSON_AddNumberToObject(i2s, "queue_drops", audio_output_get_i2s_queue_drops());
  cJSON_AddNumberToObject(i2s, "dma_errors", audio_output_get_i2s_dma_errors());
  cJSON_AddNumberToObject(i2s, "resample_errors", audio_output_get_i2s_resample_errors());
  cJSON_AddNumberToObject(i2s, "reset_errors", audio_output_get_i2s_reset_errors());
#ifdef CONFIG_SONY_AUDIO_PLAYER
  cJSON_AddBoolToObject(i2s, "analog_enabled", audio_output_get_analog_enabled());
#endif
#endif
#ifdef CONFIG_SONY_MANUAL_CONTROLS
  if (sony_manual_controls_status(root) != ESP_OK) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "Cannot read Sony controls");
  }
#endif
  cJSON_AddNumberToObject(root, "spdif_errors", audio_output_get_write_errors());
  cJSON_AddNumberToObject(root, "spdif_dma_underruns", audio_output_get_underruns());
#ifdef CONFIG_SONY_AUDIO_PLAYER
  cJSON_AddNumberToObject(root, "diag_read_max_us", audio_output_diagnostic_max_us(0));
  cJSON_AddNumberToObject(root, "diag_read_slow", audio_output_diagnostic_slow_count(0));
  cJSON_AddNumberToObject(root, "diag_prepare_max_us", audio_output_diagnostic_max_us(1));
  cJSON_AddNumberToObject(root, "diag_prepare_slow", audio_output_diagnostic_slow_count(1));
  cJSON_AddNumberToObject(root, "diag_write_max_us", audio_output_diagnostic_max_us(2));
  cJSON_AddNumberToObject(root, "diag_write_slow", audio_output_diagnostic_slow_count(2));
  cJSON_AddNumberToObject(root, "diag_between_max_us", audio_output_diagnostic_max_us(3));
  cJSON_AddNumberToObject(root, "diag_between_slow", audio_output_diagnostic_slow_count(3));
  cJSON_AddNumberToObject(root, "diag_resample_max_us", audio_output_diagnostic_max_us(4));
  cJSON_AddNumberToObject(root, "diag_resample_over_6ms", audio_output_diagnostic_slow_count(4));
  cJSON_AddNumberToObject(root, "diag_work_max_us", audio_output_diagnostic_max_us(5));
  cJSON_AddNumberToObject(root, "diag_work_over_6ms", audio_output_diagnostic_slow_count(5));
  cJSON_AddBoolToObject(root, "startup_sound_ready", sony_startup_sound_ready());
  cJSON_AddNumberToObject(root, "startup_sound_starts", sony_startup_sound_starts());
  cJSON_AddNumberToObject(root, "startup_sound_frames", sony_startup_sound_frames());
#endif
  cJSON_AddNumberToObject(root, "internal_heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  cJSON_AddStringToObject(now_playing, "codec", remote_codec);
#else
  cJSON_AddStringToObject(now_playing, "codec", ap ? diagnostics.format.codec :
      (atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3 ? "MP3" :
       atomic_load(&codec) == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC ? "AAC" : ""));
#endif
  cJSON_AddNumberToObject(now_playing, "output_sample_rate", CONFIG_OUTPUT_SAMPLE_RATE_HZ);
  cJSON *airplay_status = cJSON_AddObjectToObject(root, "airplay");
  if (!airplay_status) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
  cJSON_AddNumberToObject(airplay_status, "stream_type", diagnostics.stream_type);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  cJSON_AddBoolToObject(airplay_status, "playing", ap && atomic_load(&decoding));
#else
  cJSON_AddBoolToObject(airplay_status, "playing", ap && audio_receiver_is_playing());
#endif
  cJSON_AddNumberToObject(airplay_status, "buffered_frames", diagnostics.buffered_frames);
  cJSON_AddNumberToObject(airplay_status, "gaps", diagnostics.gaps);
  cJSON_AddNumberToObject(airplay_status, "packets_received", diagnostics.stats.packets_received);
  cJSON_AddNumberToObject(airplay_status, "chunks_decoded", diagnostics.stats.packets_decoded);
  cJSON_AddNumberToObject(airplay_status, "packets_dropped", diagnostics.stats.packets_dropped);
  cJSON_AddNumberToObject(airplay_status, "decrypt_errors", diagnostics.stats.decrypt_errors);
  cJSON_AddNumberToObject(airplay_status, "decoder_errors", diagnostics.stats.decoder_errors);
  cJSON_AddNumberToObject(airplay_status, "packet_queue_overflows", diagnostics.stats.packet_queue_overflows);
  cJSON_AddNumberToObject(airplay_status, "buffer_underflows", diagnostics.stats.buffer_underruns);
  cJSON_AddNumberToObject(airplay_status, "buffer_overflows", diagnostics.stats.buffer_overruns);
  cJSON_AddNumberToObject(airplay_status, "late_frames", diagnostics.stats.late_frames);
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t result = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
  free(json);
  return result;
}

static esp_err_t select_handler(httpd_req_t *req) {
  char body[768];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t received = 0;
  while (received < req->content_len) {
    int n = httpd_req_recv(req, body + received, req->content_len - received);
    if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    received += n;
  }
  body[received] = 0;
  cJSON *json = cJSON_Parse(body);
  cJSON *id = cJSON_GetObjectItemCaseSensitive(json, "station");
  cJSON *url = cJSON_GetObjectItemCaseSensitive(json, "url");
  if (!cJSON_IsNumber(id) || id->valuedouble != id->valueint ||
      id->valueint < 0 || id->valueint > 4 ||
      (id->valueint == 4 && (!cJSON_IsString(url) || !valid_url(url->valuestring)))) {
    cJSON_Delete(json);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
        "Choose station 0-4; custom streams need a direct HTTP/HTTPS MP3 or AAC URL");
  }
  if (id->valueint == 4) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("radio", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
      err = nvs_set_str(nvs, "custom_url", url->valuestring);
      if (err == ESP_OK) err = nvs_commit(nvs);
      nvs_close(nvs);
    }
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Cannot save custom URL: %s", esp_err_to_name(err));
      cJSON_Delete(json);
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot save custom stream");
    }
  }
  xSemaphoreTake(lock, portMAX_DELAY);
  selected = id->valueint;
  if (selected == 4) strlcpy(custom_url, url->valuestring, sizeof(custom_url));
  selection_changed();
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  strlcpy(stream_url, selected == 4 ? custom_url : urls[selected], sizeof(stream_url));
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
  uint32_t selected_generation = atomic_load(&generation);
#endif
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  const char *selected_url = id->valueint == 4 ? url->valuestring : urls[id->valueint];
  const char *selected_name = id->valueint == 4 ? "Custom stream" : names[id->valueint];
  esp_err_t selection_err = sony_uart_select(selected_name, selected_url);
#endif
  xSemaphoreGive(lock);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  if (selection_err != ESP_OK) {
    cJSON_Delete(json);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot queue audio selection");
  }
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
  if (!atomic_load(&airplay)) sony_vfd_radio_search(selected_generation);
#endif
  cJSON_Delete(json);
  return status_handler(req);
}

static esp_err_t play_preset_handler(httpd_req_t *req) {
  char body[64];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t used = 0;
  while (used < req->content_len) {
    int n = httpd_req_recv(req, body + used, req->content_len - used);
    if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    used += n;
  }
  body[used] = 0;
  cJSON *json = cJSON_Parse(body);
  const cJSON *number = cJSON_GetObjectItemCaseSensitive(json, "number");
  if (!cJSON_IsNumber(number) || number->valuedouble != number->valueint ||
      number->valueint < 1 || number->valueint > 16) {
    cJSON_Delete(json);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Choose preset 1-16");
  }
  esp_err_t err = radio_select_preset(number->valueint);
  cJSON_Delete(json);
  if (err == ESP_ERR_NOT_FOUND)
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Preset is unassigned");
  if (err != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot select preset");
  return status_handler(req);
}

#ifdef CONFIG_SONY_MANUAL_CONTROLS
static esp_err_t sony_control_handler(httpd_req_t *req) {
  char body[128];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t received = 0;
  while (received < req->content_len) {
    int n = httpd_req_recv(req, body + received, req->content_len - received);
    if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    received += n;
  }
  body[received] = '\0';
  cJSON *json = cJSON_Parse(body);
  cJSON *action = cJSON_GetObjectItemCaseSensitive(json, "action");
  if (cJSON_IsString(action) &&
      strcmp(action->valuestring, "replay_captured_startup") == 0) {
    cJSON_Delete(json);
    esp_err_t err = sony_manual_controls_replay_startup();
    if (err == ESP_ERR_INVALID_STATE) {
      httpd_resp_set_status(req, "409 Conflict");
      return httpd_resp_sendstr(req, "Set INIT HIGH and both mutes LOW before replay");
    }
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Sony startup replay failed: %s", esp_err_to_name(err));
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Startup replay failed");
    }
    return status_handler(req);
  }
  cJSON *signal = cJSON_GetObjectItemCaseSensitive(json, "signal");
  cJSON *level = cJSON_GetObjectItemCaseSensitive(json, "level");
  if (!cJSON_IsString(signal) || !cJSON_IsNumber(level) ||
      level->valuedouble != level->valueint || level->valueint < 0 ||
      level->valueint > 1) {
    cJSON_Delete(json);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid signal or level");
  }
  esp_err_t err = sony_manual_controls_set(signal->valuestring, level->valueint);
  cJSON_Delete(json);
  if (err == ESP_ERR_INVALID_ARG)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown signal");
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Sony control failed: %s", esp_err_to_name(err));
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sony control failed");
  }
  return status_handler(req);
}
#endif

#ifdef CONFIG_SONY_AUDIO_PLAYER
#ifdef CONFIG_SONY_I2S_MIRROR
static esp_err_t pcm_diagnostic_handler(httpd_req_t *req) {
  if (req->method == HTTP_POST) {
    char body[64];
    if (!req->content_len || req->content_len >= sizeof(body))
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
    size_t received = 0;
    while (received < req->content_len) {
      int n = httpd_req_recv(req, body + received, req->content_len - received);
      if (n <= 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
      received += n;
    }
    body[received] = '\0';
    cJSON *json = cJSON_Parse(body);
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "mode");
    int max_mode = 2;
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
    max_mode = 3;
#endif
    if (!cJSON_IsNumber(mode) || mode->valuedouble != mode->valueint ||
        mode->valueint < 0 || mode->valueint > max_mode) {
      cJSON_Delete(json);
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 max_mode == 2 ? "Mode must be 0, 1 or 2" :
                                                 "Mode must be 0, 1, 2 or 3");
    }
    audio_output_set_pcm_diagnostic_mode(mode->valueint);
    cJSON_Delete(json);
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  int mode = audio_output_get_pcm_diagnostic_mode();
  return httpd_resp_sendstr(req, mode == 0 ? "{\"mode\":0}" :
                                    mode == 1 ? "{\"mode\":1}" :
                                    mode == 2 ? "{\"mode\":2}" : "{\"mode\":3}");
}
#endif

static esp_err_t audio_init_handler(httpd_req_t *req) {
  if (req->method == HTTP_POST) {
    char body[64];
    if (!req->content_len || req->content_len >= sizeof(body))
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
    size_t received = 0;
    while (received < req->content_len) {
      int n = httpd_req_recv(req, body + received, req->content_len - received);
      if (n <= 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
      received += n;
    }
    body[received] = '\0';
    cJSON *json = cJSON_Parse(body);
    cJSON *level = cJSON_GetObjectItemCaseSensitive(json, "level");
    if (!cJSON_IsNumber(level) || level->valuedouble != level->valueint ||
        level->valueint < 0 || level->valueint > 1) {
      cJSON_Delete(json);
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Level must be 0 or 1");
    }
    esp_err_t err = sony_audio_io_set_init(level->valueint == 1);
    cJSON_Delete(json);
    if (err != ESP_OK)
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "INIT command failed");
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, sony_audio_io_get_init()
                                    ? "{\"gpio\":7,\"level\":1}"
                                    : "{\"gpio\":7,\"level\":0}");
}

#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
static esp_err_t filter_replay_handler(httpd_req_t *req) {
  char body[64];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t received = 0;
  while (received < req->content_len) {
    int n = httpd_req_recv(req, body + received, req->content_len - received);
    if (n <= 0)
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    received += n;
  }
  body[received] = '\0';
  cJSON *json = cJSON_Parse(body);
  bool confirmed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "confirm_muted"));
  cJSON_Delete(json);
  if (!confirmed)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Confirm external audio is muted");
  esp_err_t err = sony_audio_io_replay_filter_startup();
  if (err == ESP_ERR_INVALID_STATE) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, "INIT must be HIGH and diagnostic initialized");
  }
  if (err != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Filter replay failed");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, "{\"replayed\":true,\"init_level\":1}");
}

static esp_err_t filter_word_handler(httpd_req_t *req) {
  char body[96];
  if (!req->content_len || req->content_len >= sizeof(body))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
  size_t received = 0;
  while (received < req->content_len) {
    int n = httpd_req_recv(req, body + received, req->content_len - received);
    if (n <= 0)
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
    received += n;
  }
  body[received] = '\0';
  cJSON *json = cJSON_Parse(body);
  cJSON *bits = cJSON_GetObjectItemCaseSensitive(json, "bits");
  cJSON *value = cJSON_GetObjectItemCaseSensitive(json, "value");
  if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "confirm_muted")) ||
      !cJSON_IsNumber(bits) || bits->valuedouble != bits->valueint ||
      (bits->valueint != 12 && bits->valueint != 16) ||
      !cJSON_IsNumber(value) || value->valuedouble != value->valueint ||
      (value->valueint != 0x200 && value->valueint != 0x400 &&
       !(bits->valueint == 16 && value->valueint == 0x442c))) {
    cJSON_Delete(json);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid or unconfirmed filter word");
  }
  esp_err_t err = sony_audio_io_test_filter_word(bits->valueint, value->valueint);
  cJSON_Delete(json);
  if (err == ESP_ERR_INVALID_STATE) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, "INIT must be HIGH and diagnostic initialized");
  }
  if (err != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Filter word failed");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, "{\"sent\":true,\"init_level\":1}");
}
#endif

static esp_err_t airplay_cancel_handler(httpd_req_t *req) {
  if (!rtsp_server_disconnect_client())
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No AirPlay session");
  httpd_resp_set_status(req, "202 Accepted");
  return httpd_resp_sendstr(req, "Disconnecting AirPlay");
}

static esp_err_t artwork_handler(httpd_req_t *req) {
  xSemaphoreTake(lock, portMAX_DELAY);
  size_t length = atomic_load(&airplay) ? artwork_length : 0;
  bool png = artwork_png;
  uint8_t *copy = length ? heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
  if (copy) memcpy(copy, artwork, length);
  xSemaphoreGive(lock);
  if (!length) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No artwork");
  if (!copy) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  httpd_resp_set_type(req, png ? "image/png" : "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t result = httpd_resp_send(req, (const char *)copy, length);
  free(copy);
  return result;
}
#endif

esp_err_t radio_register_http(httpd_handle_t server) {
  httpd_uri_t status = {.uri = "/api/radio", .method = HTTP_GET, .handler = status_handler};
  httpd_uri_t select = {.uri = "/api/radio", .method = HTTP_POST, .handler = select_handler};
  esp_err_t result = httpd_register_uri_handler(server, &status);
  if (result == ESP_OK) result = httpd_register_uri_handler(server, &select);
  if (result == ESP_OK) {
    httpd_uri_t play_preset = {.uri = "/api/radio/play-preset", .method = HTTP_POST,
                               .handler = play_preset_handler};
    result = httpd_register_uri_handler(server, &play_preset);
  }
#ifdef CONFIG_SONY_AUDIO_PLAYER
#ifdef CONFIG_SONY_I2S_MIRROR
  if (result == ESP_OK) {
    httpd_uri_t diagnostic = {.uri = "/api/audio/pcm-silence", .method = HTTP_GET,
                              .handler = pcm_diagnostic_handler};
    result = httpd_register_uri_handler(server, &diagnostic);
    diagnostic.method = HTTP_POST;
    if (result == ESP_OK) result = httpd_register_uri_handler(server, &diagnostic);
  }
#endif
  if (result == ESP_OK) {
    httpd_uri_t init = {.uri = "/api/audio/init", .method = HTTP_GET,
                        .handler = audio_init_handler};
    result = httpd_register_uri_handler(server, &init);
    init.method = HTTP_POST;
    if (result == ESP_OK) result = httpd_register_uri_handler(server, &init);
  }
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
  if (result == ESP_OK) {
    httpd_uri_t replay = {.uri = "/api/audio/filter-startup", .method = HTTP_POST,
                          .handler = filter_replay_handler};
    result = httpd_register_uri_handler(server, &replay);
  }
  if (result == ESP_OK) {
    httpd_uri_t word = {.uri = "/api/audio/filter-word", .method = HTTP_POST,
                        .handler = filter_word_handler};
    result = httpd_register_uri_handler(server, &word);
  }
#endif
  if (result == ESP_OK) {
    httpd_uri_t art = {.uri = "/api/radio/artwork", .method = HTTP_GET,
                       .handler = artwork_handler};
    result = httpd_register_uri_handler(server, &art);
  }
  if (result == ESP_OK) {
    httpd_uri_t cancel = {.uri = "/api/airplay/disconnect", .method = HTTP_POST,
                          .handler = airplay_cancel_handler};
    result = httpd_register_uri_handler(server, &cancel);
  }
#endif
  if (result == ESP_OK) {
    httpd_uri_t presets = {.uri = "/api/radio/presets", .method = HTTP_GET, .handler = presets_get_handler};
    result = httpd_register_uri_handler(server, &presets);
    presets.method = HTTP_POST;
    presets.handler = presets_post_handler;
    if (result == ESP_OK) result = httpd_register_uri_handler(server, &presets);
  }
#ifdef CONFIG_SONY_MANUAL_CONTROLS
  if (result == ESP_OK) {
    httpd_uri_t control = {.uri = "/api/sony-control", .method = HTTP_POST,
                           .handler = sony_control_handler};
    result = httpd_register_uri_handler(server, &control);
  }
#endif
  return result;
}

esp_err_t radio_init(void) {
  lock = xSemaphoreCreateMutex();
  preset_lock = xSemaphoreCreateMutex();
  if (!preset_lock) return ESP_ERR_NO_MEM;
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
  if (!lock) return ESP_ERR_NO_MEM;
  strlcpy(stream_url, urls[0], sizeof(stream_url));
  nvs_handle_t nvs;
  esp_err_t nvs_err = nvs_open("radio", NVS_READONLY, &nvs);
  if (nvs_err == ESP_OK) {
    size_t size = sizeof(custom_url);
    nvs_err = nvs_get_str(nvs, "custom_url", custom_url, &size);
    nvs_close(nvs);
  }
  if (nvs_err != ESP_OK && nvs_err != ESP_ERR_NVS_NOT_FOUND)
    return nvs_err;
  if (nvs_open("radio", NVS_READONLY, &nvs) == ESP_OK) {
    size_t size = sizeof(remembered_radio);
    if (nvs_get_blob(nvs, "last_station", &remembered_radio, &size) != ESP_OK ||
        size != sizeof(remembered_radio) ||
        !memchr(remembered_radio.name, 0, sizeof(remembered_radio.name)) ||
        !memchr(remembered_radio.url, 0, sizeof(remembered_radio.url)) ||
        !remembered_radio.name[0] || !valid_url(remembered_radio.url))
      memset(&remembered_radio, 0, sizeof(remembered_radio));
    nvs_close(nvs);
  }
  if (remembered_radio.name[0]) {
    selected = 5;
    strlcpy(preset_name, remembered_radio.name, sizeof(preset_name));
    strlcpy(preset_url, remembered_radio.url, sizeof(preset_url));
    strlcpy(stream_url, preset_url, sizeof(stream_url));
  }
  radio_remote_disconnected();
  esp_err_t select_err = selected == 5 ?
      sony_uart_select(preset_name, preset_url) : sony_uart_select(names[0], urls[0]);
  if (select_err != ESP_OK) return select_err;
  return xTaskCreatePinnedToCore(display_task, "radio_vfd", 8192, NULL, 2,
                                 NULL, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
#else
  /* Stream buffers use task notification index 0 internally. */
  fetch_start = xSemaphoreCreateBinary();
  if (!lock || !fetch_start) return ESP_ERR_NO_MEM;
  uint8_t *storage = heap_caps_malloc(COMPRESSED_BYTES + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!storage) return ESP_ERR_NO_MEM;
  compressed = xStreamBufferCreateStatic(COMPRESSED_BYTES + 1, 1, storage, &compressed_control);
  pcm_queue = xRingbufferCreateWithCaps(PCM_BYTES, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
  if (!compressed || !pcm_queue) return ESP_ERR_NO_MEM;
  nvs_handle_t nvs;
  esp_err_t err = nvs_open("radio", NVS_READONLY, &nvs);
  if (err == ESP_OK) {
    size_t size = sizeof(custom_url);
    err = nvs_get_str(nvs, "custom_url", custom_url, &size);
    nvs_close(nvs);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND)
      ESP_LOGE(TAG, "Cannot load custom URL: %s", esp_err_to_name(err));
  } else if (err != ESP_ERR_NVS_NOT_FOUND) return err;
  if (esp_audio_dec_register_default() != ESP_AUDIO_ERR_OK ||
      esp_audio_simple_dec_register_default() != ESP_AUDIO_ERR_OK) return ESP_FAIL;
  if (rtsp_events_register(airplay_event, NULL) != 0) return ESP_FAIL;
  /* HTTP callbacks nest normalization below the stream task's audio buffers. */
  if (xTaskCreatePinnedToCore(fetch_task, "radio_net", 12288, NULL, 3,
                             NULL, 0) != pdPASS ||
      xTaskCreatePinnedToCore(decode_task, "radio_dec", 8192, NULL, 4,
                             NULL, RADIO_DECODE_CORE) != pdPASS) return ESP_ERR_NO_MEM;
#ifdef CONFIG_SONY_SCREEN_BENCH
  if (xTaskCreatePinnedToCore(display_task, "radio_vfd", 8192, NULL, 2,
                             NULL, 0) != pdPASS) return ESP_ERR_NO_MEM;
#endif
  return ESP_OK;
#endif
}
