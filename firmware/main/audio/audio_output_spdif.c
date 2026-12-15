#include "audio_output.h"
#include "audio_receiver.h"
#include "audio_resample.h"
#include "radio.h"
#include "spdif_encoder.h"
#include "led.h"
#include "rtsp_server.h"
#ifdef CONFIG_SONY_I2S_MIRROR
#include "sony_pcm_resample.h"
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
#include "sony_spectrum.h"
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
#include "sony_audio_meter.h"
#include "sony_audio_io.h"
#include "sony_startup_sound.h"
#endif
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/task.h"
#ifdef CONFIG_SONY_I2S_MIRROR
#include "freertos/queue.h"
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define TAG "audio_spdif"
#define OUTPUT_RATE CONFIG_OUTPUT_SAMPLE_RATE_HZ
#define FRAME_SAMPLES 352
#define MAX_OUTPUT_FRAMES 600
#define DMA_FRAMES 384
#define DMA_COUNT 12

_Static_assert(OUTPUT_RATE == 48000, "Radio S/PDIF encoder requires 48 kHz output");

static i2s_chan_handle_t tx;
#ifdef CONFIG_SONY_I2S_MIRROR
static i2s_chan_handle_t pcm_tx;
static atomic_uint pcm_write_errors;
static atomic_uint pcm_queue_drops;
static atomic_uint pcm_dma_errors;
static atomic_uint pcm_resample_errors;
static atomic_uint pcm_reset_errors;
static atomic_int pcm_diagnostic_mode;
#ifdef CONFIG_SONY_AUDIO_PLAYER
static atomic_bool pcm_analog_enabled;
static atomic_uint diagnostic_max_us[6], diagnostic_slow_count[6];

static void diagnostic_duration(unsigned stage, int64_t start_us) {
  int64_t elapsed = esp_timer_get_time() - start_us;
  unsigned duration = elapsed > UINT32_MAX ? UINT32_MAX : (unsigned)elapsed;
  if (duration > atomic_load(&diagnostic_max_us[stage]))
    atomic_store(&diagnostic_max_us[stage], duration);
  if (duration > (stage >= 4 ? 6000 : 20000))
    atomic_fetch_add(&diagnostic_slow_count[stage], 1);
}
#endif
static atomic_uint pcm_generation;
typedef struct {
  uint32_t generation;
  size_t frames;
  int16_t samples[SONY_PCM_INPUT_BLOCK * 2];
} pcm_block_t;
static QueueHandle_t pcm_queue;
#endif
static TaskHandle_t playback_handle;
static atomic_bool flush_requested;
static atomic_bool stopping;
static atomic_int requested_rate = 44100;
static atomic_uint write_errors;
static uint32_t sent_frames;
static portMUX_TYPE cursor_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t submitted_frames;
static uint32_t lost_frames;
static atomic_uint dma_underruns;
static spdif_encoder_t encoder;

static bool IRAM_ATTR spdif_on_sent(i2s_chan_handle_t handle,
                                    i2s_event_data_t *event, void *context) {
  (void)handle;
  (void)context;
  if (event) {
    portENTER_CRITICAL_ISR(&cursor_lock);
    sent_frames += event->size / 16;
    portEXIT_CRITICAL_ISR(&cursor_lock);
  }
  return false;
}

static void output_cursor_reset(void) {
  portENTER_CRITICAL(&cursor_lock);
  sent_frames = 0;
  portEXIT_CRITICAL(&cursor_lock);
  submitted_frames = 0;
  lost_frames = 0;
}

