#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SONY_PCM_RATE = 32000, SONY_PCM_INPUT_BLOCK = 96,
       SONY_PCM_OUTPUT_BLOCK = 66 };

bool sony_pcm_resample_init(void);
void sony_pcm_resample_reset(void);
bool sony_pcm_resample_process(const int16_t *input, size_t frames,
                               int16_t *output, size_t *output_frames);
