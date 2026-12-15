#include "sony_split_protocol.h"
#include <assert.h>
#include <string.h>

static unsigned feed(sony_split_parser_t *parser, const uint8_t *input,
                     size_t length, sony_split_message_t *message) {
  unsigned received = 0;
  for (size_t i = 0; i < length; ++i)
    received += sony_split_feed(parser, input[i], message);
  return received;
}

int main(void) {
  sony_split_parser_t parser = {0};
  sony_split_message_t source = {.type = SONY_SPLIT_SELECT,
                                 .sequence = 0x78563412,
                                 .length = SONY_SPLIT_MAX_PAYLOAD};
  sony_split_message_t decoded;
  uint8_t wire[SONY_SPLIT_FRAME_MAX];
  for (unsigned i = 0; i < source.length; ++i)
    source.payload[i] = (uint8_t)(i * 13);
  size_t size = sony_split_encode(&source, wire, sizeof(wire));
  assert(size == sizeof(wire));
  assert(!sony_split_encode(&source, wire, sizeof(wire) - 1));
  const uint8_t noise[] = {0, 0xa5, 0xa5, 0x5b, 9, 0, 0, 0, 0, 0, 0, 0};
  assert(!feed(&parser, noise, sizeof(noise), &decoded));
  assert(!feed(&parser, wire, 19, &decoded));
  assert(feed(&parser, wire + 19, size - 19, &decoded) == 1);
  assert(decoded.sequence == source.sequence && decoded.type == source.type &&
         decoded.length == source.length &&
         !memcmp(decoded.payload, source.payload, source.length));

  wire[size - 1] ^= 1;
  assert(!feed(&parser, wire, size, &decoded));
  assert(parser.bad_frames);
  wire[size - 1] ^= 1;
  assert(feed(&parser, wire, size, &decoded) == 1);

  source.length = SONY_SPLIT_MAX_PAYLOAD + 1;
  assert(!sony_split_encode(&source, wire, sizeof(wire)));
  source.length = 0;
  source.type = SONY_SPLIT_ACK;
  size = sony_split_encode(&source, wire, sizeof(wire));
  assert(size && feed(&parser, wire, size, &decoded) == 1);
  assert(decoded.type == SONY_SPLIT_ACK && decoded.length == 0);

  for (int type = SONY_SPLIT_ANALOG_SET; type <= SONY_SPLIT_ANALOG_ACK; ++type) {
    source.type = type;
    source.length = 5;
    memcpy(source.payload, "\1\x78\x56\x34\x12", 5);
    size = sony_split_encode(&source, wire, sizeof(wire));
    assert(size && feed(&parser, wire, size, &decoded) == 1);
    assert(decoded.type == type && decoded.sequence == source.sequence &&
           decoded.length == 5 && !memcmp(decoded.payload, source.payload, 5));
  }
  source.type = SONY_SPLIT_ANALOG_ACK + 1;
  assert(!sony_split_encode(&source, wire, sizeof(wire)));

  char name[64], url[512], long_name[65], long_url[513];
  unsigned number;
  uint8_t payload[577];
  size = sony_split_preset_encode(payload, sizeof(payload), 16, "", "");
  assert(size == 3 && sony_split_preset_decode(payload, size, &number, name,
                                                sizeof(name), url, sizeof(url)));
  assert(number == 16 && !*name && !*url);
  memset(long_name, 'n', 63); long_name[63] = 0;
  memset(long_url, 'u', 511); long_url[511] = 0;
  size = sony_split_preset_encode(payload, sizeof(payload), 1, long_name, long_url);
  assert(size == sizeof(payload));
  assert(sony_split_preset_decode(payload, size, &number, name, sizeof(name), url, sizeof(url)));
  assert(number == 1 && !strcmp(name, long_name) && !strcmp(url, long_url));
  assert(!sony_split_preset_encode(payload, sizeof(payload) - 1, 1, long_name, long_url));
  assert(!sony_split_preset_encode(payload, sizeof(payload), 0, "x", "y"));
  long_name[63] = 'n'; long_name[64] = 0;
  assert(!sony_split_preset_encode(payload, sizeof(payload), 1, long_name, "y"));
  long_url[511] = 'u'; long_url[512] = 0;
  assert(!sony_split_preset_encode(payload, sizeof(payload), 1, "x", long_url));
  payload[0] = 17;
  assert(!sony_split_preset_decode(payload, size, &number, name, sizeof(name), url, sizeof(url)));
  payload[0] = 1;
  payload[64] = 'x';
  assert(!sony_split_preset_decode(payload, size, &number, name, sizeof(name), url, sizeof(url)));
  size = sony_split_preset_encode(payload, sizeof(payload), 4, "name", "url");
  payload[size - 2] = 0;
  assert(!sony_split_preset_decode(payload, size, &number, name, sizeof(name), url, sizeof(url)));
  assert(!sony_split_preset_decode(payload, 2, &number, name, sizeof(name), url, sizeof(url)));

  sony_split_settings_t config = {.hostname = "Sony-CRL", .ssid = "Example",
                                   .password = "example-password", .has_wifi = true};
  sony_split_settings_t received;
  size = sony_split_settings_encode(payload, sizeof(payload), &config);
  assert(size && sony_split_settings_decode(payload, size, &received));
  assert(received.has_wifi && !strcmp(received.hostname, config.hostname) &&
         !strcmp(received.ssid, config.ssid) && !strcmp(received.password, config.password));
  assert(!sony_split_settings_encode(payload, size - 1, &config));
  assert(!sony_split_settings_decode(payload, size - 1, &received));
  payload[size] = 0;
  assert(!sony_split_settings_decode(payload, size + 1, &received));
  payload[0] = 2;
  assert(!sony_split_settings_decode(payload, size, &received));
  config.has_wifi = false;
  config.ssid[0] = config.password[0] = 0;
  size = sony_split_settings_encode(payload, sizeof(payload), &config);
  assert(size && sony_split_settings_decode(payload, size, &received) && !received.has_wifi);
  strcpy(config.hostname, "-bad");
  assert(!sony_split_settings_encode(payload, sizeof(payload), &config));
  strcpy(config.hostname, "bad-");
  assert(!sony_split_settings_encode(payload, sizeof(payload), &config));
  strcpy(config.hostname, "bad name");
  assert(!sony_split_settings_encode(payload, sizeof(payload), &config));
  memset(config.hostname, 'h', 31); config.hostname[31] = 0;
  memset(config.ssid, 's', 32); config.ssid[32] = 0;
  memset(config.password, 'p', 64); config.password[64] = 0;
  config.has_wifi = true;
  size = sony_split_settings_encode(payload, sizeof(payload), &config);
  assert(size && sony_split_settings_decode(payload, size, &received));
  assert(!strcmp(received.ssid, config.ssid) && !strcmp(received.password, config.password));
  return 0;
}