// Sole writer: playback task, between DMA writes. Differences stay ring-sized,
// so 32-bit modulo counters remain valid across long-running frame wraparound.
static uint32_t output_queued_frames(void) {
  portENTER_CRITICAL(&cursor_lock);
  uint32_t sent = sent_frames;
  portEXIT_CRITICAL(&cursor_lock);
  int32_t queued = (int32_t)(submitted_frames + lost_frames - sent);
  if (queued < 0) {
    uint32_t missing = (uint32_t)(-(int64_t)queued);
    lost_frames += missing;
    atomic_fetch_add(&dma_underruns, 1);
    queued = 0;
  }
  uint32_t ring = DMA_COUNT * (DMA_FRAMES / 2);
  uint32_t frames = (uint32_t)queued > ring ? ring : (uint32_t)queued;
  return frames;
}

#ifdef CONFIG_SONY_I2S_MIRROR
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
static void pcm_invert_sign_bits(int16_t *samples, size_t count) {
  for (size_t i = 0; i < count; ++i)
    samples[i] = samples[i] < 0 ? (int16_t)(samples[i] + 32768)
                                : (int16_t)(samples[i] - 32768);
}
#endif

static int pcm_effective_mode(void) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
  if (!atomic_load(&pcm_analog_enabled)) return 1;
#endif
  return atomic_load(&pcm_diagnostic_mode);
}

static void pcm_mirror_task(void *unused) {
  (void)unused;
  pcm_block_t block;
  uint32_t generation = atomic_load(&pcm_generation);
  int previous_mode = 0;
  unsigned silence_phase = 0;
  for (;;) {
    if (xQueueReceive(pcm_queue, &block, portMAX_DELAY) != pdTRUE) continue;
    uint32_t current = atomic_load(&pcm_generation);
    if (block.generation != current) continue;
    if (generation != current) {
      if (i2s_channel_disable(pcm_tx) != ESP_OK ||
          i2s_channel_enable(pcm_tx) != ESP_OK) {
        atomic_fetch_add(&pcm_write_errors, 1);
        atomic_fetch_add(&pcm_reset_errors, 1);
      }
      sony_pcm_resample_reset();
      silence_phase = 0;
      generation = current;
    }
    int16_t pcm_converted[SONY_PCM_OUTPUT_BLOCK * 2];
    size_t converted_frames = 0;
    int mode = pcm_effective_mode();
    if (mode != previous_mode) {
      sony_pcm_resample_reset();
      silence_phase = 0;
      previous_mode = mode;
    }
    bool converted;
    if (mode == 1) {
      silence_phase += block.frames * 2;
      converted_frames = silence_phase / 3;
      silence_phase %= 3;
      memset(pcm_converted, 0, converted_frames * 2 * sizeof(*pcm_converted));
      converted = true;
    } else {
      converted = sony_pcm_resample_process(block.samples, block.frames,
                                            pcm_converted, &converted_frames);
      if (mode == 2 && converted)
        memset(pcm_converted, 0, converted_frames * 2 * sizeof(*pcm_converted));
    }
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
    if (mode == 3 && converted)
      pcm_invert_sign_bits(pcm_converted, converted_frames * 2);
#endif
    size_t pcm_written = 0;
    size_t pcm_bytes = converted_frames * 2 * sizeof(*pcm_converted);
    esp_err_t pcm_err = !converted ? ESP_FAIL : pcm_bytes
        ? i2s_channel_write(pcm_tx, pcm_converted, pcm_bytes, &pcm_written, 100)
        : ESP_OK;
    if (!converted || pcm_err != ESP_OK || pcm_written != pcm_bytes) {
      atomic_fetch_add(&pcm_write_errors, 1);
      if (!converted) atomic_fetch_add(&pcm_resample_errors, 1);
      else atomic_fetch_add(&pcm_dma_errors, 1);
    }
  }
}
#endif

