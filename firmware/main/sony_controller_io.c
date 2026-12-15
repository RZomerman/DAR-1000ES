#include "sony_controller_io.h"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include <stdatomic.h>

enum { U4_ENABLE = 9, U3_ENABLE = 10, U2_ENABLE = 11 };

static atomic_int states[SONY_IO_COUNT];
static bool relay_released;
static const gpio_num_t pins[SONY_IO_COUNT] = {
    U2_ENABLE, U3_ENABLE, U4_ENABLE, 4, 6, 5};

void __real_abort(void) __attribute__((noreturn));

void IRAM_ATTR __wrap_abort(void) {
  /* Keep U2 unchanged so LOW commands can propagate before reset. */
  gpio_ll_set_level(&GPIO, 6, 0);
  gpio_ll_set_level(&GPIO, 4, 0);
  gpio_ll_set_level(&GPIO, 5, 0);
  gpio_ll_set_level(&GPIO, U3_ENABLE, 0);
  gpio_ll_set_level(&GPIO, U4_ENABLE, 0);
  __real_abort();
}

esp_err_t sony_controller_io_init(void) {
  relay_released = false;
  const gpio_num_t enables[] = {U4_ENABLE, U3_ENABLE, U2_ENABLE};
  for (unsigned i = 0; i < sizeof(enables) / sizeof(enables[0]); ++i) {
    esp_err_t err = gpio_set_level(enables[i], 0);
    if (err != ESP_OK)
      return err;
  }
  gpio_config_t config = {
      .pin_bit_mask = (1ULL << U4_ENABLE) | (1ULL << U3_ENABLE) |
                      (1ULL << U2_ENABLE),
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  esp_err_t err = gpio_config(&config);
  if (err != ESP_OK)
    return err;
  for (gpio_num_t pin = 4; pin <= 6; ++pin) {
    err = gpio_set_level(pin, 0);
    if (err != ESP_OK)
      return err;
  }
  config.pin_bit_mask = (1ULL << 4) | (1ULL << 5) | (1ULL << 6);
  return gpio_config(&config);
}

static esp_err_t write_signal(sony_controller_io_t signal, bool value) {
  esp_err_t err = gpio_set_level(pins[signal], value);
  atomic_store(&states[signal], err == ESP_OK ? (int)value : -1);
  return err;
}

esp_err_t sony_controller_io_set(sony_controller_io_t signal, bool value) {
  if ((unsigned)signal >= SONY_IO_COUNT)
    return ESP_ERR_INVALID_ARG;
  if (signal == SONY_IO_U2 && value) {
    for (unsigned i = SONY_IO_A_MUTE; i <= SONY_IO_RELAY; ++i)
      if (atomic_load(&states[i]) != 0)
        return ESP_ERR_INVALID_STATE;
  } else if (signal >= SONY_IO_A_MUTE && value &&
             atomic_load(&states[SONY_IO_U2]) != 1) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = write_signal(signal, value);
  if (signal == SONY_IO_U2 && !value) {
    for (unsigned i = SONY_IO_A_MUTE; i <= SONY_IO_RELAY; ++i) {
      esp_err_t next = write_signal(i, false);
      if (err == ESP_OK)
        err = next;
    }
  }
  return err;
}

int sony_controller_io_get(sony_controller_io_t signal) {
  return (unsigned)signal < SONY_IO_COUNT ? atomic_load(&states[signal]) : -1;
}

esp_err_t sony_controller_io_audio(bool release_relay, bool digital, bool playing) {
  bool relay = relay_released || release_relay;
  digital = digital && relay;
  playing = playing && digital;
  if (relay && sony_controller_io_get(SONY_IO_U2) != 1) {
    esp_err_t err = sony_controller_io_set(SONY_IO_U2, true);
    if (err != ESP_OK)
      return err;
  }
  if (!playing && sony_controller_io_get(SONY_IO_A_MUTE) != 0) {
    esp_err_t err = sony_controller_io_set(SONY_IO_A_MUTE, false);
    if (err != ESP_OK) {
      (void)sony_controller_io_set(SONY_IO_D_MUTE, false);
      return err;
    }
  }
  if (!digital && sony_controller_io_get(SONY_IO_D_MUTE) != 0) {
    esp_err_t err = sony_controller_io_set(SONY_IO_D_MUTE, false);
    if (err != ESP_OK)
      return err;
  }
  if (relay && sony_controller_io_get(SONY_IO_RELAY) != 1) {
    esp_err_t err = sony_controller_io_set(SONY_IO_RELAY, true);
    if (err != ESP_OK)
      return err;
  }
  if (relay)
    relay_released = true;
  if (digital && sony_controller_io_get(SONY_IO_D_MUTE) != 1) {
    esp_err_t err = sony_controller_io_set(SONY_IO_D_MUTE, true);
    if (err != ESP_OK) {
      (void)sony_controller_io_set(SONY_IO_A_MUTE, false);
      (void)sony_controller_io_set(SONY_IO_D_MUTE, false);
      return err;
    }
  }
  if (playing && sony_controller_io_get(SONY_IO_A_MUTE) != 1) {
    esp_err_t err = sony_controller_io_set(SONY_IO_A_MUTE, true);
    if (err != ESP_OK) {
      (void)sony_controller_io_set(SONY_IO_A_MUTE, false);
      (void)sony_controller_io_set(SONY_IO_D_MUTE, false);
      return err;
    }
  }
  return ESP_OK;
}

esp_err_t sony_controller_display_buffers(bool enable) {
  esp_err_t u3 = write_signal(SONY_IO_U3, enable);
  esp_err_t u4 = enable && u3 != ESP_OK ? u3 : write_signal(SONY_IO_U4, enable);
  if (enable && (u3 != ESP_OK || u4 != ESP_OK)) {
    (void)write_signal(SONY_IO_U4, false);
    (void)write_signal(SONY_IO_U3, false);
  }
  return u3 != ESP_OK ? u3 : u4;
}

int sony_controller_display_buffers_state(void) {
  int u3 = sony_controller_io_get(SONY_IO_U3);
  int u4 = sony_controller_io_get(SONY_IO_U4);
  return u3 == u4 ? u3 : -1;
}
