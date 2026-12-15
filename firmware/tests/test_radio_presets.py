import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ControllerRouteTests(unittest.TestCase):
    def test_controller_requires_wifi_but_player_route_is_unchanged(self):
        source = (ROOT / "main/network/web_server.c").read_text()
        handler = source[source.index("static esp_err_t root_handler("):
                         source.index("static esp_err_t radio_page_handler(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <string.h>
typedef int esp_err_t;
typedef int httpd_req_t;
static bool wifi, ethernet;
static const char *path, *location;
#define wifi_is_connected() (wifi)
#define ethernet_is_connected() (ethernet)
static int httpd_resp_set_status(httpd_req_t *r, const char *s) {
    (void)r; assert(!strcmp(s, "302 Found")); return 0;
}
static int httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v) {
    (void)r; if (!strcmp(k,"Location")) location = v; return 0;
}
static int httpd_resp_send(httpd_req_t *r, const void *b, int n) {
    (void)r; (void)b; (void)n; return 0;
}
static int serve_spiffs_file(httpd_req_t *r, const char *p, const char *t) {
    (void)r; (void)t; path = p; return 0;
}
""" + handler + r"""
int main(void) {
    httpd_req_t req = 0;
    root_handler(&req);
    assert(location && !strcmp(location,"/settings") && !path);
    location = 0; wifi = true;
    root_handler(&req);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    assert(!strcmp(path,"/spiffs/www/controller.html"));
#else
    assert(!strcmp(path,"/spiffs/www/radio.html"));
#endif
    wifi = false; ethernet = true; path = location = 0;
    root_handler(&req);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    assert(location && !strcmp(location,"/settings") && !path);
#else
    assert(!strcmp(path,"/spiffs/www/radio.html") && !location);
#endif
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "route.c"
            path.write_text(harness)
            for controller in (False, True):
                binary = Path(temp) / ("controller" if controller else "player")
                command = ["cc", "-Wall", "-Wextra", "-Werror"]
                if controller:
                    command.append("-DCONFIG_SONY_SPLIT_CONTROLLER")
                subprocess.run(command + [str(path), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)


class RadioPresetTests(unittest.TestCase):
    def test_player_offline_queue_and_acknowledgements(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        functions = source[source.index("static bool valid_url("):
                           source.index("static void selection_changed(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CONFIG_SONY_AUDIO_PLAYER
#define URL_SIZE 512
typedef int esp_err_t;
typedef int nvs_handle_t;
typedef int SemaphoreHandle_t;
typedef struct { char name[64], url[512]; } radio_preset_t;
enum { ESP_OK = 0, ESP_ERR_INVALID_ARG, ESP_ERR_NVS_NOT_FOUND,
       ESP_ERR_INVALID_RESPONSE, ESP_ERR_INVALID_STATE, ESP_ERR_FAILURE,
       NVS_READONLY = 0, NVS_READWRITE = 1, portMAX_DELAY = 0 };
static unsigned char blobs[2][16][577];
static size_t lengths[2][16];
static int fail_erase;
static int nvs_open(const char *space, int mode, int *h) {
    (void)mode; *h = !strcmp(space, "preset_pending"); return ESP_OK;
}
static void nvs_close(int h) { (void)h; }
static unsigned index_for(const char *key) {
    unsigned n; assert(sscanf(key, "p%u", &n) == 1 && n >= 1 && n <= 16); return n - 1;
}
static int nvs_get_blob(int h, const char *key, void *out, size_t *size) {
    unsigned i = index_for(key);
    if (!lengths[h][i]) return ESP_ERR_NVS_NOT_FOUND;
    if (*size < lengths[h][i]) return ESP_ERR_INVALID_RESPONSE;
    *size = lengths[h][i]; memcpy(out, blobs[h][i], *size); return ESP_OK;
}
static int nvs_set_blob(int h, const char *key, const void *data, size_t size) {
    unsigned i = index_for(key); assert(size <= sizeof(blobs[h][i]));
    memcpy(blobs[h][i], data, size); lengths[h][i] = size; return ESP_OK;
}
static int nvs_erase_key(int h, const char *key) {
    if (fail_erase && h == 1) return ESP_ERR_FAILURE;
    lengths[h][index_for(key)] = 0; return ESP_OK;
}
static int nvs_commit(int h) { (void)h; return ESP_OK; }
static void xSemaphoreTake(int l, int t) { (void)l; (void)t; }
static void xSemaphoreGive(int l) { (void)l; }
""" + functions + r"""
int main(void) {
    preset_lock = 1;
    radio_preset_t old = {"Controller", "https://example.com/old"};
    radio_preset_t first = {"First", "https://example.com/first"};
    radio_preset_t latest = {"Latest", "https://example.com/latest"};
    radio_preset_t empty = {0}, out;
    bool pending;
    assert(radio_preset_write(1, &old, false) == ESP_OK);
    assert(radio_preset_write(1, &first, true) == ESP_OK);
    preset_lock = 0; preset_lock = 1;
    assert(radio_preset_read(1, &out, &pending) == ESP_OK && pending && !strcmp(out.name, "First"));
    assert(radio_preset_write(1, &old, false) == ESP_ERR_INVALID_STATE);
    assert(radio_preset_write(1, &latest, true) == ESP_OK);
    assert(radio_preset_ack(1, &first) == ESP_ERR_INVALID_STATE);
    assert(read_preset(1, &out) == ESP_OK && !strcmp(out.name, "Latest"));
    fail_erase = 1;
    assert(radio_preset_ack(1, &latest) == ESP_ERR_FAILURE);
    assert(radio_preset_read(1, &out, &pending) == ESP_OK && pending);
    fail_erase = 0;
    assert(radio_preset_ack(1, &latest) == ESP_OK);
    assert(radio_preset_read(1, &out, &pending) == ESP_OK && !pending && !strcmp(out.name, "Latest"));
    assert(radio_preset_write(1, &empty, true) == ESP_OK);
    assert(radio_preset_read(1, &out, &pending) == ESP_OK && pending && !*out.name);
    assert(radio_preset_ack(1, &empty) == ESP_OK);
    assert(radio_preset_read(1, &out, &pending) == ESP_OK && !pending && !*out.name);
    assert(radio_preset_write(1, &old, false) == ESP_OK);
    assert(read_preset(1, &out) == ESP_OK && !strcmp(out.name, "Controller"));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "player.c"
            path.write_text(harness)
            binary = Path(temp) / "player"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_preset_storage_and_selection(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        functions = source[source.index("static bool valid_url("):
                           source.index("static esp_err_t presets_get_handler(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define URL_SIZE 512
#define CONFIG_SONY_SCREEN_BENCH
typedef int esp_err_t;
typedef int nvs_handle_t;
typedef int SemaphoreHandle_t;
enum { ESP_OK = 0, ESP_ERR_INVALID_ARG = 1, ESP_ERR_NVS_NOT_FOUND = 2,
       ESP_ERR_INVALID_RESPONSE = 3, ESP_ERR_NOT_FOUND = 4,
       NVS_READONLY = 0, NVS_READWRITE = 1, portMAX_DELAY = 0 };
static unsigned generation, decoding, metadata_interval, radio_rate;
static int radio_channels, selected;
static int lock;
static char preset_name[64], preset_url[URL_SIZE], custom_url[URL_SIZE] = "custom";
static char error_text[20], radio_title[20], stream_name[20], stream_content_type[20];
static char stream_bitrate[20], stream_genre[20], stream_url[URL_SIZE], stream_artwork_url[URL_SIZE];
static char blobs[16][577];
static size_t lengths[16];
static unsigned announced_number, announced_generation;
static bool announced_assigned;
static void sony_vfd_preset_start(unsigned number, uint32_t gen, bool assigned) {
    announced_number = number; announced_generation = gen;
    announced_assigned = assigned;
}
static int nvs_open(const char *ns, int mode, nvs_handle_t *h) {
    (void)ns; (void)mode; *h = 1; return ESP_OK;
}
static void nvs_close(nvs_handle_t h) { (void)h; }
static int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *size) {
    (void)h;
    unsigned n = 0;
    assert(sscanf(key, "p%u", &n) == 1 && n >= 1 && n <= 16);
    if (!lengths[n - 1]) return ESP_ERR_NVS_NOT_FOUND;
    if (*size < lengths[n - 1]) return ESP_ERR_INVALID_RESPONSE;
    *size = lengths[n - 1]; memcpy(out, blobs[n - 1], *size); return ESP_OK;
}
static int nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t size) {
    (void)h; unsigned n; assert(sscanf(key, "p%u", &n) == 1 && n >= 1 && n <= 16);
    memcpy(blobs[n - 1], data, size); lengths[n - 1] = size; return ESP_OK;
}
static int nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h; unsigned n; assert(sscanf(key, "p%u", &n) == 1 && n >= 1 && n <= 16);
    lengths[n - 1] = 0; return ESP_OK;
}
static int nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static void xSemaphoreTake(int l, int t) { (void)l; (void)t; }
static void xSemaphoreGive(int l) { (void)l; }
#define atomic_store(p, v) (*(p) = (v))
#define atomic_load(p) (*(p))
#define atomic_fetch_add(p, v) (*(p) += (v))
""" + functions + r"""
int main(void) {
    radio_preset_t p;
    preset_lock = 1;
    assert(read_preset(0, &p) == ESP_ERR_INVALID_ARG);
    assert(read_preset(17, &p) == ESP_ERR_INVALID_ARG);
    assert(read_preset(1, &p) == ESP_OK && !p.name[0] && !p.url[0]);
    assert(radio_select_preset(1) == ESP_ERR_NOT_FOUND && generation == 0);
    assert(announced_number == 1 && announced_generation == 0 && !announced_assigned);
    const char first[] = "First\0https://example.com/first";
    const char last[] = "Last\0http://example.com/last";
    memcpy(blobs[0], first, sizeof(first)); lengths[0] = sizeof(first);
    memcpy(blobs[15], last, sizeof(last)); lengths[15] = sizeof(last);
    assert(radio_select_preset(1) == ESP_OK);
    assert(selected == 5 && generation == 1);
    assert(announced_number == 1 && announced_generation == 1 && announced_assigned);
    assert(!strcmp(preset_name, "First") && !strcmp(preset_url, "https://example.com/first"));
    assert(!strcmp(custom_url, "custom"));
    assert(radio_select_preset(16) == ESP_OK && generation == 2);
    assert(announced_number == 16 && announced_generation == 2 && announced_assigned);
    assert(!strcmp(preset_name, "Last") && !strcmp(preset_url, "http://example.com/last"));
    blobs[15][lengths[15] - 1] = 'x';
    assert(radio_select_preset(16) == ESP_ERR_INVALID_RESPONSE && generation == 2);
    assert(valid_url("https://example.com/audio") && !valid_url("https://example.com/#fragment"));
    assert(!valid_url("http://user@example.com") && !valid_url("https://example.com/a b"));
    radio_preset_t saved = {"Stored", "https://example.com/stored"};
    assert(save_preset(2, &saved, true) == ESP_OK);
    assert(read_preset(2, &p) == ESP_OK && !strcmp(p.name, "Stored"));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "presets.c"
            path.write_text(harness)
            binary = Path(temp) / "presets"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


    def test_only_fresh_playing_radio_can_be_saved(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        function = source[source.index("bool radio_controller_current("):
                          source.index("bool radio_remote_status(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { char name[64], url[512]; } radio_preset_t;
static int lock = 1, decoding = 1, airplay;
static int64_t remote_current_seen = 1000000, now = 2000000;
static char stream_name[64] = "Station", remote_current_url[512] = "https://example.test/stream";
#define portMAX_DELAY 0
#define atomic_load(p) (*(p))
static void xSemaphoreTake(int l, int t) { (void)l; (void)t; }
static void xSemaphoreGive(int l) { (void)l; }
static int64_t esp_timer_get_time(void) { return now; }
static bool valid_url(const char *url) { return !strncmp(url, "https://", 8); }
#define strlcpy test_strlcpy
static size_t test_strlcpy(char *dst, const char *src, size_t size) {
   size_t n = strlen(src); if (size) snprintf(dst, size, "%s", src); return n;
}
""" + function + r"""
int main(void) {
   radio_preset_t p;
   assert(radio_controller_current(&p));
   assert(!strcmp(p.name, "Station") && !strcmp(p.url, remote_current_url));
   now = 4000001; assert(!radio_controller_current(&p));
   now = 2000000; airplay = 1; assert(!radio_controller_current(&p));
   airplay = 0; decoding = 0; assert(!radio_controller_current(&p));
   decoding = 1; remote_current_url[0] = 0; assert(!radio_controller_current(&p));
   return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "current.c"
            path.write_text(harness)
            binary = Path(temp) / "current"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


class AirplayArbitrationTests(unittest.TestCase):
    def test_radio_yields_during_handshake_and_selection_disconnects(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        take = source[source.index("void radio_source_take("):
                      source.index("#endif\nstatic atomic_bool fetching;")]
        current = source[source.index("static bool current(unsigned gen)"):
                         source.index("static void error(")]
        decode = source[source.index("static void decode_task(void *unused)"):
                        source.index("bool radio_airplay_active(void)")]
        self.assertIn("atomic_load(&airplay)", decode)
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#define CONFIG_SONY_AUDIO_PLAYER
typedef enum { RADIO_SOURCE_RADIO, RADIO_SOURCE_AIRPLAY } radio_source_t;
static atomic_bool airplay, audio_standby;
static atomic_int active_source = RADIO_SOURCE_RADIO;
static atomic_uint generation = 1;
static int disconnects;
static void rtsp_server_disconnect_client(void) { ++disconnects; }
static bool radio_airplay_active(void) {
    return atomic_load(&active_source) == RADIO_SOURCE_AIRPLAY;
}
""" + take + current + r"""
int main(void) {
    assert(current(1));
    atomic_store(&airplay, true);
    assert(!current(1));
    radio_source_take(RADIO_SOURCE_RADIO);
    assert(disconnects == 1);
    assert(!current(1));
    atomic_store(&airplay, false);
    assert(current(1));
    atomic_store(&airplay, true);
    radio_source_take(RADIO_SOURCE_AIRPLAY);
    assert(!current(2));
    radio_source_take(RADIO_SOURCE_RADIO);
    assert(disconnects == 2 && !current(3));
    atomic_store(&airplay, false);
    radio_source_release(RADIO_SOURCE_AIRPLAY);
    assert(current(3));
    atomic_store(&audio_standby, true);
    assert(!current(3));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "arbitration.c"
            path.write_text(harness)
            binary = Path(temp) / "arbitration"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


class AirplayReceiverStartupTests(unittest.TestCase):
    def test_allocation_retry_and_task_failure_cleanup(self):
        source = (ROOT / "main/audio/audio_stream_realtime.c").read_text()
        functions = source[source.index("static bool realtime_wait_for_tasks_stopped("):
                           source.index("static void realtime_stop(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef int esp_err_t;
typedef int BaseType_t;
typedef struct {
  void *packet_queue, *task_handle, *decode_task_handle, *control_task_handle;
  int data_socket, control_socket;
  uint16_t data_port, control_port;
} audio_receiver_state_t;
typedef struct { bool running; audio_receiver_state_t *state; } audio_stream_t;
struct timeval { int tv_sec, tv_usec; };
enum { pdPASS = 1, pdFAIL = 0, ESP_OK = 0, ESP_FAIL = -1,
       ESP_ERR_INVALID_STATE = -2, ESP_ERR_NO_MEM = -3,
       AUDIO_PACKET_QUEUE_SIZE = 256, RINGBUF_TYPE_NOSPLIT = 0,
       MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, MALLOC_CAP_INTERNAL = 4,
       MAX_RTP_PACKET_SIZE = 16, AUDIO_DECODE_STACK_SIZE = 12288,
       AUDIO_RECV_STACK_SIZE = 4096, AUDIO_CTRL_STACK_SIZE = 4096,
       AUDIO_DECODE_ALLOC_ATTEMPTS = 10, AUDIO_TASK_CORE = 1,
       SOL_SOCKET = 1, SO_RCVTIMEO = 2 };
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define pdMS_TO_TICKS(n) (n)
static uint8_t packet[16], *s_recv_packet_buf = packet;
static int decoder_attempts, decoder_failures, fail_receiver, fail_control, closes;
static audio_stream_t *active;
static audio_receiver_state_t *audio_stream_state(audio_stream_t *s) { return s->state; }
static void *xRingbufferCreateWithCaps(int a, int b, int c) {
  (void)a; (void)b; (void)c; return (void *)1;
}
static void *heap_caps_malloc(size_t n, int c) { (void)c; return malloc(n); }
static unsigned heap_caps_get_free_size(int c) { (void)c; return 100000; }
static unsigned heap_caps_get_largest_free_block(int c) { (void)c; return 20000; }
static void *xRingbufferReceive(void *q, size_t *n, int t) {
  (void)q; (void)n; (void)t; return NULL;
}
static void vRingbufferReturnItem(void *q, void *p) { (void)q; (void)p; }
static int socket_utils_bind_udp(int p, int a, int b, uint16_t *bound) {
  (void)a; (void)b; *bound = p; return p;
}
static int setsockopt(int a, int b, int c, const void *d, size_t e) {
  (void)a; (void)b; (void)c; (void)d; (void)e; return 0;
}
static int close(int fd) { assert(fd > 0); ++closes; return 0; }
static void receiver_task(void *p) { (void)p; }
static void decoder_task(void *p) { (void)p; }
static void control_receiver_task(void *p) { (void)p; }
static BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name,
    int stack, void *arg, int priority, void **handle, int core) {
  (void)name; (void)stack; (void)priority; (void)core;
  active = arg;
  if (fn == decoder_task) {
    ++decoder_attempts;
    if (decoder_attempts <= decoder_failures) return pdFAIL;
  } else {
    assert(decoder_attempts > decoder_failures);
    if ((fn == receiver_task && fail_receiver) ||
        (fn == control_receiver_task && fail_control)) return pdFAIL;
  }
  *handle = (void *)1;
  return pdPASS;
}
static void vTaskDelay(int ticks) {
  (void)ticks;
  if (active && !active->running) {
    active->state->task_handle = NULL;
    active->state->decode_task_handle = NULL;
    active->state->control_task_handle = NULL;
  }
}
""" + functions + r"""
int main(void) {
  audio_receiver_state_t state = {.control_port = 7001};
  audio_stream_t stream = {.state = &state};
  decoder_failures = 2;
  assert(realtime_start(&stream, 7000) == ESP_OK);
  assert(decoder_attempts == 3 && stream.running && state.task_handle &&
         state.decode_task_handle && state.control_task_handle);
  stream.running = false; vTaskDelay(1);
  state.data_socket = state.control_socket = 0;
  decoder_attempts = closes = 0; decoder_failures = 20;
  assert(realtime_start(&stream, 7000) == ESP_FAIL);
  assert(decoder_attempts == 10 && !stream.running && closes == 2 &&
         !state.task_handle && !state.decode_task_handle);
  decoder_attempts = closes = decoder_failures = 0; fail_receiver = 1;
  assert(realtime_start(&stream, 7000) == ESP_FAIL);
  assert(!stream.running && closes == 2 && !state.decode_task_handle);
  decoder_attempts = closes = fail_receiver = 0; fail_control = 1;
  assert(realtime_start(&stream, 7000) == ESP_FAIL);
  assert(!stream.running && closes == 2 && !state.task_handle &&
         !state.decode_task_handle);
  decoder_attempts = closes = fail_control = 0;
  assert(realtime_start(&stream, 7000) == ESP_OK);
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "receiver.c"
            path.write_text(harness)
            binary = Path(temp) / "receiver"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra",
                            "-Wno-unused-function", "-Werror", str(path),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
