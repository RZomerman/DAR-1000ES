import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run_harness(source):
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "panic.c"
        path.write_text(source)
        binary = Path(temp) / "panic"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(path), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


class ControllerPanicTests(unittest.TestCase):
    def test_reclaims_only_completed_scan_descriptors(self):
        source = (ROOT / "main/sony_capture_replay.c").read_text()
        hooks = source[source.index("static sony_scan_engine_t *dma_engine;"):
                       source.index("static bool transfer_done(")]
        wait = source[source.index("static esp_err_t wait_for_buffer("):
                      source.index("static void held_delay(")]
        run_harness(r"""
#define CONFIG_SONY_SPLIT_CONTROLLER 1
#if 1
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG, pdFALSE };
typedef struct { int owners[4]; } link_t;
typedef link_t *gdma_link_list_handle_t;
typedef enum { GDMA_LLI_OWNER_CPU, GDMA_LLI_OWNER_DMA } gdma_lli_owner_t;
typedef struct { const void *buffer; } gdma_buffer_mount_config_t;
typedef struct {
    void *buffers[2];
    unsigned in_flight;
    gdma_link_list_handle_t dma_link;
    int dma_end_index;
} sony_scan_engine_t;
static int complete, mount_error, writes;
#define pdMS_TO_TICKS(x) (x)
static int ulTaskNotifyTake(int clear, int timeout) {
    (void)clear; (void)timeout; return complete;
}
esp_err_t gdma_link_get_owner(link_t *list, int i, gdma_lli_owner_t *owner) {
    assert(complete); *owner = list->owners[i]; return ESP_OK;
}
esp_err_t gdma_link_set_owner(link_t *list, int i, gdma_lli_owner_t owner) {
    assert(complete && owner == GDMA_LLI_OWNER_CPU);
    list->owners[i] = owner; ++writes; return ESP_OK;
}
""" + hooks + r"""
esp_err_t __real_gdma_link_mount_buffers(link_t *list, int start,
    const gdma_buffer_mount_config_t *buffers, size_t count, int *end) {
    (void)list; (void)start; (void)buffers; (void)count;
    *end = 2; return mount_error;
}
""" + wait + r"""
int main(void) {
    int buffer;
    link_t list = {.owners = {1, 1, 0, 1}};
    sony_scan_engine_t engine = {.buffers = {&buffer, NULL}};
    gdma_buffer_mount_config_t config = {.buffer = &buffer};
    dma_engine = &engine;
    int end = -1;
    assert(__wrap_gdma_link_mount_buffers(&list, 0, &config, 1, &end) == ESP_OK);
    assert(end == 2 && engine.dma_link == &list && engine.dma_end_index == 2);
    assert(!writes && !sony_scan_dma_reclaims());
    assert(wait_for_buffer(&engine) == ESP_OK && !writes);
    engine.in_flight = 1;
    assert(wait_for_buffer(&engine) == ESP_ERR_TIMEOUT && !writes);
    complete = 1;
    assert(wait_for_buffer(&engine) == ESP_OK && !engine.in_flight);
    assert(writes == 2 && sony_scan_dma_reclaims() == 2);
    assert(!list.owners[0] && !list.owners[1] && list.owners[3]);
    mount_error = ESP_ERR_INVALID_ARG;
    assert(__wrap_gdma_link_mount_buffers(&list, 0, &config, 1, &end) == mount_error);
    assert(sony_scan_dma_mount_errors() == 1);
    config.buffer = &list;
    assert(__wrap_gdma_link_mount_buffers(&list, 0, &config, 1, &end) == mount_error);
    assert(sony_scan_dma_mount_errors() == 1);
    return 0;
}
""")

    def test_interrupt_logs_bypass_stdio_and_task_mutex(self):
        source = (ROOT / "main/network/log_stream.c").read_text()
        hook = source[source.index("static int log_vprintf_hook("):
                      source.index("/* ------------------------------------------------------------------ */\n/*  WebSocket handler")]
        run_harness(r"""
#include <assert.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
static bool in_isr;
static int rom_calls, uart_calls, ring_calls, mutex_calls;
enum { pdTRUE = 1 };
static int s_mutex;
static int xPortInIsrContext(void) { return in_isr; }
static int esp_rom_vprintf(const char *fmt, va_list args) {
    (void)fmt; assert(in_isr && va_arg(args, int) == 42); ++rom_calls; return 7;
}
static int uart(const char *fmt, va_list args) {
    (void)fmt; assert(!in_isr && va_arg(args, int) == 42); ++uart_calls; return 2;
}
static int (*s_orig_vprintf)(const char *, va_list) = uart;
static int xSemaphoreTake(int mutex, int wait) {
    (void)mutex; (void)wait; assert(!in_isr); ++mutex_calls; return pdTRUE;
}
static void xSemaphoreGive(int mutex) { (void)mutex; assert(!in_isr); }
static void ring_write(const char *buf, size_t bytes) {
    assert(!in_isr && bytes == 2 && buf[0] == '4' && buf[1] == '2'); ++ring_calls;
}
""" + hook + r"""
static int log_number(const char *fmt, ...) {
    va_list args; va_start(args, fmt);
    int result = log_vprintf_hook(fmt, args);
    va_end(args); return result;
}
int main(void) {
    in_isr = true;
    assert(log_number("%d", 42) == 7);
    assert(rom_calls == 1 && !uart_calls && !mutex_calls && !ring_calls);
    in_isr = false;
    assert(log_number("%d", 42) == 2);
    assert(uart_calls == 1 && mutex_calls == 1 && ring_calls == 1);
    return 0;
}
""")
