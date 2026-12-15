#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void sony_startup_sound_init(void);
void sony_startup_sound_output_ready(bool ready);
bool sony_startup_sound_ready(void);
uint32_t sony_startup_sound_starts(void);
uint32_t sony_startup_sound_frames(void);
void sony_startup_sound_prepare(uint32_t token, int64_t now_us);
bool sony_startup_sound_start(uint32_t token, int64_t start_us);
void sony_startup_sound_cancel(uint32_t token);
bool sony_startup_sound_render(int16_t *pcm, size_t frames,
                               int64_t output_us, bool standby);
