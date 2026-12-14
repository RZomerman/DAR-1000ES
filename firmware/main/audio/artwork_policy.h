#pragma once

#include <stdbool.h>
#include <stdint.h>

static inline bool artwork_precedes_metadata(int64_t received_us, int64_t now_us) {
  return received_us > 0 && now_us >= received_us &&
         now_us - received_us <= 5000000;
}
