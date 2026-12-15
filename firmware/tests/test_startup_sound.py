import hashlib
import re
import subprocess
import tempfile
import unittest
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class StartupSoundTests(unittest.TestCase):
    def test_recovered_asset_matches_master_and_firmware_hash(self):
        pcm = (ROOT / "assets/startup.pcm").read_bytes()
        with wave.open(str(ROOT.parent / "media/recovered-startup.wav"), "rb") as master:
            self.assertEqual(master.getparams()[:4], (2, 2, 48000, 288000))
            self.assertEqual(pcm[:1152000], master.readframes(288000))
        self.assertEqual(pcm[1152000:], bytes(48000))
        source = (ROOT / "main/sony_startup_sound.c").read_text()
        digest = re.search(r"expected_hash\[32\]\s*=\s*\{([^}]+)\}", source)
        expected = bytes(int(value, 16) for value in re.findall(r"0x[0-9a-fA-F]+", digest.group(1)))
        self.assertEqual(hashlib.sha256(pcm).digest(), expected)

    def test_timing_hold_cancellation_and_no_replay(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "freertos").mkdir()
            (directory / "mbedtls").mkdir()
            (directory / "esp_heap_caps.h").write_text(
                "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n"
                "#define MALLOC_CAP_8BIT 2\n"
                "static inline void *heap_caps_malloc(size_t n,int c) "
                "{(void)c;return malloc(n);}\n")
            (directory / "esp_log.h").write_text(
                '#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n')
            (directory / "freertos/FreeRTOS.h").write_text(
                "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
                "#define portENTER_CRITICAL(p) ((void)(p))\n"
                "#define portEXIT_CRITICAL(p) ((void)(p))\n")
            (directory / "mbedtls/sha256.h").write_text(
                "#include <stddef.h>\n"
                "static inline int mbedtls_sha256(const unsigned char *p,size_t n,"
                "unsigned char *h,int x) {(void)p;(void)n;(void)h;(void)x;return 0;}\n")
            harness = r"""
#include <assert.h>
#include "sony_startup_sound.c"
int main(void) {
    samples = calloc(1, SOUND_BYTES);
    assert(samples);
    samples[0] = 1234; samples[1] = -1234;
    sony_startup_sound_output_ready(true);
    int16_t pcm[32] = {5};
    assert(!sony_startup_sound_render(pcm, 8, 1000000, false) && pcm[0] == 5);
    sony_startup_sound_prepare(7, 1000000);
    assert(sony_startup_sound_render(pcm, 8, 1100000, false) && !pcm[0]);
    assert(!sony_startup_sound_start(8, 1500000));
    assert(sony_startup_sound_start(7, 1500000));
    assert(sony_startup_sound_start(7, 2000000));
    assert(sony_startup_sound_starts() == 1);
    assert(sony_startup_sound_render(pcm, 8, 1500000, false));
    assert(pcm[0] == 1234 && pcm[1] == -1234);
    assert(sony_startup_sound_frames() == 8);
    assert(!sony_startup_sound_render(pcm, 8, 1500001, true));
    sony_startup_sound_prepare(7, 1600000);
    assert(!sony_startup_sound_start(7, 2000000));
    sony_startup_sound_prepare(8, 2000000);
    assert(sony_startup_sound_start(8, 2100000));
    assert(!sony_startup_sound_render(pcm, 8, 5000000, false));
    sony_startup_sound_prepare(9, 6000000);
    sony_startup_sound_cancel(9);
    assert(!sony_startup_sound_render(pcm, 8, 6000001, false));
    sony_startup_sound_prepare(10, 10000000);
    assert(sony_startup_sound_start(10, 10100000));
    for (int i = 1; i <= 6; ++i)
        sony_startup_sound_prepare(10, 10000000 + i * 1000000);
    assert(!sony_startup_sound_render(pcm, 8, 16350000, false));
    free(samples);
    return 0;
}
"""
            path = directory / "sound.c"
            path.write_text(harness)
            binary = directory / "sound"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(directory), "-I", str(ROOT / "main"),
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
