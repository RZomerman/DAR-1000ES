#include "sony_startup.h"
#include "sony_text.h"

#include <stdlib.h>
#include <string.h>

bool sony_startup_begin(sony_startup_t *startup, int64_t now_us) {
  if (!startup)
    return false;
  memset(startup, 0, sizeof(*startup));
  sony_text_t *text = calloc(1, sizeof(*text));
  if (!text)
    return false;
  bool ok = sony_text_parse(text, "SONY  DAR-1000ES", now_us);
  if (ok)
    for (unsigned i = 0; i < text->length; ++i)
      startup->title[19 - i] = text->glyphs[i];
  if (ok)
    ok = sony_text_parse(text, "Elevated Standard", now_us);
  if (ok)
    for (unsigned i = 0; i < text->length; ++i)
      startup->phrase[21 - i] = text->glyphs[i];
  free(text);
  startup->started_us = now_us;
  startup->active = ok;
  return ok;
}

static unsigned noise(unsigned x, unsigned y, unsigned tick) {
  uint32_t n = x * 0x9e3779b9U + y * 0x85ebca6bU + tick * 0xc2b2ae35U;
  n ^= n >> 16;
  n *= 0x7feb352dU;
  n ^= n >> 15;
  return n % 1000;
}

bool sony_startup_frame(sony_startup_t *startup, int64_t now_us,
                        uint64_t words[26]) {
  if (!startup || !startup->active || !words)
    return false;
  int64_t elapsed = now_us > startup->started_us
                        ? now_us - startup->started_us : 0;
  if (elapsed >= 6250000 && startup->blank_submitted) {
    startup->active = false;
    return false;
  }
  memset(words, 0, 26 * sizeof(*words));
  if (elapsed >= 6250000) {
    startup->blank_submitted = true;
    return true;
  }
  unsigned tick = (unsigned)(elapsed / 80000);
  for (unsigned x = 0; x < 110; ++x) {
    unsigned cell = x / 5;
    unsigned slot = 22 - cell;
    for (unsigned y = 0; y < 7; ++y) {
      uint64_t bit = 1ULL << (y * 5 + x % 5);
      bool on = false;
      if (elapsed < 1250000) {
        unsigned jitter = noise(x, 0, 0) % 140000;
        int64_t threshold = (int64_t)(7 - y) * 145000 + jitter;
        on = elapsed >= threshold ||
             (elapsed + 190000 >= threshold && noise(x, y, tick) < 150);
      } else if (elapsed < 2150000) {
        int64_t drain = elapsed - 1250000;
        unsigned gone = (unsigned)(drain * 7 / 900000);
        on = y >= gone || (startup->title[slot] & bit);
      } else if (elapsed < 3000000) {
        on = (startup->title[slot] & bit) != 0;
      } else if (elapsed < 4250000) {
        int64_t reveal = elapsed - 3000000;
        bool letter = cell == 1 || cell == 10 ||
                      (int64_t)cell * 65000 < reveal;
        unsigned density = (unsigned)((1250000 - reveal) * 100 / 1250000);
        on = (letter && (startup->phrase[slot] & bit)) ||
             noise(x, y, tick) < density;
      } else if (elapsed < 5250000) {
        on = (startup->phrase[slot] & bit) != 0;
      } else {
        int64_t dissolve = elapsed - 5250000;
        unsigned left = (unsigned)((1000000 - dissolve) * 1000 / 1000000);
        on = ((startup->phrase[slot] & bit) && noise(x, y, 0) < left) ||
             noise(x, y, tick) < left / 8;
      }
      if (on)
        words[slot] |= bit;
    }
  }
  return true;
}
