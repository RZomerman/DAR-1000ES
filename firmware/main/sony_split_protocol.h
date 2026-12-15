#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  SONY_SPLIT_MAX_PAYLOAD = 1536,
  SONY_SPLIT_HEADER_SIZE = 10,
  SONY_SPLIT_FRAME_MAX = SONY_SPLIT_HEADER_SIZE + SONY_SPLIT_MAX_PAYLOAD + 2
};

typedef enum {
  SONY_SPLIT_SELECT = 1,
  SONY_SPLIT_STATUS,
  SONY_SPLIT_ACK,
  SONY_SPLIT_METER_MODE,
  SONY_SPLIT_METERS,
  SONY_SPLIT_PRESET_GET,
  SONY_SPLIT_PRESET_VALUE,
  SONY_SPLIT_PRESET_SET,
  SONY_SPLIT_PRESET_ACK,
  SONY_SPLIT_SETTINGS_HELLO,
  SONY_SPLIT_SETTINGS_SET,
  SONY_SPLIT_SETTINGS_ACK,
  SONY_SPLIT_STARTUP_PREPARE,
  SONY_SPLIT_STARTUP_READY,
  SONY_SPLIT_STARTUP_START,
  SONY_SPLIT_STARTUP_STARTED,
  SONY_SPLIT_STARTUP_CANCEL,
  SONY_SPLIT_ANALOG_SET,
  SONY_SPLIT_ANALOG_ACK
} sony_split_type_t;

typedef struct {
  uint8_t type;
  uint32_t sequence;
  uint16_t length;
  uint8_t payload[SONY_SPLIT_MAX_PAYLOAD];
} sony_split_message_t;

typedef struct {
  uint8_t frame[SONY_SPLIT_FRAME_MAX];
  size_t used;
  uint32_t bad_frames;
} sony_split_parser_t;

size_t sony_split_encode(const sony_split_message_t *message, uint8_t *output,
                         size_t capacity);
bool sony_split_feed(sony_split_parser_t *parser, uint8_t byte,
                     sony_split_message_t *message);
size_t sony_split_preset_encode(uint8_t *payload, size_t capacity, unsigned number,
                                const char *name, const char *url);
bool sony_split_preset_decode(const uint8_t *payload, size_t length,
                              unsigned *number, char *name, size_t name_size,
                              char *url, size_t url_size);

typedef struct {
  char hostname[32];
  char ssid[33];
  char password[65];
  bool has_wifi;
} sony_split_settings_t;

size_t sony_split_settings_encode(uint8_t *payload, size_t capacity,
                                  const sony_split_settings_t *settings);
bool sony_split_settings_decode(const uint8_t *payload, size_t length,
                                sony_split_settings_t *settings);
