#include "sony_audio_io.h"

#include "driver/gpio.h"

enum { U7_ENABLE = 15, U6_ENABLE = 16 };

esp_err_t sony_audio_io_init(void) {
  const gpio_num_t pins[] = {U7_ENABLE, U6_ENABLE, 4, 5, 6, 7};
  gpio_config_t outputs = {.mode = GPIO_MODE_OUTPUT};
  for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
    esp_err_t err = gpio_set_level(pins[i], 0);
    if (err != ESP_OK) return err;
    outputs.pin_bit_mask |= 1ULL << pins[i];
  }
  return gpio_config(&outputs);
}

esp_err_t sony_audio_io_enable(void) {
  esp_err_t err = gpio_set_level(U6_ENABLE, 1);
  if (err == ESP_OK)
    err = gpio_set_level(U7_ENABLE, 1);
  if (err != ESP_OK) {
    (void)gpio_set_level(U7_ENABLE, 0);
    (void)gpio_set_level(U6_ENABLE, 0);
  }
  return err;
}
