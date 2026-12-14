#include "sony_startup_sound.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "mbedtls/sha256.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SOUND_RATE = 48000, SOUND_FRAMES = 300000, SOUND_BYTES = 1200000 };
static const uint8_t expected_hash[32] = {
    0x56, 0x07, 0xc6, 0x95, 0x40, 0xd0, 0x5d, 0xa0,
    0xa6, 0xd5, 0xe6, 0xce, 0xed, 0xc9, 0xcf, 0x1a,
    0x65, 0x45, 0xd5, 0xc1, 0xdc, 0xbb, 0x84, 0x5e,
    0xa8, 0x70, 0x82, 0xdb, 0xc6, 0x4f, 0xa0, 0x87};
static _Atomic(int16_t *) samples;
static atomic_bool output_ready;
static atomic_uint sound_starts, sound_frames;
static portMUX_TYPE sound_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t sound_token;
static bool prepared, started, cancelled;
static int64_t prepare_deadline, last_keepalive, sound_start;

void sony_startup_sound_init(void) {
  FILE *file = fopen("/spiffs/startup.pcm", "rb");
  if (!file) {
    ESP_LOGW("startup_sound", "Startup sound is not installed");
    return;
  }
  int16_t *buffer = heap_caps_malloc(SOUND_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t hash[32];
  bool ok = buffer && fread(buffer, 1, SOUND_BYTES, file) == SOUND_BYTES &&
            fgetc(file) == EOF &&
            mbedtls_sha256((const unsigned char *)buffer, SOUND_BYTES, hash, 0) == 0 &&
            !memcmp(hash, expected_hash, sizeof(hash));
  fclose(file);
  if (!ok) {
    free(buffer);
    ESP_LOGE("startup_sound", "Startup sound invalid or out of memory");
    return;
  }
  atomic_store(&samples, buffer);
}

void sony_startup_sound_output_ready(bool ready) {
  atomic_store(&output_ready, ready);
}

bool sony_startup_sound_ready(void) {
  return atomic_load(&samples) && atomic_load(&output_ready);
}

uint32_t sony_startup_sound_starts(void) { return atomic_load(&sound_starts); }
uint32_t sony_startup_sound_frames(void) { return atomic_load(&sound_frames); }

void sony_startup_sound_prepare(uint32_t token, int64_t now_us) {
  portENTER_CRITICAL(&sound_lock);
  if (token != sound_token || (!prepared && !started && !cancelled)) {
    sound_token = token;
    prepared = true;
    started = cancelled = false;
    prepare_deadline = now_us + 11000000;
  }
  if (prepared && token == sound_token)
    last_keepalive = now_us;
  portEXIT_CRITICAL(&sound_lock);
}

bool sony_startup_sound_start(uint32_t token, int64_t start_us) {
  if (!sony_startup_sound_ready())
    return false;
  portENTER_CRITICAL(&sound_lock);
  bool accepted = prepared && !cancelled && token == sound_token;
  if (accepted && !started) {
    started = true;
    sound_start = start_us;
    atomic_fetch_add(&sound_starts, 1);
  }
  portEXIT_CRITICAL(&sound_lock);
  return accepted;
}

void sony_startup_sound_cancel(uint32_t token) {
  portENTER_CRITICAL(&sound_lock);
  if (token == sound_token) {
    prepared = started = false;
    cancelled = true;
  }
  portEXIT_CRITICAL(&sound_lock);
}

bool sony_startup_sound_render(int16_t *pcm, size_t frames,
                               int64_t output_us, bool standby) {
  if (!pcm)
    return false;
  portENTER_CRITICAL(&sound_lock);
  if (standby || (prepared && output_us - last_keepalive >= 3000000) ||
      (prepared && !started && output_us >= prepare_deadline) ||
      (started && output_us >= sound_start + 6250000)) {
    prepared = started = false;
    cancelled = true;
  }
  bool override = prepared && !cancelled;
  bool playing = started;
  int64_t start = sound_start;
  portEXIT_CRITICAL(&sound_lock);
  if (!override)
    return false;
  memset(pcm, 0, frames * 2 * sizeof(*pcm));
  int16_t *sound = atomic_load(&samples);
  if (playing && sound) {
    int64_t first = (output_us - start) * SOUND_RATE / 1000000;
    size_t skip = first < 0 ? (size_t)-first : 0;
    if (skip < frames) {
      size_t offset = first > 0 ? (size_t)first : 0;
      if (offset < SOUND_FRAMES) {
        size_t count = frames - skip;
        if (count > SOUND_FRAMES - offset)
          count = SOUND_FRAMES - offset;
        memcpy(pcm + 2 * skip, sound + 2 * offset,
               count * 2 * sizeof(*pcm));
        atomic_fetch_add(&sound_frames, count);
      }
    }
  }
  return true;
}
