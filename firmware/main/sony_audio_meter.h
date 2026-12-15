#pragma once
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint8_t levels[22];
  uint32_t rms[2], peak[2], held[2];
} sony_audio_meter_snapshot_t;

esp_err_t sony_audio_meter_init(void);
void sony_audio_meter_mode(unsigned mode);
void sony_audio_meter_write(const int16_t *samples, size_t frames, uint32_t generation);
void sony_audio_meter_snapshot(sony_audio_meter_snapshot_t *snapshot);