static esp_err_t spdif_write(const int16_t *pcm, size_t frames) {
  uint32_t words[96 * 4];
  for (size_t offset = 0; offset < frames;) {
    size_t count = frames - offset;
    if (count > 96) count = 96;
#ifdef CONFIG_SONY_I2S_MIRROR
    pcm_block_t block = {.generation = atomic_load(&pcm_generation), .frames = count};
    memcpy(block.samples, pcm + offset * 2, count * 2 * sizeof(*pcm));
    if (xQueueSend(pcm_queue, &block, 0) != pdTRUE) {
      atomic_fetch_add(&pcm_write_errors, 1);
      atomic_fetch_add(&pcm_queue_drops, 1);
    }
#endif
    for (size_t i = 0; i < count; ++i)
      spdif_encode(&encoder, pcm[(offset + i) * 2], pcm[(offset + i) * 2 + 1],
                   words + i * 4);
    size_t written = 0;
    esp_err_t err = i2s_channel_write(tx, words, count * 16, &written, 100);
    submitted_frames += written / 16;
    if (err != ESP_OK || written != count * 16) {
      atomic_fetch_add(&write_errors, 1);
      ESP_LOGE(TAG, "DMA write failed: %s (%u/%u)", esp_err_to_name(err),
               (unsigned)written, (unsigned)(count * 16));
      return err == ESP_OK ? ESP_FAIL : err;
    }
    offset += count;
  }
  return ESP_OK;
}

#if defined(CONFIG_SONY_AUDIO_PLAYER) && defined(CONFIG_SONY_I2S_MIRROR) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)
static esp_err_t pcm_startup_filter(int16_t *pcm) {
  if (sony_audio_io_filter_ready()) return ESP_OK;
  memset(pcm, 0, FRAME_SAMPLES * 4);
  unsigned pcm_errors = atomic_load(&pcm_write_errors);
  esp_err_t err = ESP_OK;
  for (unsigned i = 0; i < (2 * OUTPUT_RATE) / FRAME_SAMPLES && err == ESP_OK; ++i)
    err = spdif_write(pcm, FRAME_SAMPLES);
  if (err == ESP_OK) err = sony_audio_io_set_init(true);
  for (unsigned i = 0; i < OUTPUT_RATE / FRAME_SAMPLES && err == ESP_OK; ++i)
    err = spdif_write(pcm, FRAME_SAMPLES);
  if (err == ESP_OK && atomic_load(&pcm_write_errors) != pcm_errors) err = ESP_FAIL;
  if (err == ESP_OK) err = sony_audio_io_start_filter();
  if (err != ESP_OK) (void)sony_audio_io_set_init(false);
  return err;
}
#endif

