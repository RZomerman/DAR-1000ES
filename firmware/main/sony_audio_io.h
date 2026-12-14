#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "sdkconfig.h"

esp_err_t sony_audio_io_init(void);
esp_err_t sony_audio_io_enable(void);
esp_err_t sony_audio_io_start_filter(void);
esp_err_t sony_audio_io_set_init(bool high);
bool sony_audio_io_get_init(void);
bool sony_audio_io_filter_ready(void);

#ifdef CONFIG_SONY_FILTER_REPLAY_DIAGNOSTIC
esp_err_t sony_audio_io_replay_filter_startup(void);
esp_err_t sony_audio_io_test_filter_word(unsigned bits, unsigned value);
#endif
