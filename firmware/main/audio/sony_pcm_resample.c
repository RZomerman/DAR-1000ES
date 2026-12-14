#include "sony_pcm_resample.h"

#include "resampler.h"
#include "sdkconfig.h"
#include <string.h>

#define PCM_TAPS (CONFIG_RESAMPLER_TAPS & ~3)

static int32_t coefficients[2][PCM_TAPS];
static int16_t history[PCM_TAPS][2];
static unsigned next_sample;
static unsigned phase;
static bool ready;

bool sony_pcm_resample_init(void) {
  if (ready) return true;
  Resample *converter = resampleFixedRatioInit(
      2, PCM_TAPS, 2, 48000, SONY_PCM_RATE, 0,
      SUBSAMPLE_INTERPOLATE | INCLUDE_LOWPASS | BLACKMAN_HARRIS);
  if (!converter) return false;
  for (unsigned p = 0; p < 2; ++p) {
    for (unsigned i = 0; i < PCM_TAPS; ++i) {
      float scaled = converter->filters[p][i] * 32768.0f;
      coefficients[p][i] = (int32_t)(scaled + (scaled >= 0 ? 0.5f : -0.5f));
    }
  }
  resampleFree(converter);
  ready = true;
  sony_pcm_resample_reset();
  return true;
}

void sony_pcm_resample_reset(void) {
  memset(history, 0, sizeof(history));
  next_sample = phase = 0;
}

bool sony_pcm_resample_process(const int16_t *input, size_t frames,
                               int16_t *output, size_t *output_frames) {
  if (!ready || !input || !output || !output_frames ||
      frames > SONY_PCM_INPUT_BLOCK)
    return false;
  size_t produced = 0;
  for (size_t frame = 0; frame < frames; ++frame) {
    history[next_sample][0] = input[frame * 2];
    history[next_sample][1] = input[frame * 2 + 1];
    if (++next_sample == PCM_TAPS) next_sample = 0;
    if (phase != 2) {
      int64_t left = 0, right = 0;
      unsigned index = next_sample;
      const int32_t *filter = coefficients[phase == 0 ? 0 : 1];
      for (unsigned tap = 0; tap < PCM_TAPS; ++tap) {
        left += (int32_t)history[index][0] * filter[tap];
        right += (int32_t)history[index][1] * filter[tap];
        if (++index == PCM_TAPS) index = 0;
      }
      left /= 32768;
      right /= 32768;
      if (left > 32767) left = 32767;
      if (left < -32768) left = -32768;
      if (right > 32767) right = 32767;
      if (right < -32768) right = -32768;
      output[produced * 2] = (int16_t)left;
      output[produced * 2 + 1] = (int16_t)right;
      ++produced;
    }
    if (++phase == 3) phase = 0;
  }
  *output_frames = produced;
  return true;
}
