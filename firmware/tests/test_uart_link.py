import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class UartProtocolTests(unittest.TestCase):
    def test_analog_toggle_requires_current_boot_acknowledgement(self):
        source = (ROOT / "main/sony_split_controller.c").read_text()
        toggle = source[source.index("void sony_uart_toggle_analog(void)"):
                        source.index("void sony_uart_settings_ready(void)")]
        ack = source[source.index("static void receive_analog_ack("):
                     source.index("static void receive(sony_split_message_t")]
        pcm_source = (ROOT / "main/audio/audio_output_spdif.c").read_text()
        pcm = pcm_source[pcm_source.index("static int pcm_effective_mode(void)"):
                         pcm_source.index("static void pcm_mirror_task(")]
        harness = r"""
#define CONFIG_SONY_AUDIO_PLAYER
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
typedef struct { uint32_t sequence; int length; uint8_t payload[5]; } sony_split_message_t;
static uint32_t analog_boot_id, analog_sequence;
static bool analog_wanted, analog_notice_pending;
static int64_t last_status, now = 4000000;
static atomic_bool pcm_analog_enabled;
static atomic_int pcm_diagnostic_mode;
static const char *notice;
#define portENTER_CRITICAL(p) ((void)0)
#define portEXIT_CRITICAL(p) ((void)0)
static int64_t esp_timer_get_time(void) { return now; }
static void sony_screen_analog_notice(const char *text) { notice = text; }
""" + toggle + ack + pcm + r"""
int main(void) {
  assert(!analog_wanted && pcm_effective_mode() == 1);
  sony_uart_toggle_analog();
  assert(!strcmp(notice, "AUDIO OFFLINE") && !analog_wanted);
  analog_boot_id = 0x12345678; last_status = now; notice = NULL;
  sony_uart_toggle_analog();
  assert(analog_wanted && analog_notice_pending);
  sony_split_message_t reply = {.sequence = analog_sequence, .length = 5,
                               .payload = {1, 0x78, 0x56, 0x34, 0x12}};
  --reply.sequence; receive_analog_ack(&reply);
  assert(!notice && analog_notice_pending);
  ++reply.sequence; reply.payload[4] = 0;
  receive_analog_ack(&reply);
  assert(!notice && analog_notice_pending);
  reply.payload[4] = 0x12; receive_analog_ack(&reply);
  assert(!strcmp(notice, "ANALOG ON") && !analog_notice_pending);
  atomic_store(&pcm_analog_enabled, true);
  assert(pcm_effective_mode() == 0);
  atomic_store(&pcm_diagnostic_mode, 2);
  assert(pcm_effective_mode() == 2);
  atomic_store(&pcm_analog_enabled, false);
  assert(pcm_effective_mode() == 1);
  sony_uart_toggle_analog();
  reply.sequence = analog_sequence; reply.payload[0] = 0;
  receive_analog_ack(&reply);
  assert(!strcmp(notice, "ANALOG OFF"));
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "analog-control.c"
            path.write_text(harness)
            binary = Path(temp) / "analog-control"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_audio_diagnostics_are_safe_before_receiver_initialization(self):
        source = (ROOT / "main/audio/audio_receiver.c").read_text()
        start = source.index("void audio_receiver_get_diagnostics(")
        function = source[start:source.index("size_t audio_receiver_read(", start)]
        initialization = source[source.index("esp_err_t audio_receiver_init("):
                                source.index("void audio_receiver_set_format(")]
        self.assertIn("atomic_store(&receiver_initialized, true);", initialization)
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
typedef struct { int value; } audio_format_t;
typedef struct { int value; } audio_stats_t;
typedef struct { int type; audio_format_t format; } stream_t;
typedef struct { int gaps; } timing_t;
typedef struct { int unused; } buffer_t;
typedef struct {
  audio_stats_t stats; int stream_type, gaps, buffered_frames; audio_format_t format;
} audio_diagnostics_t;
enum { AUDIO_STREAM_NONE = 0 };
static struct { stream_t *stream; timing_t timing; buffer_t buffer; } receiver;
static atomic_bool receiver_initialized;
static int lock_calls;
static void audio_receiver_get_stats(audio_stats_t *stats) { stats->value = 7; }
static int audio_buffer_get_frame_count(buffer_t *buffer) {
  (void)buffer; ++lock_calls; return 3;
}
""" + function + r"""
int main(void) {
  audio_diagnostics_t d;
  memset(&d, 0x7f, sizeof(d));
  audio_receiver_get_diagnostics(&d);
  assert(!lock_calls && !d.stats.value && !d.stream_type && !d.buffered_frames);
  atomic_store(&receiver_initialized, true);
  stream_t stream = {.type = 2, .format = {.value = 9}};
  receiver.stream = &stream; receiver.timing.gaps = 4;
  audio_receiver_get_diagnostics(&d);
  assert(lock_calls == 1 && d.stats.value == 7 && d.stream_type == 2);
  assert(d.gaps == 4 && d.buffered_frames == 3 && d.format.value == 9);
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "receiver-diagnostics.c"
            path.write_text(harness)
            binary = Path(temp) / "receiver-diagnostics"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_audio_output_starts_before_network_and_is_not_reinitialized(self):
        source = (ROOT / "main/main.c").read_text()
        helper = source[source.index("static void start_audio_output(void)"):
                        source.index("static void start_airplay_services(void)")]
        helper = helper[:helper.index("#endif")]
        app = source[source.index("void app_main(void)"):]
        self.assertLess(app.index("start_audio_output();"),
                        app.index("wifi_init_apsta(NULL, NULL);"))
        self.assertIn("#ifndef CONFIG_SONY_AUDIO_PLAYER\n"
                      "      if (!wifi_wait_connected(30000))", app)
        harness = r"""
