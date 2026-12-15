#pragma once

#include "esp_err.h"

esp_err_t sony_controller_check_init(void);
void sony_controller_check_start(void);
void sony_controller_check_cancel(void);
