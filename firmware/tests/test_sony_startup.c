#include "../main/sony_startup.h"
#include "../main/sony_text.h"

#include <assert.h>
#include <string.h>

int main(void) {
  sony_startup_t startup;
  sony_text_t original;
  uint64_t frame[26];
  assert(sony_startup_begin(&startup, 100000));
  assert(sony_text_parse(&original, "SONY DAR-1000ES", 100000));
  for (unsigned i = 0; i < 4; ++i)
    assert(startup.title[19 - i] == original.glyphs[i]);
  assert(!startup.title[15] && !startup.title[14]);
  for (unsigned i = 5; i < original.length; ++i)
    assert(startup.title[18 - i] == original.glyphs[i]);
  assert(sony_startup_frame(&startup, 1250000 + 100000 - 1, frame));
  for (unsigned i = 1; i <= 22; ++i)
    assert(frame[i] == 0x7ffffffffULL);
  assert(!frame[0] && !frame[23] && !frame[24] && !frame[25]);
  assert(sony_startup_frame(&startup, 2200000 + 100000, frame));
  assert(!memcmp(frame, startup.title, sizeof(frame)));
  assert(sony_startup_frame(&startup, 3000000 + 100000, frame));
  assert((frame[21] & startup.phrase[21]) == startup.phrase[21]);
  assert((frame[12] & startup.phrase[12]) == startup.phrase[12]);
  assert(sony_startup_frame(&startup, 4240000 + 100000, frame));
  for (unsigned i = 0; i < 26; ++i)
    assert((frame[i] & startup.phrase[i]) == startup.phrase[i]);
  assert(sony_startup_frame(&startup, 4300000 + 100000, frame));
  assert(!memcmp(frame, startup.phrase, sizeof(frame)));
  assert(sony_startup_frame(&startup, 6250000 + 100000, frame));
  for (unsigned i = 0; i < 26; ++i)
    assert(!frame[i]);
  assert(!sony_startup_frame(&startup, 6250001 + 100000, frame));
  assert(sony_startup_begin(&startup, 0));
  startup.active = false;
  assert(!sony_startup_frame(&startup, 1, frame));
  return 0;
}