#include <assert.h>
#include <stdbool.h>
static bool s_audio_output_initialized;
static int initializations, starts;
#define ESP_ERROR_CHECK(value) assert((value) == 0)
static int audio_output_init(void) { ++initializations; return 0; }
static void audio_output_start(void) { ++starts; }
""" + helper + r"""
int main(void) {
  start_audio_output();
  assert(initializations == 1 && starts == 1);
  start_audio_output();
  assert(initializations == 1 && starts == 2);
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "early-output.c"
            path.write_text(harness)
            binary = Path(temp) / "early-output"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_wifi_message_requires_fresh_known_disconnected_status(self):
        source = (ROOT / "main/audio/radio.c").read_text()
        function = source[source.index("static bool audio_wifi_connecting(void)"):
                          source.index("#endif", source.index("static bool audio_wifi_connecting(void)"))]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
typedef struct { bool wifi_info_available, wifi_connected; } sony_audio_network_t;
static sony_audio_network_t state;
static bool fresh;
static bool sony_uart_audio_network(sony_audio_network_t *network) {
  *network = state;
  return fresh;
}
""" + function + r"""
int main(void) {
  assert(!audio_wifi_connecting());
  fresh = true;
  assert(!audio_wifi_connecting());
  state.wifi_info_available = true;
  assert(audio_wifi_connecting());
  state.wifi_connected = true;
  assert(!audio_wifi_connecting());
  state.wifi_connected = false;
  fresh = false;
  assert(!audio_wifi_connecting());
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "wifi-status.c"
            path.write_text(harness)
            binary = Path(temp) / "wifi-status"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_audio_standby_selection_is_idempotent(self):
        source = (ROOT / "main/sony_uart_link.c").read_text()
        function = source[source.index("static void audio_receive_selection("):
                          source.index("static void audio_send_status(")]
        harness = r"""
#include "sony_split_protocol.h"
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_ERR_INVALID_ARG = 1 };
typedef struct { char *valuestring; int kind; } cJSON;
static cJSON root, standby = {.kind = 1}, name = {.kind = 2, .valuestring = "Station"},
    url = {.kind = 2, .valuestring = "https://example.test/stream"};
static bool audio_ready = true, audio_has_selection, in_standby;
static bool source_command;
static uint32_t audio_last_selection;
static int audio_meter_mode, updates, selections, acknowledgements, last_ack;
#define atomic_load(p) (*(p))
static cJSON *cJSON_Parse(const char *text) { (void)text; return &root; }
static const cJSON *cJSON_GetObjectItemCaseSensitive(cJSON *r, const char *key) {
  (void)r;
  if (!strcmp(key, "standby")) return in_standby ? &standby : NULL;
  if (!strcmp(key, "name")) return source_command ? NULL : &name;
  if (!strcmp(key, "url")) return source_command ? NULL : &url;
  return NULL;
}
static bool cJSON_IsTrue(const cJSON *p) { return p && p->kind == 1; }
static bool cJSON_IsString(const cJSON *p) { return p && p->kind == 2; }
static void cJSON_Delete(cJSON *p) { (void)p; }
static void radio_audio_set_standby(bool enabled) {
  assert(enabled == in_standby); ++updates;
}
static int radio_select_url(const char *n, const char *u) {
  assert(!strcmp(n, "Station") && !strcmp(u, "https://example.test/stream"));
  ++selections; return ESP_OK;
}
static void sony_audio_meter_mode(int mode) { (void)mode; }
static bool send_split(sony_split_message_t *m) {
  assert(m->type == SONY_SPLIT_ACK);
  last_ack = m->payload[0];
  ++acknowledgements; return true;
}
""" + function + r"""
int main(void) {
  sony_split_message_t m = {.sequence = 10, .length = 2, .payload = "{}"};
  in_standby = true;
  audio_receive_selection(&m); audio_receive_selection(&m);
  assert(updates == 1 && selections == 0 && acknowledgements == 2);
  in_standby = false; m.sequence = 11;
  audio_receive_selection(&m); audio_receive_selection(&m);
  assert(updates == 2 && selections == 1 && acknowledgements == 4);
  source_command = true; m.sequence = 12;
  audio_receive_selection(&m); audio_receive_selection(&m);
  assert(last_ack == 1 && selections == 1 && updates == 2);
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "standby.c"
            path.write_text(harness)
            binary = Path(temp) / "standby"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main"), str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_audio_buffers_start_disabled_and_enable_after_initialization(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "driver").mkdir()
            (directory / "freertos").mkdir()
            (directory / "sdkconfig.h").write_text("")
            (directory / "esp_err.h").write_text(
                "#pragma once\ntypedef int esp_err_t;\n"
                "enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, ESP_ERR_NO_MEM };\n")
            (directory / "esp_rom_sys.h").write_text(
                "#include <stdint.h>\nstatic inline void esp_rom_delay_us(uint32_t us) { (void)us; }\n")
            (directory / "freertos/FreeRTOS.h").write_text(
                "#define portMAX_DELAY 0\n#define pdTRUE 1\n#define pdMS_TO_TICKS(ms) (ms)\n")
            (directory / "freertos/semphr.h").write_text(
                "typedef void *SemaphoreHandle_t;\n"
                "static inline void *xSemaphoreCreateMutex(void) { return (void *)1; }\n"
                "static inline int xSemaphoreTake(void *p, int t) { (void)p; (void)t; return 1; }\n"
                "static inline int xSemaphoreGive(void *p) { (void)p; return 1; }\n")
            (directory / "freertos/task.h").write_text(
                "static inline void vTaskDelay(int ticks) { (void)ticks; }\n")
            (directory / "driver/gpio.h").write_text(r"""
#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef int gpio_num_t;
typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;
enum { GPIO_MODE_OUTPUT };
esp_err_t gpio_set_level(gpio_num_t pin, int level);
esp_err_t gpio_config(const gpio_config_t *config);
""")
            harness = r"""
#include <assert.h>
#include "driver/gpio.h"
static int levels[49], output[49], fail_pin = -1, fail_level, failures;
esp_err_t gpio_set_level(gpio_num_t pin, int level) {
    if (pin == fail_pin && level == fail_level && failures) {
        --failures; return -1;
    }
    levels[pin] = level;
    return ESP_OK;
}
esp_err_t gpio_config(const gpio_config_t *cfg) {
    for (int i = 0; i < 49; ++i) {
        if (!(cfg->pin_bit_mask & (1ULL << i))) continue;
        assert(levels[i] == 0);
        output[i] = 1;
    }
    return ESP_OK;
}
#include "sony_audio_io.c"
int main(void) {
    assert(sony_audio_io_init() == ESP_OK);
    for (int i = 4; i <= 7; ++i) assert(output[i] && !levels[i]);
    assert(output[15] && output[16] && !levels[15] && !levels[16]);
    fail_pin = 16; fail_level = 1; failures = 1;
    assert(sony_audio_io_enable() == -1);
    assert(!levels[15] && !levels[16]);
    fail_pin = 15; fail_level = 1; failures = 1;
    assert(sony_audio_io_enable() == -1);
    assert(!levels[15] && !levels[16]);
    assert(sony_audio_io_enable() == ESP_OK);
    assert(levels[15] && levels[16]);
    return 0;
}
"""
            path = directory / "audio-io.c"
            path.write_text(harness)
            binary = directory / "audio-io"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(directory), "-I", str(ROOT / "main"),
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_settings_sender_retries_and_hostname(self):
        source = (ROOT / "main/sony_uart_link.c").read_text()
        accessors = source[source.index("void sony_uart_settings_changed("):
                           source.index("void sony_uart_presets_changed(")]
        sync = source[source.index("static void settings_sync_hello("):
                      source.index("static void preset_sync_tick(")]
        settings_source = (ROOT / "main/settings.c").read_text()
        normalizer = settings_source[settings_source.index("void settings_device_name_to_hostname("):
                                     settings_source.index("/* ================================================================== */",
                                                           settings_source.index("void settings_device_name_to_hostname("))]
        harness = r"""
#include "sony_split_protocol.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_ERR_NOT_FOUND = 1, ESP_ERR_NVS_NOT_FOUND = 2,
       ESP_MAC_WIFI_STA = 0 };
static void esp_read_mac(uint8_t *mac, int type) {
    (void)type; memset(mac, 1, 6);
}
static atomic_bool audio_ready = true, settings_dirty = true, settings_confirmed;
static int settings_link_lock;
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
static int64_t now = 100, settings_last_hello, settings_next_send;
static int64_t esp_timer_get_time(void) { return now; }
static bool settings_have_controller;
static uint32_t settings_controller_nonce, settings_sequence = 50;
static sony_split_message_t settings_request, sent_message;
static unsigned send_count;
static char device_name[65] = "Sony";
static char wifi_ssid[33] = "Example";
static char wifi_password[65] = "example-password";
static int settings_get_device_name(char *out, size_t size) {
    strlcpy(out, device_name, size); return ESP_OK;
}
static int settings_get_wifi_ssid(char *out, size_t size) {
    if (!wifi_ssid[0]) return ESP_ERR_NOT_FOUND;
    strlcpy(out, wifi_ssid, size); return ESP_OK;
}
static int settings_get_wifi_password(char *out, size_t size) {
    strlcpy(out, wifi_password, size); return ESP_OK;
}
static void sony_uart_settings_lock(void) {}
static void sony_uart_settings_unlock(void) {}
static bool send_split(sony_split_message_t *message) {
    sent_message = *message; ++send_count; return true;
}
""" + normalizer + accessors + sync + r"""
int main(void) {
    char host[32], player[32];
    sony_uart_controller_hostname(host, sizeof(host));
    assert(!strcmp(host, "Sony-CRL"));
    strcpy(device_name, "abcdefghijklmnopqrstuvwxyza-crl");
    sony_uart_controller_hostname(host, sizeof(host));
    settings_device_name_to_hostname(device_name, player, sizeof(player));
    assert(strlen(host) <= 31 && strcasecmp(host, player));
    assert(!strcmp(host + strlen(host) - 4, "-CRL"));
    strcpy(device_name, "Sony");
    settings_sync_tick(now); assert(!send_count);
    sony_split_message_t hello = {.type = SONY_SPLIT_SETTINGS_HELLO, .sequence = 123};
    settings_sync_hello(&hello);
    settings_sync_tick(now);
    assert(send_count == 1 && sent_message.type == SONY_SPLIT_SETTINGS_SET);
    sony_split_settings_t decoded;
    assert(sony_split_settings_decode(sent_message.payload, sent_message.length, &decoded));
    assert(!strcmp(decoded.hostname, "Sony-CRL") && decoded.has_wifi &&
           !strcmp(decoded.ssid, "Example") && !strcmp(decoded.password, "example-password"));
    uint32_t old = sent_message.sequence;
    now += 2000000; settings_sync_tick(now);
    assert(send_count == 2 && sent_message.sequence == old);
    strcpy(wifi_password, "new-password"); sony_uart_settings_changed();
    sony_split_message_t ack = {.type = SONY_SPLIT_SETTINGS_ACK, .sequence = old, .length = 1};
    settings_sync_ack(&ack); assert(!sony_uart_settings_synced());
    now += 2000000; settings_sync_tick(now);
    assert(send_count == 3 && sent_message.sequence != old);
    settings_sync_ack(&ack); assert(!sony_uart_settings_synced());
    ack.sequence = sent_message.sequence; settings_sync_ack(&ack);
    assert(sony_uart_settings_synced() && !settings_request.type);
    now += 16000000; assert(!sony_uart_settings_synced());
    settings_sync_hello(&hello);
    settings_sync_tick(now); assert(send_count == 3);
    hello.sequence = 124; settings_sync_hello(&hello);
    settings_sync_tick(now); assert(send_count == 4);
    assert(sony_split_settings_decode(sent_message.payload, sent_message.length, &decoded));
    assert(!strcmp(decoded.password, "new-password"));
    now += 16000000; settings_sync_tick(now);
    assert(!settings_request.type && atomic_load(&settings_dirty));
    settings_sync_hello(&hello);
    settings_sync_tick(now); assert(send_count == 5);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "settings.c"
            path.write_text(harness)
            binary = Path(temp) / "settings"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main"), str(path),
                            str(ROOT / "main/sony_split_protocol.c"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_controller_applies_settings_idempotently(self):
        source = (ROOT / "main/sony_split_controller.c").read_text()
        receive = source[source.index("static void receive_settings("):
                         source.index("static void receive_analog_ack(")]
        harness = r"""
#include "sony_split_protocol.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = 1, UART_NUM_1 = 1 };
#define pdMS_TO_TICKS(t) (t)
static atomic_bool settings_ready;
static bool settings_reboot_needed;
static char name[65] = "Old", ssid[33] = "Old", password[65] = "old";
static int writes, restarts, fail_name;
static sony_split_message_t ack;
static int settings_get_device_name(char *out, size_t n) { strlcpy(out,name,n); return ESP_OK; }
static int settings_get_wifi_ssid(char *out, size_t n) { strlcpy(out,ssid,n); return ESP_OK; }
static int settings_get_wifi_password(char *out, size_t n) { strlcpy(out,password,n); return ESP_OK; }
static int settings_set_wifi_credentials(const char *s, const char *p) {
    strlcpy(ssid,s,sizeof(ssid)); strlcpy(password,p,sizeof(password)); ++writes; return ESP_OK;
}
static int settings_set_device_name(const char *s) {
    if (fail_name) return ESP_FAIL;
    strlcpy(name,s,sizeof(name)); ++writes; return ESP_OK;
}
static int uart_write_bytes(int uart, const void *buf, size_t len) {
    (void)uart; sony_split_parser_t parser = {0};
    for (size_t i = 0; i < len; ++i) sony_split_feed(&parser, ((const uint8_t *)buf)[i], &ack);
    return (int)len;
}
static void uart_wait_tx_done(int uart, int ticks) { (void)uart; (void)ticks; }
static void vTaskDelay(int ticks) { (void)ticks; }
static void esp_restart(void) { ++restarts; }
""" + receive + r"""
int main(void) {
    sony_split_message_t message = {.type = SONY_SPLIT_SETTINGS_SET, .sequence = 99};
    sony_split_settings_t config = {.hostname = "Sony-CRL", .ssid = "Example",
                                   .password = "example", .has_wifi = true};
    message.length = sony_split_settings_encode(message.payload, sizeof(message.payload), &config);
    receive_settings(&message); assert(!writes && !restarts);
    atomic_store(&settings_ready, true);
    fail_name = 1; receive_settings(&message);
    assert(writes == 1 && !restarts && ack.payload[0] == 1);
    fail_name = 0; receive_settings(&message);
    assert(writes == 2 && restarts == 1 && ack.payload[0] == 0 && ack.sequence == 99);
    settings_reboot_needed = false; receive_settings(&message);
    assert(writes == 2 && restarts == 1);
    config.has_wifi = false; config.ssid[0] = config.password[0] = 0;
    strcpy(config.hostname, "Other-CRL");
    message.length = sony_split_settings_encode(message.payload, sizeof(message.payload), &config);
    receive_settings(&message);
    assert(!strcmp(ssid, "Example") && !strcmp(password, "example") && restarts == 2);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "controller.c"
            path.write_text(harness)
            binary = Path(temp) / "controller"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main"), str(path),
                            str(ROOT / "main/sony_split_protocol.c"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_audio_output_ready_playback_and_channel_change(self):
        source = (ROOT / "main/sony_split_controller.c").read_text()
        function = source[source.index("typedef struct {\n  bool release_relay"):
                          source.index("static void link_task(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
static int lock;
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
static int64_t last_status;
static uint32_t last_status_sequence, wanted_sequence;
static bool wanted_standby, last_status_playing, last_status_filter_ready;
""" + function + r"""
int main(void) {
    audio_output_state_t s = audio_output_state(1000000);
    assert(!s.release_relay && !s.digital && !s.playing);
    last_status = 1; last_status_playing = true;
    wanted_sequence = last_status_sequence = 10;
    s = audio_output_state(1000000);
    assert(!s.release_relay && !s.digital && !s.playing);
    last_status_filter_ready = true;
    s = audio_output_state(999999);
    assert(!s.release_relay && s.digital && s.playing);
    s = audio_output_state(1000000);
    assert(s.release_relay && s.digital && s.playing);
    ++wanted_sequence;
    s = audio_output_state(1000001);
    assert(!s.release_relay && s.digital && !s.playing);
    last_status_sequence = wanted_sequence;
    last_status_playing = false;
    s = audio_output_state(1000001);
    assert(s.release_relay && s.digital && !s.playing);
    last_status_playing = true;
    s = audio_output_state(3000001);
    assert(!s.release_relay && !s.digital && !s.playing);
    s = audio_output_state(0);
    assert(!s.release_relay && !s.digital && !s.playing);
    wanted_standby = true;
    s = audio_output_state(1000001);
    assert(!s.release_relay && !s.digital && !s.playing);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "audio-control.c"
            path.write_text(harness)
            binary = Path(temp) / "audio-control"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_controller_never_requests_startup_sound(self):
        source = (ROOT / "main/sony_split_controller.c").read_text()
        self.assertNotIn("SONY_SPLIT_STARTUP_PREPARE", source)
        self.assertNotIn("SONY_SPLIT_STARTUP_START", source)

    def test_preset_retries_and_stale_replies(self):
        source = (ROOT / "main/sony_uart_link.c").read_text()
        functions = source[source.index("static void preset_sync_tick("):
                           source.index("static void audio_receive_selection(")]
        harness = r"""
#include "sony_split_protocol.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_ERR_INVALID_STATE = 1 };
typedef struct { char name[64], url[512]; } radio_preset_t;
static atomic_bool audio_ready = true, presets_changed;
static int preset_link_lock;
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
static int64_t now, preset_last_reply, preset_next_send;
static int64_t esp_timer_get_time(void) { return now; }
static sony_split_message_t preset_request, sent_message;
static radio_preset_t preset_sent, values[16];
static bool pending[16];
static uint32_t preset_sequence = 100;
static unsigned preset_cursor = 1, send_count;
static bool send_split(sony_split_message_t *message) {
    sent_message = *message; ++send_count; return true;
}
static esp_err_t radio_preset_read(unsigned n, radio_preset_t *out, bool *dirty) {
    *out = values[n - 1]; *dirty = pending[n - 1]; return ESP_OK;
}
static esp_err_t radio_preset_write(unsigned n, const radio_preset_t *value, bool local) {
    (void)local;
    if (pending[n - 1]) return ESP_ERR_INVALID_STATE;
    values[n - 1] = *value; return ESP_OK;
}
static esp_err_t radio_preset_ack(unsigned n, const radio_preset_t *value) {
    if (!pending[n - 1] || strcmp(value->name, values[n - 1].name) ||
        strcmp(value->url, values[n - 1].url)) return ESP_ERR_INVALID_STATE;
    pending[n - 1] = false; return ESP_OK;
}
""" + functions + r"""
int main(void) {
    preset_sync_tick(now);
    assert(sent_message.type == SONY_SPLIT_PRESET_GET && sent_message.payload[0] == 1);
    uint32_t get = sent_message.sequence;
    preset_sync_tick(now + 999999); assert(send_count == 1);
    now += 1000000; preset_sync_tick(now);
    assert(send_count == 2 && sent_message.sequence == get);
    values[0] = (radio_preset_t){"Local", "https://example.com/local"};
    pending[0] = true; atomic_store(&presets_changed, true);
    preset_sync_tick(now);
    assert(sent_message.type == SONY_SPLIT_PRESET_SET && sent_message.sequence != get);
    uint32_t set = sent_message.sequence;
    sony_split_message_t reply = {.type = SONY_SPLIT_PRESET_VALUE, .sequence = get};
    reply.length = sony_split_preset_encode(reply.payload, sizeof(reply.payload), 1,
                                            "Old", "https://example.com/old");
    preset_sync_receive(&reply);
    assert(pending[0] && !strcmp(values[0].name, "Local"));
    reply.type = SONY_SPLIT_PRESET_ACK; reply.sequence = set;
    reply.length = 2; reply.payload[0] = 2; reply.payload[1] = 0;
    preset_sync_receive(&reply); assert(pending[0]);
    reply.payload[0] = 1; reply.payload[1] = 1;
    preset_sync_receive(&reply); assert(pending[0]);
    values[0] = (radio_preset_t){"Newer", "https://example.com/newer"};
    reply.payload[1] = 0;
    preset_sync_receive(&reply); assert(pending[0]);
    now += 1000000; preset_sync_tick(now);
    assert(sent_message.type == SONY_SPLIT_PRESET_SET && sent_message.sequence != set);
    reply.sequence = set; preset_sync_receive(&reply); assert(pending[0]);
    reply.sequence = sent_message.sequence; preset_sync_receive(&reply); assert(!pending[0]);
    now += 1000000; preset_sync_tick(now);
    assert(sent_message.type == SONY_SPLIT_PRESET_GET && sent_message.payload[0] == 2);
    reply.type = SONY_SPLIT_PRESET_VALUE; reply.sequence = sent_message.sequence;
    reply.length = sony_split_preset_encode(reply.payload, sizeof(reply.payload), 2,
                                            "Controller", "https://example.com/controller");
    preset_sync_receive(&reply);
    assert(!strcmp(values[1].name, "Controller"));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "sync.c"
            path.write_text(harness)
            binary = Path(temp) / "sync"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main"), str(path),
                            str(ROOT / "main/sony_split_protocol.c"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_fragmentation_noise_corruption_and_resynchronization(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "uart"
            subprocess.run(
                ["cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 "-I", str(ROOT / "main"), str(ROOT / "tests/test_sony_uart.c"),
                 str(ROOT / "main/sony_uart_protocol.c"), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], check=True)

    def test_split_frames_bounds_and_recovery(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "split"
            subprocess.run(
                ["cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 "-I", str(ROOT / "main"), str(ROOT / "tests/test_sony_split_protocol.c"),
                 str(ROOT / "main/sony_split_protocol.c"), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], check=True)
