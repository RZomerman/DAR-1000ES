import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class FilterReplayTests(unittest.TestCase):
    def test_audio_status_reports_filter_readiness(self):
        source = (ROOT / "main/sony_uart_link.c").read_text()
        status = source[source.index("static void audio_send_status(void)"):
                        source.index("static void audio_send_meters(void)")]
        self.assertIn('"filter_ready", sony_audio_io_filter_ready()', status)

    def test_startup_primes_clocks_and_fails_safe(self):
        source = (ROOT / "main/audio/audio_output_spdif.c").read_text()
        start = source.index("static esp_err_t pcm_startup_filter(")
        end = source.index("\n#endif", start)
        startup = source[start:end]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = 1, OUTPUT_RATE = 48000, FRAME_SAMPLES = 352 };
static bool ready, init;
static int writes, starts, fail_write, fail_start;
static atomic_uint pcm_write_errors;
static bool sony_audio_io_filter_ready(void) { return ready; }
static esp_err_t sony_audio_io_set_init(bool high) { init = high; return ESP_OK; }
static esp_err_t spdif_write(const int16_t *pcm, size_t frames) {
    assert(frames == FRAME_SAMPLES);
    for (size_t i = 0; i < frames * 2; ++i) assert(!pcm[i]);
    ++writes;
    if (writes <= 2 * OUTPUT_RATE / FRAME_SAMPLES) assert(!init);
    else assert(init);
    return writes == fail_write ? ESP_FAIL : ESP_OK;
}
static esp_err_t sony_audio_io_start_filter(void) {
    assert(init && writes == (2 * OUTPUT_RATE) / FRAME_SAMPLES + OUTPUT_RATE / FRAME_SAMPLES);
    ++starts;
    if (fail_start) return ESP_FAIL;
    ready = true;
    return ESP_OK;
}
""" + startup + r"""
int main(void) {
    int16_t pcm[FRAME_SAMPLES * 2];
    memset(pcm, 1, sizeof(pcm));
    assert(pcm_startup_filter(pcm) == ESP_OK && ready && init && starts == 1);
    writes = 0;
    assert(pcm_startup_filter(pcm) == ESP_OK && !writes && starts == 1);
    ready = init = false; writes = starts = 0; fail_write = 3;
    assert(pcm_startup_filter(pcm) == ESP_FAIL && !init && !starts);
    fail_write = 0; fail_start = 1; writes = 0;
    assert(pcm_startup_filter(pcm) == ESP_FAIL && !init && starts == 1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "startup.c"
            binary = Path(temp) / "startup"
            path.write_text(harness)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_normal_and_diagnostic_framing(self):
        source = (ROOT / "main/audio/audio_output_spdif.c").read_text()
        start = source.index("#if (defined(CONFIG_SONY_AUDIO_PLAYER) && "
                             "!defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)) || "
                             "defined(CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED)\n"
                             "      .slot_cfg")
        end = source.index("\n#endif", start) + len("\n#endif")
        slot = source[start:end]
        harness = r"""
#include <assert.h>
#define I2S_DATA_BIT_WIDTH_16BIT 16
#define I2S_SLOT_MODE_STEREO 2
#define I2S_STD_MSB_SLOT_DEFAULT_CONFIG(bits, mode) ((bits) + (mode))
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, mode) ((bits) - (mode))
int main(void) {
    struct { int slot_cfg; } config = {
""" + slot + r"""
    };
#if (defined(CONFIG_SONY_AUDIO_PLAYER) && !defined(CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC)) || defined(CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED)
    assert(config.slot_cfg == 18);
#else
    assert(config.slot_cfg == 14);
#endif
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "slot.c"
            path.write_text(harness)
            for index, flags in enumerate(([], ["CONFIG_SONY_AUDIO_PLAYER"],
                    ["CONFIG_SONY_AUDIO_PLAYER", "CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC"],
                    ["CONFIG_SONY_AUDIO_PLAYER", "CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC",
                     "CONFIG_SONY_FILTER_PCM_LEFT_JUSTIFIED"])):
                binary = Path(temp) / str(index)
                args = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
                args.extend("-D" + flag for flag in flags)
                subprocess.run(args + [str(path), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)

    def test_sign_bit_transform_and_mode_gate(self):
        source = (ROOT / "main/audio/audio_output_spdif.c").read_text()
        start = source.index("#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC\n"
                             "static void pcm_invert_sign_bits")
        end = source.index("\n#endif", start) + len("\n#endif")
        transform = source[start:end]
        radio = (ROOT / "main/audio/radio.c").read_text()
        start = radio.index("static esp_err_t pcm_diagnostic_handler")
        end = radio.index("\n}\n#endif\n\nstatic esp_err_t audio_init_handler", start) + 2
        handler = radio[start:end]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
enum { HTTP_POST=1, HTTPD_400_BAD_REQUEST=400 };
typedef struct { int method; size_t content_len; } httpd_req_t;
typedef struct { double valuedouble; int valueint; } cJSON;
static cJSON parsed;
static int current, sets;
static int httpd_req_recv(httpd_req_t *r, char *out, size_t n) {
    (void)r; memset(out, 'x', n); return (int)n;
}
static cJSON *cJSON_Parse(const char *s) { (void)s; return &parsed; }
static cJSON *cJSON_GetObjectItemCaseSensitive(cJSON *json, const char *key) {
    assert(json == &parsed && !strcmp(key, "mode")); return json;
}
static bool cJSON_IsNumber(cJSON *json) { return json != NULL; }
static void cJSON_Delete(cJSON *json) { (void)json; }
static void audio_output_set_pcm_diagnostic_mode(int mode) { current=mode; ++sets; }
static int audio_output_get_pcm_diagnostic_mode(void) { return current; }
static int httpd_resp_send_err(httpd_req_t *r, int code, const char *s) {
    (void)r; (void)s; return code;
}
static int httpd_resp_set_type(httpd_req_t *r, const char *s) {
    (void)r; (void)s; return 0;
}
static int httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v) {
    (void)r; (void)k; (void)v; return 0;
}
static int httpd_resp_sendstr(httpd_req_t *r, const char *s) {
    (void)r; (void)s; return 0;
}
""" + transform + "\n" + handler + r"""
int main(void) {
    httpd_req_t req = {.method=HTTP_POST, .content_len=1};
    parsed.valueint = 2; parsed.valuedouble = 2;
    assert(pcm_diagnostic_handler(&req) == 0 && current == 2 && sets == 1);
    parsed.valueint = 3; parsed.valuedouble = 3;
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
    assert(pcm_diagnostic_handler(&req) == 0 && current == 3 && sets == 2);
    int16_t samples[] = {0, 1, -1, 32767, -32768};
    const uint16_t expected[] = {0x8000, 0x8001, 0x7fff, 0xffff, 0x0000};
    pcm_invert_sign_bits(samples, 5);
    for (int i=0; i<5; ++i) assert((uint16_t)samples[i] == expected[i]);
    pcm_invert_sign_bits(samples, 5);
    assert(samples[0] == 0 && samples[1] == 1 && samples[2] == -1 &&
           samples[3] == 32767 && samples[4] == -32768);
#else
    assert(pcm_diagnostic_handler(&req) == 400 && current == 2 && sets == 1);
#endif
    parsed.valueint = 4; parsed.valuedouble = 4;
    assert(pcm_diagnostic_handler(&req) == 400);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "sign.c"
            path.write_text(harness)
            for enabled in (False, True):
                binary = Path(temp) / ("diagnostic" if enabled else "normal")
                args = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
                if enabled:
                    args.append("-DCONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC")
                subprocess.run(args + [str(path), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)

    def test_gpio_sequence_guards_and_cleanup(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "driver").mkdir()
            (directory / "freertos").mkdir()
            (directory / "sdkconfig.h").write_text("")
            (directory / "esp_err.h").write_text(
                "#pragma once\n"
                "typedef int esp_err_t;\n"
                "enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, "
                "ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG, ESP_FAIL };\n")
            (directory / "driver/gpio.h").write_text(
                "#include <stdint.h>\n#include \"esp_err.h\"\n"
                "typedef int gpio_num_t;\n"
                "typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;\n"
                "#define GPIO_MODE_OUTPUT 1\n"
                "esp_err_t gpio_set_level(gpio_num_t pin, unsigned level);\n"
                "esp_err_t gpio_config(const gpio_config_t *config);\n")
            (directory / "esp_rom_sys.h").write_text(
                "#include <stdint.h>\nvoid esp_rom_delay_us(uint32_t us);\n")
            (directory / "esp_timer.h").write_text(
                "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n")
            (directory / "freertos/FreeRTOS.h").write_text(
                "#define portMAX_DELAY 0\n#define pdTRUE 1\n"
                "#define pdMS_TO_TICKS(ms) (ms)\n")
            (directory / "freertos/semphr.h").write_text(
                "typedef void *SemaphoreHandle_t;\n"
                "SemaphoreHandle_t xSemaphoreCreateMutex(void);\n"
                "int xSemaphoreTake(SemaphoreHandle_t lock, int timeout);\n"
                "int xSemaphoreGive(SemaphoreHandle_t lock);\n")
            (directory / "freertos/task.h").write_text("void vTaskDelay(int ticks);\n")
            harness = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include "driver/gpio.h"
#include "sony_audio_io.h"

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool blocked;
static bool start_competing_init, fail_latched_shift;
static pthread_t competing;
static int levels[32], clocks, events;
static int clock_latch[200];
static char clock_bits[201];
static int64_t now, latch_start[4];
static int latch_windows;

void *xSemaphoreCreateMutex(void) { return &mutex; }
int xSemaphoreTake(void *lock, int timeout) {
    (void)timeout;
    int result = pthread_mutex_trylock(lock);
    if (result == EBUSY) {
        atomic_store(&blocked, true);
        result = pthread_mutex_lock(lock);
    }
    return result == 0;
}
int xSemaphoreGive(void *lock) { return pthread_mutex_unlock(lock) == 0; }
int64_t esp_timer_get_time(void) { return now; }
void esp_rom_delay_us(uint32_t us) { now += us; }
void vTaskDelay(int ticks) {
    now += ticks == 1 ? 10000 : ticks * 1000;
}
esp_err_t gpio_config(const gpio_config_t *config) {
    assert(config->mode == GPIO_MODE_OUTPUT);
    return ESP_OK;
}
static void *lower_init(void *unused) {
    (void)unused;
    assert(sony_audio_io_set_init(false) == ESP_OK);
    return NULL;
}
esp_err_t gpio_set_level(gpio_num_t pin, unsigned level) {
    if (pin == 5 && level && levels[6] && fail_latched_shift) {
        fail_latched_shift = false;
        return ESP_FAIL;
    }
    ++events;
    if (pin == 6 && level && !levels[6]) latch_start[latch_windows++] = now;
    if (pin == 5 && level && !levels[5]) {
        clock_latch[clocks] = levels[6];
        clock_bits[clocks++] = levels[4] ? '1' : '0';
        if (start_competing_init) {
            start_competing_init = false;
            assert(pthread_create(&competing, NULL, lower_init, NULL) == 0);
            while (!atomic_load(&blocked)) sched_yield();
            assert(levels[7] == 1);
        }
    }
    levels[pin] = level;
    return ESP_OK;
}
static void reset_capture(void) {
    clocks = events = latch_windows = 0;
    memset(clock_bits, 0, sizeof(clock_bits));
    now = 0;
}
int main(void) {
    assert(sony_audio_io_replay_filter_startup() == ESP_ERR_INVALID_STATE);
    assert(sony_audio_io_init() == ESP_OK);
    assert(!sony_audio_io_get_init() && !clocks && !latch_windows);
    assert(sony_audio_io_start_filter() == ESP_ERR_INVALID_STATE);
    assert(sony_audio_io_enable() == ESP_OK);
    assert(sony_audio_io_start_filter() == ESP_ERR_INVALID_STATE);
    assert(sony_audio_io_set_init(true) == ESP_OK);
    reset_capture();
    assert(sony_audio_io_start_filter() == ESP_OK);
    assert(sony_audio_io_get_init() && latch_start[0] == 0);
    assert(clocks == 32 && latch_windows == 2);
    assert(!strcmp(clock_bits, "0011010000100010" "0000000000100000"));
    for (int i = 0; i < clocks; ++i) assert(clock_latch[i]);
    assert(!levels[4] && !levels[5] && !levels[6]);
    reset_capture();
    assert(sony_audio_io_start_filter() == ESP_OK && !events);
    assert(sony_audio_io_set_init(false) == ESP_OK);
    assert(sony_audio_io_set_init(true) == ESP_OK);
    reset_capture();
    fail_latched_shift = true;
    assert(sony_audio_io_start_filter() == ESP_FAIL);
    assert(!sony_audio_io_get_init() && !levels[7]);
    assert(!levels[4] && !levels[5] && !levels[6]);
    reset_capture();
    assert(sony_audio_io_replay_filter_startup() == ESP_ERR_INVALID_STATE);
    assert(!events);
    assert(sony_audio_io_test_filter_word(12, 0x200) == ESP_ERR_INVALID_STATE);
    assert(!events);
    assert(sony_audio_io_set_init(true) == ESP_OK);
    reset_capture();
    assert(sony_audio_io_replay_filter_startup() == ESP_OK);
    assert(clocks == 152 && latch_windows == 3);
    assert(latch_start[0] == 57229 && latch_start[1] == 808830);
    assert(!strcmp(clock_bits,
        "001000101011000000000000000010000000000000000000"
        "000000011001101101000000000001111011011011110000"
        "0011010000100010" "0000000000100000" "001000101011000000000000"));
    for (int i = 0; i < clocks; ++i)
        assert(clock_latch[i] == (i >= 96 && i < 128));
    assert(!levels[4] && !levels[5] && !levels[6] && levels[7]);
    assert(sony_audio_io_get_init());
    reset_capture();
    fail_latched_shift = true;
    assert(sony_audio_io_replay_filter_startup() == ESP_FAIL);
    assert(!levels[4] && !levels[5] && !levels[6] && levels[7]);
    reset_capture();
    assert(sony_audio_io_test_filter_word(13, 0x200) == ESP_ERR_INVALID_ARG);
    assert(sony_audio_io_test_filter_word(12, 0x201) == ESP_ERR_INVALID_ARG);
    assert(sony_audio_io_test_filter_word(12, 0x442c) == ESP_ERR_INVALID_ARG);
    assert(!events);
    assert(sony_audio_io_test_filter_word(12, 0x200) == ESP_OK);
    assert(clocks == 12 && !strcmp(clock_bits, "000000000100"));
    for (int i = 0; i < clocks; ++i) assert(clock_latch[i]);
    assert(!levels[4] && !levels[5] && !levels[6]);
    reset_capture();
    assert(sony_audio_io_test_filter_word(16, 0x400) == ESP_OK);
    assert(clocks == 16 && !strcmp(clock_bits, "0000000000100000"));
    reset_capture();
    assert(sony_audio_io_test_filter_word(16, 0x442c) == ESP_OK);
    assert(clocks == 16 && !strcmp(clock_bits, "0011010000100010"));
    reset_capture();
    fail_latched_shift = true;
    assert(sony_audio_io_test_filter_word(12, 0x400) == ESP_FAIL);
    assert(!levels[4] && !levels[5] && !levels[6] && levels[7]);
    reset_capture();
    start_competing_init = true;
    assert(sony_audio_io_replay_filter_startup() == ESP_OK);
    assert(pthread_join(competing, NULL) == 0);
    assert(!sony_audio_io_get_init() && !levels[7]);
    return 0;
}
"""
            source = directory / "harness.c"
            source.write_text(harness)
            binary = directory / "harness"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
                 "-DCONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC", "-I", str(directory),
                 "-I", str(ROOT / "main"), str(source),
                 str(ROOT / "main/sony_audio_io.c"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_endpoint_confirmation_and_diagnostic_gate(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        start = source.index("#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC\n"
                             "static esp_err_t filter_replay_handler")
        end = source.index("\nstatic esp_err_t filter_word_handler", start)
        handler = source[start:end] + "\n#endif\n"
        registration_start = source.index("#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC\n"
                                          "  if (result == ESP_OK)")
        registration_end = source.index("#endif", registration_start) + len("#endif")
        registration = source[registration_start:registration_end]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_FAIL, HTTPD_400_BAD_REQUEST = 400,
       HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
typedef struct { const char *body; size_t content_len, offset, chunk; int status; } httpd_req_t;
typedef struct { bool yes; } cJSON;
static cJSON parsed;
static int calls, replay_result;
static int httpd_req_recv(httpd_req_t *r, char *out, size_t size) {
    if (r->offset >= strlen(r->body)) return 0;
    if (size > r->chunk) size = r->chunk;
    if (size > strlen(r->body) - r->offset) size = strlen(r->body) - r->offset;
    memcpy(out, r->body + r->offset, size); r->offset += size; return (int)size;
}
static cJSON *cJSON_Parse(const char *body) {
    if (strcmp(body, "{\"confirm_muted\":true}") &&
        strcmp(body, "{\"confirm_muted\":false}") && strcmp(body, "{}")) return NULL;
    parsed.yes = !strcmp(body, "{\"confirm_muted\":true}"); return &parsed;
}
static cJSON *cJSON_GetObjectItemCaseSensitive(cJSON *json, const char *key) {
    assert(!strcmp(key, "confirm_muted")); return json;
}
static bool cJSON_IsTrue(cJSON *json) { return json && json->yes; }
static void cJSON_Delete(cJSON *json) { (void)json; }
static int sony_audio_io_replay_filter_startup(void) { ++calls; return replay_result; }
static int httpd_resp_send_err(httpd_req_t *r, int code, const char *s) {
    (void)s; r->status = code; return code;
}
static int httpd_resp_set_status(httpd_req_t *r, const char *s) {
    assert(!strcmp(s, "409 Conflict")); r->status = 409; return 0;
}
static int httpd_resp_set_type(httpd_req_t *r, const char *s) {
    (void)r; assert(!strcmp(s, "application/json")); return 0;
}
static int httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v) {
    (void)r; assert(!strcmp(k, "Cache-Control") && !strcmp(v, "no-store")); return 0;
}
static int httpd_resp_sendstr(httpd_req_t *r, const char *s) {
    (void)r; (void)s; return 0;
}
""" + handler + r"""
int main(void) {
    httpd_req_t r = {.body = "{}", .content_len = 2, .chunk = 2};
    assert(filter_replay_handler(&r) == 400 && !calls);
    r = (httpd_req_t){.body = "{\"confirm_muted\":false}", .content_len = 23, .chunk = 4};
    assert(filter_replay_handler(&r) == 400 && !calls);
    r = (httpd_req_t){.body = "{\"confirm_muted\":true}", .content_len = 23, .chunk = 4};
    assert(filter_replay_handler(&r) == 400 && !calls);
    r = (httpd_req_t){.body = "{\"confirm_muted\":true}", .content_len = 22, .chunk = 3};
    replay_result = ESP_ERR_INVALID_STATE;
    assert(filter_replay_handler(&r) == 0 && r.status == 409 && calls == 1);
    r.offset = r.status = 0; replay_result = ESP_OK;
    assert(filter_replay_handler(&r) == 0 && r.status == 0 && calls == 2);
    r.offset = r.status = 0; replay_result = ESP_FAIL;
    assert(filter_replay_handler(&r) == 500 && calls == 3);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            path = directory / "handler.c"
            path.write_text(harness)
            binary = directory / "handler"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-DCONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
            gate = directory / "gate.c"
            gate.write_text(handler + "\n" + registration + "\n")
            for enabled in (False, True):
                args = ["cc", "-E", "-P", "-x", "c"]
                if enabled:
                    args.append("-DCONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC")
                output = subprocess.check_output(args + [str(gate)], text=True)
                self.assertEqual("/api/audio/filter-startup" in output, enabled)
                self.assertEqual("filter_replay_handler" in output, enabled)
                self.assertEqual("/api/audio/filter-word" in output, enabled)

    def test_word_endpoint_rejects_unconfirmed_or_unbounded_words(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        start = source.index("static esp_err_t filter_word_handler")
        end = source.index("\n#endif", start)
        handler = source[start:end]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_FAIL, HTTPD_400_BAD_REQUEST = 400,
       HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
typedef struct { const char *body; size_t content_len, offset; int status; } httpd_req_t;
typedef struct { double valuedouble; int valueint; bool number, yes; } cJSON;
static cJSON root, confirm, bits, value;
static int calls, result;
static int httpd_req_recv(httpd_req_t *r, char *out, size_t n) {
    memcpy(out, r->body + r->offset, n); r->offset += n; return (int)n;
}
static cJSON *cJSON_Parse(const char *body) { (void)body; return &root; }
static cJSON *cJSON_GetObjectItemCaseSensitive(cJSON *json, const char *key) {
    assert(json == &root);
    if (!strcmp(key, "confirm_muted")) return &confirm;
    if (!strcmp(key, "bits")) return &bits;
    assert(!strcmp(key, "value")); return &value;
}
static bool cJSON_IsTrue(cJSON *json) { return json && json->yes; }
static bool cJSON_IsNumber(cJSON *json) { return json && json->number; }
static void cJSON_Delete(cJSON *json) { (void)json; }
static int sony_audio_io_test_filter_word(unsigned n, unsigned v) {
    assert((n == 12 && v == 512) || (n == 16 && v == 0x442c)); ++calls; return result;
}
static int httpd_resp_send_err(httpd_req_t *r, int code, const char *s) {
    (void)s; r->status = code; return code;
}
static int httpd_resp_set_status(httpd_req_t *r, const char *s) {
    assert(!strcmp(s, "409 Conflict")); r->status = 409; return 0;
}
static int httpd_resp_set_type(httpd_req_t *r, const char *s) {
    (void)r; (void)s; return 0;
}
static int httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v) {
    (void)r; (void)k; (void)v; return 0;
}
static int httpd_resp_sendstr(httpd_req_t *r, const char *s) {
    (void)r; (void)s; return 0;
}
""" + handler + r"""
int main(void) {
    httpd_req_t r = {.body = "{}", .content_len = 2};
    bits = (cJSON){.number=true, .valueint=12, .valuedouble=12};
    value = (cJSON){.number=true, .valueint=512, .valuedouble=512};
    assert(filter_word_handler(&r) == 400 && !calls);
    confirm.yes = true; r.offset = 0; bits.valuedouble = 12.5;
    assert(filter_word_handler(&r) == 400 && !calls);
    r.offset = 0; bits.valuedouble = 12; value.valueint = value.valuedouble = 513;
    assert(filter_word_handler(&r) == 400 && !calls);
    r.offset = 0; value.valueint = value.valuedouble = 512; result = ESP_ERR_INVALID_STATE;
    assert(filter_word_handler(&r) == 0 && r.status == 409 && calls == 1);
    r.offset = r.status = 0; result = ESP_OK;
    assert(filter_word_handler(&r) == 0 && calls == 2);
    r.offset = 0; value.valueint = value.valuedouble = 0x442c;
    assert(filter_word_handler(&r) == 400 && calls == 2);
    r.offset = 0; bits.valueint = bits.valuedouble = 16;
    assert(filter_word_handler(&r) == 0 && calls == 3);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "handler.c"
            path.write_text(harness)
            binary = Path(temp) / "handler"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
