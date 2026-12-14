#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
  uint64_t title[26];
  uint64_t phrase[26];
  bool active;
  bool blank_submitted;
  int64_t started_us;
} sony_startup_t;

bool sony_startup_begin(sony_startup_t *startup, int64_t now_us);
bool sony_startup_frame(sony_startup_t *startup, int64_t now_us,
                        uint64_t words[26]);
