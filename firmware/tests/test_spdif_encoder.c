#include <assert.h>
#include <stdint.h>
#include "spdif_encoder.h"

static uint64_t reference_subframe(spdif_encoder_t *encoder, int16_t sample,
                                   bool right) {
  uint8_t preamble = right ? 0xe4 : (encoder->frame == 0 ? 0xe8 : 0xe2);
  if (encoder->level) preamble ^= 0xff;
  uint64_t symbols = preamble;
  encoder->level = preamble & 1;
  bool status = encoder->frame == 2 || encoder->frame == 25 ||
                encoder->frame == 33 ||
                (encoder->frame == 20 && !right) ||
                (encoder->frame == 21 && right);
  uint32_t payload = ((uint32_t)(uint16_t)sample << 12) | ((uint32_t)status << 30);
  unsigned parity = 0;
  for (unsigned bit = 4; bit <= 30; ++bit) parity ^= (payload >> bit) & 1;
  payload |= (uint32_t)parity << 31;
  for (unsigned bit = 4; bit <= 31; ++bit) {
    encoder->level = !encoder->level;
    symbols = (symbols << 1) | encoder->level;
    if ((payload >> bit) & 1) encoder->level = !encoder->level;
    symbols = (symbols << 1) | encoder->level;
  }
  return symbols;
}

int main(void) {
  static const unsigned frames[] = {0, 1, 2, 20, 21, 25, 33, 191};
  for (unsigned f = 0; f < sizeof(frames) / sizeof(frames[0]); ++f) {
    for (unsigned level = 0; level < 2; ++level) {
      for (unsigned right = 0; right < 2; ++right) {
        for (unsigned value = 0; value < 65536; ++value) {
          spdif_encoder_t actual = {.frame = frames[f], .level = level};
          spdif_encoder_t expected = actual;
          uint64_t a = spdif_subframe(&actual, (int16_t)value, right);
          uint64_t b = reference_subframe(&expected, (int16_t)value, right);
          assert(a == b && actual.level == expected.level);
        }
      }
    }
  }
  return 0;
}