static void playback_task(void *unused) {
  (void)unused;
  int16_t *pcm = malloc((FRAME_SAMPLES + 1) * 4);
  int16_t *output = malloc(MAX_OUTPUT_FRAMES * 4);
  if (!pcm || !output) {
    ESP_LOGE(TAG, "Cannot allocate playback buffers");
    free(pcm);
    free(output);
    playback_handle = NULL;
    vTaskDelete(NULL);
    return;
  }
#if defined(CONFIG_SONY_AUDIO_PLAYER) && defined(CONFIG_SONY_I2S_MIRROR) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)
  esp_err_t startup_err = pcm_startup_filter(pcm);
  if (startup_err != ESP_OK) {
    ESP_LOGE(TAG, "Sony filter startup failed: %s", esp_err_to_name(startup_err));
    free(pcm);
    free(output);
    playback_handle = NULL;
    vTaskDelete(NULL);
    return;
  }
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
  sony_startup_sound_output_ready(true);
#endif
  bool previous_airplay = false;
  uint32_t rate = 0;
  uint32_t generation = 0;
  int64_t last_audio_us = 0;
#ifdef CONFIG_SONY_AUDIO_PLAYER
  int64_t diagnostic_previous_end = 0;
#endif
  int32_t gain = 32768;
  while (!atomic_load(&stopping)) {
    bool ap = radio_airplay_active();
    uint32_t next_generation = radio_generation();
    if (ap != previous_airplay || generation != next_generation ||
        atomic_exchange(&flush_requested, false)) {
      ESP_ERROR_CHECK(i2s_channel_disable(tx));
#ifdef CONFIG_SONY_I2S_MIRROR
      atomic_fetch_add(&pcm_generation, 1);
#endif
      output_cursor_reset();
      memset(&encoder, 0, sizeof(encoder));
      ESP_ERROR_CHECK(i2s_channel_enable(tx));
      audio_resample_reset();
      rate = 0;
      previous_airplay = ap;
      generation = next_generation;
#ifdef CONFIG_SONY_AUDIO_PLAYER
      for (unsigned i = 0; i < 6; ++i) {
        atomic_store(&diagnostic_max_us[i], 0);
        atomic_store(&diagnostic_slow_count[i], 0);
      }
      diagnostic_previous_end = 0;
#endif
    }
    uint32_t source_rate = atomic_load(&requested_rate);
    size_t frames;
#ifdef CONFIG_SONY_AUDIO_PLAYER
    int64_t diagnostic_start = esp_timer_get_time();
    int64_t diagnostic_work_start = diagnostic_start;
    if (ap && diagnostic_previous_end)
      diagnostic_duration(3, diagnostic_previous_end);
#endif
    frames = ap ? audio_receiver_read(pcm, FRAME_SAMPLES + 1) :
                  radio_read(pcm, FRAME_SAMPLES, &source_rate);
#ifdef CONFIG_SONY_AUDIO_PLAYER
    if (ap) diagnostic_duration(0, diagnostic_start);
    diagnostic_start = esp_timer_get_time();
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
    if (radio_audio_in_standby())
      frames = 0;
#endif
    int16_t *data = pcm;
    if (frames) {
      if (source_rate != rate) {
        if (!audio_resample_init(source_rate, OUTPUT_RATE, 2)) {
          ESP_LOGE(TAG, "Cannot configure %lu Hz resampling", (unsigned long)source_rate);
          frames = 0;
        } else rate = source_rate;
      }
      if (frames && audio_resample_is_active()) {
#ifdef CONFIG_SONY_AUDIO_PLAYER
        int64_t diagnostic_resample_start = esp_timer_get_time();
#endif
        frames = audio_resample_process(pcm, frames, output, MAX_OUTPUT_FRAMES);
#ifdef CONFIG_SONY_AUDIO_PLAYER
        if (ap) diagnostic_duration(4, diagnostic_resample_start);
#endif
        data = output;
      }
      if (ap) {
        int32_t target = airplay_get_volume_q15();
        for (size_t i = 0; i < frames; ++i) {
          int32_t delta = target - gain;
          if (delta) gain += delta / 256 ? delta / 256 : (delta > 0 ? 1 : -1);
          data[i * 2] = (int32_t)data[i * 2] * gain >> 15;
          data[i * 2 + 1] = (int32_t)data[i * 2 + 1] * gain >> 15;
        }
      } else gain = 32768;
    }
    int64_t now_us = esp_timer_get_time();
    if (frames && (!ap || audio_receiver_is_playing())) last_audio_us = now_us;
    led_set_playing(last_audio_us != 0 && now_us - last_audio_us < 250000);
    if (!frames) {
      memset(pcm, 0, FRAME_SAMPLES * 4);
      data = pcm;
      frames = FRAME_SAMPLES;
    }
    uint32_t queued_frames = output_queued_frames();
#ifdef CONFIG_SONY_AUDIO_PLAYER
    int64_t output_us = now_us + (int64_t)queued_frames * 1000000 / OUTPUT_RATE;
    (void)sony_startup_sound_render(data, frames, output_us, radio_audio_in_standby());
#else
    (void)queued_frames;
#endif
#ifdef CONFIG_SONY_SCREEN_BENCH
    sony_spectrum_write(data, frames, generation);
#endif
#ifdef CONFIG_SONY_AUDIO_PLAYER
    sony_audio_meter_write(data, frames, generation);
    if (ap) diagnostic_duration(1, diagnostic_start);
    if (ap) diagnostic_duration(5, diagnostic_work_start);
    diagnostic_start = esp_timer_get_time();
#endif
    esp_err_t write_err = spdif_write(data, frames);
#ifdef CONFIG_SONY_AUDIO_PLAYER
    if (ap) diagnostic_duration(2, diagnostic_start);
    diagnostic_previous_end = esp_timer_get_time();
#endif
    if (write_err != ESP_OK)
      vTaskDelay(pdMS_TO_TICKS(10));
  }
  free(pcm);
  free(output);
#ifdef CONFIG_SONY_AUDIO_PLAYER
  sony_startup_sound_output_ready(false);
#endif
  led_set_playing(false);
  playback_handle = NULL;
  vTaskDelete(NULL);
}

