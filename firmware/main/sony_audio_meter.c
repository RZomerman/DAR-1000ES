#include "sony_audio_meter.h"
#include "sony_spectrum_dsp.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static StreamBufferHandle_t input;
static StaticStreamBuffer_t input_control;
static sony_spectrum_dsp_t *dsp;
static int16_t *history;
static atomic_uint mode, epoch, source_generation;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static sony_audio_meter_snapshot_t latest;

static void reset(sony_vu_state_t *vu) {
  sony_vu_reset(vu);
  sony_spectrum_dsp_reset(dsp);
  portENTER_CRITICAL(&lock);
  memset(&latest, 0, sizeof(latest));
  portEXIT_CRITICAL(&lock);
}

static void meter_task(void *unused) {
  (void)unused;
  int16_t chunk[512];
  sony_vu_state_t vu;
  unsigned current_epoch = 0;
  size_t cursor = 0, filled = 0;
  int64_t last_input = 0, last_analysis = 0;
  sony_vu_reset(&vu);
  for (;;) {
    unsigned active = atomic_load(&mode), next_epoch = atomic_load(&epoch);
    if (current_epoch != next_epoch) {
      while (xStreamBufferReceive(input, chunk, sizeof(chunk), 0)) {}
      cursor = filled = 0;
      last_input = last_analysis = 0;
      reset(&vu);
      current_epoch = next_epoch;
    }
    size_t bytes = active ? xStreamBufferReceive(input, chunk, sizeof(chunk),
                                                 pdMS_TO_TICKS(20)) : 0;
    if (bytes) {
      size_t frames = bytes / 4;
      last_input = esp_timer_get_time();
      if (active == 1) {
        size_t first = SONY_SPECTRUM_SIZE - cursor;
        if (first > frames) first = frames;
        memcpy(history + cursor * 2, chunk, first * 4);
        memcpy(history, chunk + first * 2, (frames - first) * 4);
        cursor = (cursor + frames) % SONY_SPECTRUM_SIZE;
        filled += frames;
        if (filled > SONY_SPECTRUM_SIZE) filled = SONY_SPECTRUM_SIZE;
        if (filled == SONY_SPECTRUM_SIZE && last_input - last_analysis >= 100000) {
          uint8_t levels[22];
          last_analysis = last_input;
          sony_spectrum_analyze(dsp, history, cursor, levels);
          if (current_epoch == atomic_load(&epoch)) {
            portENTER_CRITICAL(&lock);
            memcpy(latest.levels, levels, sizeof(levels));
            portEXIT_CRITICAL(&lock);
          }
        }
      } else {
        uint32_t rms[2], peak[2], held[2];
        if (sony_vu_analyze(&vu, chunk, frames, rms, peak, held) &&
            current_epoch == atomic_load(&epoch)) {
          portENTER_CRITICAL(&lock);
          memcpy(latest.rms, rms, sizeof(rms));
          memcpy(latest.peak, peak, sizeof(peak));
          memcpy(latest.held, held, sizeof(held));
          portEXIT_CRITICAL(&lock);
        }
      }
    } else if (last_input && esp_timer_get_time() - last_input > 250000) {
      reset(&vu);
      cursor = filled = 0;
      last_input = 0;
    }
    if (!active) vTaskDelay(pdMS_TO_TICKS(100));
  }
}

esp_err_t sony_audio_meter_init(void) {
  dsp = heap_caps_malloc(sizeof(*dsp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  history = heap_caps_malloc(SONY_SPECTRUM_SIZE * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t *storage = heap_caps_malloc(SONY_SPECTRUM_SIZE * 8 + 1,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!dsp || !history || !storage) {
    free(dsp); free(history); free(storage);
    return ESP_ERR_NO_MEM;
  }
  input = xStreamBufferCreateStatic(SONY_SPECTRUM_SIZE * 8 + 1, 4, storage, &input_control);
  if (!input) {
    free(dsp); free(history); free(storage);
    return ESP_ERR_NO_MEM;
  }
  sony_spectrum_dsp_init(dsp);
  if (xTaskCreatePinnedToCore(meter_task, "audio_meter", 8192, NULL, 1, NULL, 0) != pdPASS)
    return ESP_ERR_NO_MEM;
  return ESP_OK;
}

void sony_audio_meter_mode(unsigned next) {
  if (next > 2) next = 0;
  if (atomic_exchange(&mode, next) != next) {
    atomic_fetch_add(&epoch, 1);
    portENTER_CRITICAL(&lock);
    memset(&latest, 0, sizeof(latest));
    portEXIT_CRITICAL(&lock);
  }
}

void sony_audio_meter_write(const int16_t *samples, size_t frames, uint32_t generation) {
  if (!atomic_load(&mode) || !frames) return;
  if (atomic_exchange(&source_generation, generation) != generation)
    atomic_fetch_add(&epoch, 1);
  if (xStreamBufferSend(input, samples, frames * 4, 0) != frames * 4)
    atomic_fetch_add(&epoch, 1);
}

void sony_audio_meter_snapshot(sony_audio_meter_snapshot_t *snapshot) {
  portENTER_CRITICAL(&lock);
  *snapshot = latest;
  portEXIT_CRITICAL(&lock);
}
