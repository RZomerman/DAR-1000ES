#include "sony_audio_io.h"

#include "driver/gpio.h"
#include <stdatomic.h>
#include <stddef.h>

#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
#include "esp_timer.h"
#endif

enum { U7_ENABLE = 15, U6_ENABLE = 16 };
static atomic_bool init_high;
static atomic_bool filter_ready;
static SemaphoreHandle_t control_lock;
static bool buffers_enabled;

esp_err_t sony_audio_io_init(void) {
  atomic_store(&init_high, false);
  buffers_enabled = false;
  atomic_store(&filter_ready, false);
  const gpio_num_t pins[] = {U7_ENABLE, U6_ENABLE, 4, 5, 6, 7};
  gpio_config_t outputs = {.mode = GPIO_MODE_OUTPUT};
  for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
    esp_err_t err = gpio_set_level(pins[i], 0);
    if (err != ESP_OK) return err;
    outputs.pin_bit_mask |= 1ULL << pins[i];
  }
  esp_err_t err = gpio_config(&outputs);
  if (err == ESP_OK) {
    control_lock = xSemaphoreCreateMutex();
    if (!control_lock) return ESP_ERR_NO_MEM;
  }
  return err;
}

esp_err_t sony_audio_io_set_init(bool high) {
  if (!control_lock) return ESP_ERR_INVALID_STATE;
  if (xSemaphoreTake(control_lock, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
  esp_err_t err = gpio_set_level(7, high);
  if (err == ESP_OK) {
    atomic_store(&init_high, high);
    if (!high) atomic_store(&filter_ready, false);
  }
  xSemaphoreGive(control_lock);
  return err;
}

bool sony_audio_io_get_init(void) {
  return atomic_load(&init_high);
}

bool sony_audio_io_filter_ready(void) {
  return atomic_load(&filter_ready);
}

#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
static void filter_wait_until(int64_t deadline) {
  int64_t remaining;
  while ((remaining = deadline - esp_timer_get_time()) > 0) {
    if (remaining > 20000) vTaskDelay(1);
    else esp_rom_delay_us((uint32_t)remaining);
  }
}
#endif

static esp_err_t filter_shift_bits(const char *bits, unsigned high_us,
                                   unsigned low_us) {
  for (size_t i = 0; bits[i]; ++i) {
    esp_err_t err = gpio_set_level(4, bits[i] == '1');
    if (err != ESP_OK) return err;
    esp_rom_delay_us(1);
    err = gpio_set_level(5, 1);
    if (err != ESP_OK) return err;
    esp_rom_delay_us(high_us);
    err = gpio_set_level(5, 0);
    if (err != ESP_OK) return err;
    esp_rom_delay_us(low_us);
  }
  return ESP_OK;
}

static esp_err_t filter_latched_word(const char *bits) {
  esp_err_t err = gpio_set_level(6, 1);
  if (err != ESP_OK) return err;
  esp_rom_delay_us(10);
  err = filter_shift_bits(bits, 2, 1);
  if (err != ESP_OK) return err;
  esp_rom_delay_us(7);
  return gpio_set_level(6, 0);
}

static esp_err_t filter_cleanup(esp_err_t err) {
  for (unsigned pin = 4; pin <= 6; ++pin) {
    esp_err_t cleanup = gpio_set_level(pin, 0);
    if (err == ESP_OK) err = cleanup;
  }
  return err;
}

esp_err_t sony_audio_io_start_filter(void) {
  if (!control_lock) return ESP_ERR_INVALID_STATE;
  if (xSemaphoreTake(control_lock, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
  if (!buffers_enabled || !atomic_load(&init_high)) {
    xSemaphoreGive(control_lock);
    return ESP_ERR_INVALID_STATE;
  }
  if (atomic_load(&filter_ready)) {
    xSemaphoreGive(control_lock);
    return ESP_OK;
  }
  esp_err_t err = filter_latched_word("0011010000100010");
  if (err == ESP_OK) {
    vTaskDelay(pdMS_TO_TICKS(20));
    err = filter_latched_word("0000000000100000");
  }
  if (err != ESP_OK) {
    if (gpio_set_level(7, 0) == ESP_OK) atomic_store(&init_high, false);
  }
  err = filter_cleanup(err);
  if (err == ESP_OK) atomic_store(&filter_ready, true);
  else {
    if (gpio_set_level(7, 0) == ESP_OK) atomic_store(&init_high, false);
  }
  xSemaphoreGive(control_lock);
  return err;
}

#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
esp_err_t sony_audio_io_replay_filter_startup(void) {
  static const char burst[] =
      "001000101011000000000000000010000000000000000000"
      "000000011001101101000000000001111011011011110000";
  static const char first[] = "0011010000100010";
  static const char second[] = "0000000000100000";
  static const char initial_24[] = "001000101011000000000000";
  if (!control_lock) return ESP_ERR_INVALID_STATE;
  if (xSemaphoreTake(control_lock, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
  if (!atomic_load(&init_high)) {
    xSemaphoreGive(control_lock);
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = gpio_set_level(6, 0);
  if (err == ESP_OK) err = gpio_set_level(5, 0);
  if (err == ESP_OK) err = gpio_set_level(4, 0);
  int64_t start = esp_timer_get_time();
  if (err == ESP_OK) {
    filter_wait_until(start + 57229);
    err = gpio_set_level(6, 1);
  }
  if (err == ESP_OK) {
    filter_wait_until(start + 125413);
    err = gpio_set_level(6, 0);
  }
  if (err == ESP_OK) {
    filter_wait_until(start + 159692);
    err = filter_shift_bits(burst, 4, 3);
  }
  if (err == ESP_OK) {
    filter_wait_until(start + 808830);
    err = filter_latched_word(first);
  }
  if (err == ESP_OK) {
    esp_rom_delay_us(32);
    err = filter_latched_word(second);
  }
  if (err == ESP_OK) {
    filter_wait_until(start + 856650);
    err = filter_shift_bits(initial_24, 4, 3);
  }
  err = filter_cleanup(err);
  xSemaphoreGive(control_lock);
  return err;
}

esp_err_t sony_audio_io_test_filter_word(unsigned bits, unsigned value) {
  if ((bits != 12 && bits != 16) ||
      (value != 0x200 && value != 0x400 && !(bits == 16 && value == 0x442c)))
    return ESP_ERR_INVALID_ARG;
  if (!control_lock) return ESP_ERR_INVALID_STATE;
  if (xSemaphoreTake(control_lock, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
  if (!atomic_load(&init_high)) {
    xSemaphoreGive(control_lock);
    return ESP_ERR_INVALID_STATE;
  }
  char word[17];
  for (unsigned i = 0; i < bits; ++i)
    word[i] = (value & (1U << i)) ? '1' : '0';
  word[bits] = '\0';
  esp_err_t err = gpio_set_level(6, 0);
  if (err == ESP_OK) err = gpio_set_level(5, 0);
  if (err == ESP_OK) err = gpio_set_level(4, 0);
  if (err == ESP_OK) err = filter_latched_word(word);
  err = filter_cleanup(err);
  xSemaphoreGive(control_lock);
  return err;
}
#endif

esp_err_t sony_audio_io_enable(void) {
  esp_err_t err = gpio_set_level(U6_ENABLE, 1);
  if (err == ESP_OK)
    err = gpio_set_level(U7_ENABLE, 1);
  if (err != ESP_OK) {
    (void)gpio_set_level(U7_ENABLE, 0);
    (void)gpio_set_level(U6_ENABLE, 0);
  }
  if (err == ESP_OK) buffers_enabled = true;
  return err;
}