esp_err_t audio_output_init(void) {
#ifdef CONFIG_SONY_I2S_MIRROR
  ESP_RETURN_ON_FALSE(sony_pcm_resample_init(), ESP_ERR_NO_MEM, TAG,
                      "PCM resampler allocation");
  i2s_chan_config_t pcm_channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  pcm_channel.dma_desc_num = DMA_COUNT;
  pcm_channel.dma_frame_num = DMA_FRAMES / 2;
  pcm_channel.auto_clear = true;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&pcm_channel, &pcm_tx, NULL), TAG,
                      "PCM I2S allocation");
  i2s_std_config_t pcm_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SONY_PCM_RATE),
#if (defined(CONFIG_SONY_AUDIO_PLAYER) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)) || defined(CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED)
      .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                 I2S_SLOT_MODE_STEREO),
#else
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                     I2S_SLOT_MODE_STEREO),
#endif
      .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = CONFIG_I2S_BCK_IO,
                   .ws = CONFIG_I2S_WS_IO, .dout = CONFIG_I2S_DO_IO,
                   .din = I2S_GPIO_UNUSED}};
  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(pcm_tx, &pcm_cfg), TAG,
                      "PCM I2S configuration");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(pcm_tx), TAG, "PCM I2S enable");
  pcm_queue = xQueueCreate(32, sizeof(pcm_block_t));
  ESP_RETURN_ON_FALSE(pcm_queue, ESP_ERR_NO_MEM, TAG, "PCM queue allocation");
  // Keep the mirror ahead of bursty AirPlay decoding; it blocks on PCM DMA.
  if (xTaskCreatePinnedToCore(pcm_mirror_task, "sony_pcm", 4096, NULL,
#ifdef CONFIG_SONY_AUDIO_PLAYER
                              9,
#else
                              5,
#endif
                              NULL, 0) != pdPASS) {
    vQueueDelete(pcm_queue);
    pcm_queue = NULL;
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "%d Hz stereo %s PCM: BCK=%d LRCK=%d DATA=%d", SONY_PCM_RATE,
#if (defined(CONFIG_SONY_AUDIO_PLAYER) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)) || defined(CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED)
           "left-justified",
#else
           "Philips I2S",
#endif
           CONFIG_I2S_BCK_IO, CONFIG_I2S_WS_IO, CONFIG_I2S_DO_IO);
#endif
  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  channel.dma_desc_num = DMA_COUNT;
  channel.dma_frame_num = DMA_FRAMES;
  channel.auto_clear = true;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &tx, NULL), TAG, "I2S allocation");
  i2s_std_config_t cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(OUTPUT_RATE * 2),
      .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
      .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = I2S_GPIO_UNUSED,
                   .ws = I2S_GPIO_UNUSED, .dout = CONFIG_SPDIF_DO_IO,
                   .din = I2S_GPIO_UNUSED}};
  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &cfg), TAG, "I2S configuration");
  i2s_event_callbacks_t callbacks = {.on_sent = spdif_on_sent};
  ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(tx, &callbacks, NULL),
                      TAG, "I2S completion callback");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "I2S enable");
