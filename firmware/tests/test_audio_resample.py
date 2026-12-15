import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class AudioResampleTests(unittest.TestCase):
    def test_fixed_ratio_is_consistent_across_chunk_sizes(self):
        harness = r"""
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include "resampler.h"
enum { FRAMES = 44100, CAPACITY = 70000 };
static void check(int source, int dest) {
    float *input = malloc(FRAMES * 2 * sizeof(float));
    float *whole = malloc(CAPACITY * 2 * sizeof(float));
    float *chunks = malloc(CAPACITY * 2 * sizeof(float));
    assert(input && whole && chunks);
    for (int i = 0; i < FRAMES; ++i) {
        input[2*i] = sinf(i * 0.1f);
        input[2*i+1] = cosf(i * 0.07f);
    }
    int flags = SUBSAMPLE_INTERPOLATE | BLACKMAN_HARRIS | INCLUDE_LOWPASS;
    Resample *a = resampleFixedRatioInit(2, 28, 1024, source, dest, 0, flags);
    Resample *b = resampleFixedRatioInit(2, 28, 1024, source, dest, 0, flags);
    assert(a && b);
    ResampleResult all = resampleProcessInterleaved(a, input, FRAMES,
                                                    whole, CAPACITY, 1.0);
    assert(all.input_used == FRAMES);
    unsigned produced = 0;
    unsigned rng = 1;
    for (int offset = 0; offset < FRAMES;) {
        rng = rng * 1664525u + 1013904223u;
        int size = 1 + (rng % 353);
        if (size > FRAMES - offset) size = FRAMES - offset;
        ResampleResult part = resampleProcessInterleaved(
            b, input + offset * 2, size, chunks + produced * 2,
            CAPACITY - produced, 1.0);
        assert(part.input_used == (unsigned)size);
        produced += part.output_generated;
        offset += size;
    }
    assert(abs((int)produced - (int)all.output_generated) <= 1);
    unsigned common = produced < all.output_generated ? produced : all.output_generated;
    for (unsigned i = 0; i < common * 2; ++i)
        assert(fabsf(whole[i] - chunks[i]) < 0.0001f);
    resampleFree(a); resampleFree(b);
    free(input); free(whole); free(chunks);
}
int main(void) {
    check(44100, 48000);
    check(48000, 32000);
    check(32000, 48000);
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            (path / "test.c").write_text(harness)
            binary = path / "test"
            subprocess.run(
                [
                    "cc", "-O2",
                    "-I", str(ROOT / "components/audio-resampler"),
                    str(ROOT / "components/audio-resampler/resampler.c"),
                    str(path / "test.c"), "-lm", "-o", str(binary),
                ],
                check=True,
            )
            subprocess.run([str(binary)], check=True)

    def test_same_format_reuses_and_resets_filter(self):
        harness = r"""
#include <assert.h>
#include "audio_resample.h"
#include "resampler.h"
static int created, freed, resets;
static Resample filter;
Resample *resampleFixedRatioInit(int channels, int taps, int filters,
                                double source, double dest, int lowpass,
                                int flags) {
    (void)channels; (void)taps; (void)filters; (void)source; (void)dest;
    (void)lowpass; (void)flags; ++created; return &filter;
}
void resampleFree(Resample *r) { assert(r == &filter); ++freed; }
void resampleReset(Resample *r) { assert(r == &filter); ++resets; }
int resampleGetNumFilters(Resample *r) { (void)r; return 160; }
int resampleInterpolationUsed(Resample *r) { (void)r; return 0; }
ResampleResult resampleProcessInterleaved(Resample *r, const float *in,
    int in_frames, float *out, int out_frames, double ratio) {
    (void)r; (void)in; (void)in_frames; (void)out; (void)out_frames;
    (void)ratio; return (ResampleResult){0, 0};
}
int main(void) {
    assert(audio_resample_init(44100, 48000, 2));
    assert(created == 1 && freed == 0 && resets == 0);
    assert(audio_resample_init(44100, 48000, 2));
    assert(created == 1 && freed == 0 && resets == 1);
    assert(audio_resample_init(32000, 48000, 2));
    assert(created == 2 && freed == 1);
    assert(audio_resample_init(48000, 48000, 2));
    assert(created == 2 && freed == 2 && !audio_resample_is_active());
    assert(audio_resample_init(44100, 48000, 2));
    assert(created == 3 && freed == 2);
    audio_resample_destroy();
    assert(freed == 3);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            (path / "sdkconfig.h").write_text(
                "#define CONFIG_OUTPUT_SAMPLE_RATE_HZ 48000\n"
                "#define CONFIG_RESAMPLER_TAPS 28\n"
            )
            (path / "esp_log.h").write_text(
                "#define ESP_LOGI(tag, ...) ((void)(tag))\n"
                "#define ESP_LOGE(tag, ...) ((void)(tag))\n"
            )
            (path / "test.c").write_text(harness)
            binary = path / "test"
            subprocess.run(
                [
                    "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", temp,
                    "-I", str(ROOT / "main/audio"),
                    "-I", str(ROOT / "components/audio-resampler"),
                    str(ROOT / "main/audio/audio_resample.c"),
                    str(path / "test.c"), "-o", str(binary),
                ],
                check=True,
            )
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
