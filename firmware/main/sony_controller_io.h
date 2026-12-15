#pragma once

#include "esp_err.h"
#include <stdbool.h>

typedef enum {
  SONY_IO_U2, SONY_IO_U3, SONY_IO_U4,
  SONY_IO_A_MUTE, SONY_IO_D_MUTE, SONY_IO_RELAY,
  SONY_IO_COUNT
} sony_controller_io_t;

esp_err_t sony_controller_io_init(void);
esp_err_t sony_controller_io_set(sony_controller_io_t signal, bool value);
int sony_controller_io_get(sony_controller_io_t signal);
esp_err_t sony_controller_io_audio(bool release_relay, bool digital, bool playing);
esp_err_t sony_controller_display_buffers(bool enable);
int sony_controller_display_buffers_state(void);