#ifdef CONFIG_SONY_AUDIO_PLAYER
  ESP_RETURN_ON_ERROR(sony_audio_io_enable(), TAG, "Sony audio buffers");
#endif
  ESP_LOGI(TAG, "48 kHz S/PDIF output on GPIO%d", CONFIG_SPDIF_DO_IO);
  return ESP_OK;
}

void audio_output_start(void) {
  if (playback_handle) return;
  atomic_store(&stopping, false);
  if (xTaskCreatePinnedToCore(playback_task, "spdif_play", 6144, NULL,
                             AUDIO_PLAYBACK_TASK_PRIORITY, &playback_handle, 1) != pdPASS)
    ESP_LOGE(TAG, "Cannot start S/PDIF playback task");
}

void audio_output_stop(void) {
  atomic_store(&stopping, true);
  while (playback_handle) vTaskDelay(pdMS_TO_TICKS(10));
}

void audio_output_flush(void) { atomic_store(&flush_requested, true); }
void audio_output_set_source_rate(int rate) {
  if (rate > 0) atomic_store(&requested_rate, rate);
}
void audio_output_set_sample_rate(uint32_t rate) {
  // The physical output is fixed at 48 kHz; source audio is resampled.
  audio_output_set_source_rate(rate);
}
esp_err_t audio_output_write(const void *data, size_t bytes, TickType_t wait) {
  (void)wait;
  if (playback_handle) return ESP_ERR_INVALID_STATE;
  if (bytes % 4) return ESP_ERR_INVALID_SIZE;
  return spdif_write(data, bytes / 4);
}
uint32_t audio_output_get_hardware_latency_us(void) {
  return DMA_COUNT * (DMA_FRAMES / 2) * 1000000UL / OUTPUT_RATE;
}
bool audio_output_get_pipeline_us(int64_t *now_us, uint32_t *pipeline_us) {
  if (!now_us || !pipeline_us) return false;
  uint32_t queued = output_queued_frames();
  *now_us = esp_timer_get_time();
  *pipeline_us = queued * 1000000UL / OUTPUT_RATE;
  return true;
}
uint32_t audio_output_get_underruns(void) { return atomic_load(&dma_underruns); }
uint32_t audio_output_get_write_errors(void) { return atomic_load(&write_errors); }
#ifdef CONFIG_SONY_I2S_MIRROR
uint32_t audio_output_get_i2s_write_errors(void) { return atomic_load(&pcm_write_errors); }
uint32_t audio_output_get_i2s_queue_drops(void) { return atomic_load(&pcm_queue_drops); }
uint32_t audio_output_get_i2s_dma_errors(void) { return atomic_load(&pcm_dma_errors); }
uint32_t audio_output_get_i2s_resample_errors(void) { return atomic_load(&pcm_resample_errors); }
uint32_t audio_output_get_i2s_reset_errors(void) { return atomic_load(&pcm_reset_errors); }
#ifdef CONFIG_SONY_AUDIO_PLAYER
void audio_output_set_analog_enabled(bool enabled) {
  atomic_store(&pcm_analog_enabled, enabled);
}
bool audio_output_get_analog_enabled(void) {
  return atomic_load(&pcm_analog_enabled);
}
uint32_t audio_output_diagnostic_max_us(unsigned stage) {
  return stage < 6 ? atomic_load(&diagnostic_max_us[stage]) : 0;
}
uint32_t audio_output_diagnostic_slow_count(unsigned stage) {
  return stage < 6 ? atomic_load(&diagnostic_slow_count[stage]) : 0;
}
#endif
void audio_output_set_pcm_diagnostic_mode(int mode) {
  atomic_store(&pcm_diagnostic_mode, mode);
}
int audio_output_get_pcm_diagnostic_mode(void) {
  return atomic_load(&pcm_diagnostic_mode);
}
#endif
