#include "../main/audio/artwork_policy.h"
#include <assert.h>

int main(void) {
  assert(!artwork_precedes_metadata(0, 10000000));
  assert(artwork_precedes_metadata(10000000, 11360000));
  assert(artwork_precedes_metadata(10000000, 15000000));
  assert(!artwork_precedes_metadata(10000000, 15000001));
  assert(!artwork_precedes_metadata(10000000, 9999999));
  return 0;
}
