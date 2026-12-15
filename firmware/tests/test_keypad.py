import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class KeypadConfigurationTests(unittest.TestCase):
    def test_stuck_bus_recovery_and_saved_scan_restore(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        bus = source[source.index("static esp_err_t bus_start(void)"):
                     source.index("static void bus_stop(void)")]
        restore = source[source.index("static esp_err_t restore_scan(void)"):
                         source.index("static void keypad_task(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, KEYPAD_SDA, KEYPAD_SCL };
static bool scanning, restore_on_boot, virtual_enabled;
static int sda = 1, release_after, clocks, configured, clock_error;
static void bus_delay(void) {}
static void gpio_set_level(int pin, int value) { (void)pin; (void)value; }
static int gpio_get_level(int pin) { assert(pin == KEYPAD_SDA); return sda; }
static int clock_high(void) {
    ++clocks;
    if (release_after && clocks >= release_after) sda = 1;
    return clock_error;
}
static int configure_scan(unsigned rows, unsigned columns) {
    assert(rows == 6 && columns == 9); ++configured; scanning = true;
    return ESP_OK;
}
""" + bus + restore + r"""
int main(void) {
    assert(bus_start() == ESP_OK && clocks == 1);
    sda = 0; clocks = 0; release_after = 4;
    assert(bus_start() == ESP_OK && clocks == 5);
    sda = 0; clocks = 0; release_after = 0;
    assert(bus_start() == ESP_ERR_INVALID_STATE && clocks == 11);
    clock_error = ESP_ERR_TIMEOUT;
    assert(bus_start() == ESP_ERR_TIMEOUT);
    assert(restore_scan() == ESP_OK && configured == 0);
    restore_on_boot = true; virtual_enabled = true;
    assert(restore_scan() == ESP_OK && configured == 0);
    virtual_enabled = false;
    assert(restore_scan() == ESP_OK && configured == 1 && scanning);
    assert(restore_scan() == ESP_OK && configured == 1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "recovery.c"
            path.write_text(harness)
            binary = Path(temp) / "recovery"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_split_controller_observed_matrix_and_actions(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        decoder = source[source.index("#ifdef CONFIG_SONY_SPLIT_CONTROLLER\n/* The production matrix"):
                         source.index("static void bus_delay(void)")]
        harness = r"""
#define CONFIG_SONY_SPLIT_CONTROLLER 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
""" + decoder + r"""
static unsigned code_for(const char *name) {
    for (unsigned i = 0; i < sizeof(key_bindings) / sizeof(key_bindings[0]); ++i)
        if (!strcmp(key_bindings[i].name, name)) return key_bindings[i].code;
    return 0;
}
static int press(unsigned code) {
    display_button_reset(&display_button, 0);
    assert(display_button_poll(&display_button, 200) == -1);
    display_button_event(&display_button, code | 0x80, 300);
    assert(display_button_poll(&display_button, 360) == -1);
    display_button_event(&display_button, code, 500);
    return display_button_poll(&display_button, 560);
}
int main(void) {
    (void)virtual_button;
    assert(code_for("DISPLAY MODE") == 21 && press(21) == 0);
    assert(code_for("CHECK") == 54 && press(54) == BUTTON_CHECK_ACTION);
    assert(code_for("1") == 34 && press(34) == BUTTON_MENU_ACTION + 5);
    assert(code_for("5") == 38 && press(38) == BUTTON_MENU_ACTION + 1);
    assert(code_for("8") == 35 && press(35) == BUTTON_MENU_ACTION + 9);
    assert(code_for("9") == 44 && press(44) == BUTTON_MENU_ACTION + 15);
    assert(code_for("MEMORY") == 28 && press(28) == BUTTON_MENU_ACTION + 51);
    assert(code_for("NEWS") == 4 && press(4) == BUTTON_MENU_ACTION + 35);
    assert(code_for("VARIED") == 14 && press(14) == BUTTON_MENU_ACTION + 45);
    assert(code_for("DIRECT") == 53 && press(53) == BUTTON_MENU_ACTION + 26);
    assert(code_for("LNC") == 52 && press(52) == BUTTON_MENU_ACTION + 27);
    assert(code_for("FINE -") == 56 && code_for("FINE +") == 57);
    assert(press(code_for("MONO MODE")) == BUTTON_ANALOG_ACTION);
    display_button_reset(&display_button, 0);
    assert(display_button_poll(&display_button, 200) == -1);
    display_button_event(&display_button, 53 | 0x80, 300);
    assert(display_button_poll(&display_button, 360) == -1);
    assert(display_button_poll(&display_button, 1300) == BUTTON_MENU_HELD + 26);
    display_button_event(&display_button, 53, 1400);
    assert(display_button_poll(&display_button, 1460) == -1);
    for (unsigned i = 0; i < sizeof(key_bindings) / sizeof(key_bindings[0]); ++i)
        for (unsigned j = i + 1; j < sizeof(key_bindings) / sizeof(key_bindings[0]); ++j)
            assert(key_bindings[i].code != key_bindings[j].code);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "split-keys.c"
            path.write_text(harness)
            binary = Path(temp) / "split-keys"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_virtual_display_actions_use_preview_without_resetting_manual_outputs(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        decoder = source[source.index("#ifdef CONFIG_SONY_SPLIT_CONTROLLER\n/* The production matrix"):
                         source.index("static void bus_delay(void)")]
        dispatch = source[source.index("static void record_key("):
                          source.index("static esp_err_t disable_scan(void)")]
        harness = r"""
#define CONFIG_SONY_SPLIT_CONTROLLER 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
enum { EVENT_CAPACITY = 32 };
typedef struct { uint32_t sequence; uint8_t raw; int64_t time_ms; bool virtual_input; } key_event_t;
static key_event_t events[EVENT_CAPACITY];
static uint32_t sequence;
static bool virtual_enabled, preview_active;
static int64_t virtual_seen_ms;
static int virtual_check, virtual_display, physical_check, physical_display, stops, checks, cancels;
static int sony_screen_virtual_check(void) { ++virtual_check; return 0; }
static int sony_screen_virtual_display_button(bool hold) { (void)hold; ++virtual_display; return 0; }
static int sony_screen_start_from_check(void) { ++physical_check; return 0; }
static int sony_screen_display_button_press(bool hold) { (void)hold; ++physical_display; return 0; }
static int radio_select_preset(unsigned n) { (void)n; return 0; }
static bool sony_screen_is_preview(void) { return preview_active; }
static bool sony_screen_is_running(void) { return preview_active; }
static bool sony_uart_standby_requested(void) { return false; }
static int analog_toggles;
static void sony_uart_toggle_analog(void) { ++analog_toggles; }
static void sony_screen_stop(void) { ++stops; }
static void sony_controller_menu_key(unsigned code, bool held) { (void)code; (void)held; }
static void sony_controller_check_start(void) { ++checks; }
static void sony_controller_check_cancel(void) { ++cancels; }
""" + decoder + dispatch + r"""
int main(void) {
    virtual_enabled = true;
    dispatch_button(BUTTON_ANALOG_ACTION, false);
    assert(analog_toggles == 1);
    dispatch_button(BUTTON_CHECK_ACTION, true); dispatch_button(0, true); dispatch_button(1, true);
    assert(virtual_check == 1 && virtual_display == 2 && checks == 1 && cancels == 2);
    assert(!physical_check && !physical_display);
    virtual_seen_ms = 0; preview_active = false;
    record_key(0xba, 1, true, true);
    poll_virtual(7000);
    assert(!virtual_enabled && !stops);
    virtual_enabled = true; preview_active = true; virtual_seen_ms = 0;
    poll_virtual(7000);
    assert(!virtual_enabled && stops == 1);
    dispatch_button(BUTTON_CHECK_ACTION, false); dispatch_button(0, false);
    assert(physical_check == 0 && physical_display == 1 && checks == 2);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "virtual-preview.c"
            path.write_text(harness)
            binary = Path(temp) / "virtual-preview"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_production_and_legacy_bus_configuration(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        pins = source[source.index("enum {\n  KEYPAD_ADDR"):
                      source.index("typedef struct {")]
        init = source[source.index("esp_err_t sony_keypad_init(void)"):
                      source.index("static esp_err_t status_handler(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define ESP_OK 0
#define ESP_ERR_NO_MEM 1
#define NVS_READONLY 0
#define pdPASS 1
typedef int esp_err_t;
typedef int nvs_handle_t;
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en; } gpio_config_t;
enum { GPIO_MODE_INPUT, GPIO_MODE_INPUT_OUTPUT_OD, GPIO_PULLUP_DISABLE, GPIO_PULLDOWN_DISABLE };
static void *lock;
static bool restore_on_boot;
static int levels[49], modes[49], touched[49];
static void *xSemaphoreCreateMutex(void) { return (void *)1; }
static esp_err_t gpio_set_level(int pin, int value) {
    assert(value == 1);
    levels[pin] = value;
    return ESP_OK;
}
static esp_err_t gpio_config(const gpio_config_t *cfg) {
    assert(cfg->pull_up_en == GPIO_PULLUP_DISABLE && cfg->pull_down_en == GPIO_PULLDOWN_DISABLE);
    for (int i = 0; i < 49; ++i) if (cfg->pin_bit_mask & (1ULL << i)) {
        modes[i] = cfg->mode; touched[i] = 1;
    }
    return ESP_OK;
}
static esp_err_t nvs_open(const char *n, int m, nvs_handle_t *h) {
    (void)n; (void)m; (void)h; return -1;
}
static esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v) {
    (void)h; (void)k; (void)v; return -1;
}
static void nvs_close(nvs_handle_t h) { (void)h; }
static esp_err_t disable_scan(void) { return -1; }
static esp_err_t configure_scan(int r, int c) { (void)r; (void)c; return ESP_OK; }
static void keypad_task(void *p) { (void)p; }
static int xTaskCreatePinnedToCore(void (*f)(void *), const char *n, int s,
    void *p, int pri, void *h, int core) {
    (void)f; (void)n; (void)s; (void)p; (void)pri; (void)h; (void)core; return pdPASS;
}
""" + pins + init + r"""
int main(void) {
    assert(sony_keypad_init() == ESP_OK);
#ifdef CONFIG_SONY_SPLIT_CONTROLLER
    assert(KEYPAD_SDA == 42 && KEYPAD_SCL == 41);
    assert(touched[1] && levels[1] && modes[1] == GPIO_MODE_INPUT_OUTPUT_OD);
    assert(touched[2] && modes[2] == GPIO_MODE_INPUT);
    assert(!touched[9] && !touched[10]);
#else
    assert(KEYPAD_SDA == 10 && KEYPAD_SCL == 9);
    assert(!touched[1] && !touched[2]);
#endif
    assert(touched[KEYPAD_SDA] && touched[KEYPAD_SCL]);
    assert(levels[KEYPAD_SDA] && levels[KEYPAD_SCL]);
    assert(modes[KEYPAD_SDA] == GPIO_MODE_INPUT_OUTPUT_OD);
    assert(modes[KEYPAD_SCL] == GPIO_MODE_INPUT_OUTPUT_OD);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "keypad-pins.c"
            path.write_text(harness)
            for production in (False, True):
                binary = Path(temp) / ("production" if production else "bench")
                command = ["cc", "-Wall", "-Wextra", "-Werror"]
                if production:
                    command.append("-DCONFIG_SONY_SPLIT_CONTROLLER")
                subprocess.run(command + [str(path), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)

    def test_virtual_and_physical_events_share_actions_and_lost_lease_cancels(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        decoder = source[source.index("#ifdef CONFIG_SONY_SPLIT_CONTROLLER\n/* The production matrix"):
                         source.index("static void bus_delay(void)")]
        dispatch = source[source.index("static void record_key("):
                          source.index("static esp_err_t disable_scan(void)")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
enum { EVENT_CAPACITY = 32 };
typedef struct {
    uint32_t sequence;
    uint8_t raw;
    int64_t time_ms;
    bool virtual_input;
} key_event_t;
static key_event_t events[EVENT_CAPACITY];
static uint32_t sequence;
static bool virtual_enabled;
static int64_t virtual_seen_ms;
static int actions[16], count, stops;
static int sony_screen_start_from_check(void) { actions[count++] = 18; return 0; }
static int radio_select_preset(unsigned number) { actions[count++] = number + 1; return 0; }
static int sony_screen_display_button_press(bool long_press) {
    actions[count++] = long_press; return 0;
}
static void sony_screen_stop(void) { ++stops; }
""" + decoder + dispatch + r"""
static void tick(bool virtual_input, int64_t now) {
    if (virtual_input) poll_virtual(now);
    else dispatch_button(display_button_poll(&display_button, now), false);
}
int main(void) {
    for (unsigned source = 0; source < 2; ++source) {
        count = 0;
        virtual_enabled = source;
        virtual_seen_ms = 0;
        display_button_reset(&display_button, 0);
        tick(source, 200);
        record_key(0xba, 300, source, true);
        tick(source, 360);
        tick(source, 1500);
        record_key(0x3a, 1600, source, true);
        tick(source, 1660);
        assert(count == 1 && actions[0] == 1);
        record_key(0x99, 2500, source, true);
        tick(source, 2560);
        record_key(0x19, 2600, source, true);
        tick(source, 2660);
        assert(count == 2 && actions[1] == 18);
        record_key(0x89, 3500, source, true);
        tick(source, 3560);
        record_key(0x09, 3700, source, true);
        tick(source, 3760);
        assert(count == 3 && actions[2] == 9);
        record_key(0xa3, 4000, source, true);
        tick(source, 4060);
        record_key(0x23, 4200, source, true);
        tick(source, 4260);
        assert(count == 3);
        assert(events[(sequence - 1) % EVENT_CAPACITY].virtual_input == (bool)source);
    }
    record_key(0xba, 5000, true, true);
    virtual_seen_ms = 5000;
    virtual_enabled = true;
    poll_virtual(11001);
    assert(!virtual_enabled && stops == 1 && count == 3);
    assert(!display_button.down[0] && !display_button.down[1]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "virtual.c"
            path.write_text(harness)
            binary = Path(temp) / "virtual"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_matrix_selection_and_failure_cleanup(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        functions = source[source.index("static esp_err_t disable_scan(void)"):
                           source.index("static esp_err_t restore_scan(void)")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef int esp_err_t;
enum { ESP_OK = 0, REG_CFG = 1, REG_KP_ROW = 0x1d,
       REG_KP_COL = 0x1e, REG_KP_COL_HI = 0x1f };
static bool scanning;
static unsigned rows, columns, writes, fail_write;
static uint8_t registers[256];
static int display_button;
static int64_t esp_timer_get_time(void) { return 0; }
static void display_button_reset(int *button, int64_t now) {
    (void)button; (void)now;
}
static esp_err_t read_reg(uint8_t reg, uint8_t *value) {
    *value = registers[reg];
    return ESP_OK;
}
static esp_err_t write_reg(uint8_t reg, uint8_t value) {
    ++writes;
    if (writes == fail_write) return 7;
    registers[reg] = value;
    return ESP_OK;
}
"""
        harness += functions + r"""
int main(void) {
    registers[REG_CFG] = 0x20;
    assert(configure_scan(8, 10) == ESP_OK);
    assert(scanning && rows == 8 && columns == 10);
    assert(registers[REG_KP_ROW] == 255);
    assert(registers[REG_KP_COL] == 255);
    assert(registers[REG_KP_COL_HI] == 3);
    assert(registers[REG_CFG] == 0x29);
    assert(disable_scan() == ESP_OK);
    assert(!scanning && !rows && !columns);
    assert(!registers[REG_KP_ROW] && !registers[REG_KP_COL]
           && !registers[REG_KP_COL_HI]);
    writes = 0; fail_write = 3;
    assert(configure_scan(4, 4) == 7);
    assert(!scanning && !registers[REG_KP_ROW] && !registers[REG_KP_COL]
           && !registers[REG_KP_COL_HI]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "keypad.c"
            path.write_text(harness)
            binary = Path(temp) / "keypad"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_display_button_debounce_and_ghost_suppression(self):
        source = (ROOT / "main/sony_keypad.c").read_text()
        functions = source[source.index("#ifdef CONFIG_SONY_SPLIT_CONTROLLER\n/* The production matrix"):
                           source.index("static void bus_delay(void)")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
""" + functions + r"""
int main(void) {
    display_button_t *b = &display_button;
    display_button_reset(b, 0);
    display_button_event(b, 0xba, 10);
    display_button_event(b, 0x3a, 30);
    assert(display_button_poll(b, 229) == -1);
    assert(display_button_poll(b, 230) == -1 && b->armed);
    display_button_event(b, 0xba, 300);
    assert(display_button_poll(b, 360) == -1);
    display_button_event(b, 0x3a, 500);
    assert(display_button_poll(b, 559) == -1);
    assert(display_button_poll(b, 560) == 0);
    assert(display_button_poll(b, 600) == -1);
    display_button_event(b, 0xba, 700);
    assert(display_button_poll(b, 760) == -1);
    assert(display_button_poll(b, 1899) == -1);
    assert(display_button_poll(b, 1900) == 1);
    assert(display_button_poll(b, 1905) == -1);
    display_button_event(b, 0x3a, 1910);
    assert(display_button_poll(b, 1970) == -1);
    display_button_event(b, 0xba, 2000);
    display_button_event(b, 0x3a, 2030);
    assert(display_button_poll(b, 2090) == -1);
    display_button_event(b, 0xb3, 2100);
    display_button_event(b, 0xba, 2100);
    assert(display_button_poll(b, 2160) == -1);
    display_button_event(b, 0xb3 & 0x7f, 2300);
    display_button_event(b, 0x3a, 2300);
    assert(display_button_poll(b, 2360) == -1);
    display_button_event(b, 0xba, 2400);
    assert(display_button_poll(b, 2460) == -1);
    display_button_event(b, 0xb3, 2500);
    display_button_event(b, 0x33, 2550);
    display_button_event(b, 0x3a, 2600);
    display_button_event(b, 0xba, 2620);
    display_button_event(b, 0x3a, 2640);
    assert(display_button_poll(b, 2700) == -1);
    display_button_event(b, 0xba, 2800);
    assert(display_button_poll(b, 2860) == -1);
    display_button_reset(b, 2900);
    display_button_event(b, 0x3a, 3000);
    assert(display_button_poll(b, 3200) == -1);
    static const unsigned codes[] = {5, 6, 7, 8, 1, 2, 3, 9,
                                     15, 16, 17, 18, 11, 12, 13, 19};
    int64_t now = 4000;
    for (unsigned i = 0; i < 16; ++i) {
        display_button_reset(b, now);
        assert(display_button_poll(b, now + 200) == -1);
        display_button_event(b, 0x80 | codes[i], now + 300);
        assert(display_button_poll(b, now + 360) == -1);
        display_button_event(b, codes[i], now + 500);
        assert(display_button_poll(b, now + 560) == (int)i + 2);
        assert(display_button_poll(b, now + 620) == -1);
        now += 1000;
    }
    /* A second key or a full-row ghost prevents selecting any preset. */
    display_button_reset(b, now);
    display_button_poll(b, now + 200);
    for (unsigned code = 1; code <= 9; ++code)
        display_button_event(b, 0x80 | code, now + 300);
    display_button_poll(b, now + 360);
    for (unsigned code = 1; code <= 9; ++code)
        display_button_event(b, code, now + 500);
    assert(display_button_poll(b, now + 560) == -1);
    /* A bounced first key must not block a later, different preset. */
    display_button_event(b, 0x85, now + 700);
    display_button_event(b, 5, now + 710);
    display_button_poll(b, now + 770);
    display_button_event(b, 0x86, now + 800);
    display_button_poll(b, now + 860);
    display_button_event(b, 6, now + 1000);
    assert(display_button_poll(b, now + 1060) == 3);
    /* Reset on overflow/error while held cannot select a preset. */
    display_button_event(b, 0x85, now + 1200);
    display_button_poll(b, now + 1260);
    display_button_reset(b, now + 1300);
    display_button_event(b, 5, now + 1400);
    assert(display_button_poll(b, now + 1600) == -1);
    display_button_reset(b, now + 2000);
    display_button_poll(b, now + 2200);
    display_button_event(b, 0x99, now + 2300);
    display_button_poll(b, now + 2360);
    display_button_event(b, 25, now + 2500);
    assert(display_button_poll(b, now + 2560) == BUTTON_CHECK_ACTION);
    assert(display_button_poll(b, now + 2700) == -1);
    display_button_event(b, 0x99, now + 2800);
    display_button_poll(b, now + 2860);
    display_button_event(b, 0x85, now + 2900);
    display_button_event(b, 5, now + 2950);
    display_button_event(b, 25, now + 3000);
    assert(display_button_poll(b, now + 3060) == -1);
    display_button_reset(b, now + 4000);
    display_button_poll(b, now + 4200);
    display_button_event(b, 0xba, now + 4300);
    display_button_poll(b, now + 4360);
    display_button_event(b, 0x85, now + 4400);
    assert(display_button_poll(b, now + 5500) == -1);
    display_button_event(b, 5, now + 5550);
    display_button_event(b, 58, now + 5600);
    assert(display_button_poll(b, now + 5660) == -1);
    display_button_reset(b, now + 6000);
    display_button_poll(b, now + 6200);
    display_button_event(b, 0xba, now + 6300);
    display_button_poll(b, now + 6360);
    display_button_reset(b, now + 7000);
    assert(display_button_poll(b, now + 7600) == -1);
    display_button_event(b, 58, now + 7700);
    assert(display_button_poll(b, now + 8000) == -1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "button.c"
            path.write_text(harness)
            binary = Path(temp) / "button"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
