#include "sony_split_protocol.h"
#include <string.h>

static uint16_t checksum(const uint8_t *data, size_t size) {
  uint16_t crc = 0xffff;
  for (size_t i = 0; i < size; ++i) {
    crc ^= (uint16_t)data[i] << 8;
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
  }
  return crc;
}

size_t sony_split_encode(const sony_split_message_t *message, uint8_t *output,
                         size_t capacity) {
  if (!message || !output || message->type < SONY_SPLIT_SELECT ||
      message->type > SONY_SPLIT_STARTUP_CANCEL || message->length > SONY_SPLIT_MAX_PAYLOAD)
    return 0;
  size_t size = SONY_SPLIT_HEADER_SIZE + message->length + 2;
  if (capacity < size)
    return 0;
  output[0] = 0xa5;
  output[1] = 0x5b;
  output[2] = 1;
  output[3] = message->type;
  for (unsigned i = 0; i < 4; ++i)
    output[4 + i] = (uint8_t)(message->sequence >> (8 * i));
  output[8] = (uint8_t)message->length;
  output[9] = (uint8_t)(message->length >> 8);
  memcpy(output + SONY_SPLIT_HEADER_SIZE, message->payload, message->length);
  uint16_t crc = checksum(output, size - 2);
  output[size - 2] = (uint8_t)crc;
  output[size - 1] = (uint8_t)(crc >> 8);
  return size;
}

static void discard_first(sony_split_parser_t *parser) {
  memmove(parser->frame, parser->frame + 1, --parser->used);
}

bool sony_split_feed(sony_split_parser_t *parser, uint8_t byte,
                     sony_split_message_t *message) {
  if (!parser || !message)
    return false;
  parser->frame[parser->used++] = byte;
  for (;;) {
    while (parser->used && (parser->frame[0] != 0xa5 ||
           (parser->used > 1 && parser->frame[1] != 0x5b)))
      discard_first(parser);
    if (parser->used < SONY_SPLIT_HEADER_SIZE)
      return false;
    size_t length = parser->frame[8] | (size_t)parser->frame[9] << 8;
    if (parser->frame[2] != 1 || parser->frame[3] < SONY_SPLIT_SELECT ||
        parser->frame[3] > SONY_SPLIT_STARTUP_CANCEL || length > SONY_SPLIT_MAX_PAYLOAD) {
      ++parser->bad_frames;
      discard_first(parser);
      continue;
    }

    size_t size = SONY_SPLIT_HEADER_SIZE + length + 2;
    if (parser->used < size)
      return false;
    uint16_t crc = (uint16_t)parser->frame[size - 2] |
                   (uint16_t)parser->frame[size - 1] << 8;
    if (checksum(parser->frame, size - 2) != crc) {
      ++parser->bad_frames;
      discard_first(parser);
      continue;
    }

    message->type = parser->frame[3];
    message->sequence = 0;
    for (unsigned i = 0; i < 4; ++i)
      message->sequence |= (uint32_t)parser->frame[4 + i] << (8 * i);
    message->length = (uint16_t)length;
    memcpy(message->payload, parser->frame + SONY_SPLIT_HEADER_SIZE, length);
    parser->used = 0;
    return true;
  }
}

size_t sony_split_preset_encode(uint8_t *payload, size_t capacity, unsigned number,
                                const char *name, const char *url) {
  if (!payload || !name || !url || number < 1 || number > 16) return 0;
  size_t name_len = strlen(name) + 1, url_len = strlen(url) + 1;
  if (name_len > 64 || url_len > 512 || capacity < 1 + name_len + url_len)
    return 0;
  payload[0] = number;
  memcpy(payload + 1, name, name_len);
  memcpy(payload + 1 + name_len, url, url_len);
  return 1 + name_len + url_len;
}

bool sony_split_preset_decode(const uint8_t *payload, size_t length,
                              unsigned *number, char *name, size_t name_size,
                              char *url, size_t url_size) {
  if (!payload || !number || !name || !url || length < 3 ||
      payload[0] < 1 || payload[0] > 16) return false;
  const uint8_t *name_end = memchr(payload + 1, 0, length - 1);
  if (!name_end) return false;
  size_t name_len = (size_t)(name_end - (payload + 1));
  size_t url_len = length - 1 - name_len - 1;
  const uint8_t *url_start = name_end + 1;
  if (!url_len || url_start[url_len - 1] != 0 ||
      memchr(url_start, 0, url_len - 1) ||
      name_len >= name_size || name_len >= 64 ||
      url_len > url_size || url_len > 512) return false;
  *number = payload[0];
  memcpy(name, payload + 1, name_len + 1);
  memcpy(url, url_start, url_len);
  return true;
}

size_t sony_split_settings_encode(uint8_t *payload, size_t capacity,
                                  const sony_split_settings_t *settings) {
  if (!payload || !settings) return 0;
  size_t host = strnlen(settings->hostname, sizeof(settings->hostname));
  size_t ssid = strnlen(settings->ssid, sizeof(settings->ssid));
  size_t pass = strnlen(settings->password, sizeof(settings->password));
  if (!host || host >= sizeof(settings->hostname) ||
      ssid >= sizeof(settings->ssid) || pass >= sizeof(settings->password) ||
      (settings->has_wifi ? !ssid : (ssid || pass))) return 0;
  for (size_t i = 0; i < host; ++i) {
    char c = settings->hostname[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || (c == '-' && i && i + 1 < host))) return 0;
  }
  size_t size = 1 + host + 1 + ssid + 1 + pass + 1;
  if (capacity < size) return 0;
  payload[0] = settings->has_wifi ? 1 : 0;
  memcpy(payload + 1, settings->hostname, host + 1);
  memcpy(payload + 2 + host, settings->ssid, ssid + 1);
  memcpy(payload + 3 + host + ssid, settings->password, pass + 1);
  return size;
}

bool sony_split_settings_decode(const uint8_t *payload, size_t length,
                                sony_split_settings_t *settings) {
  if (!payload || !settings || length < 4 || payload[0] > 1) return false;
  sony_split_settings_t decoded = {.has_wifi = payload[0] != 0};
  char *fields[] = {decoded.hostname, decoded.ssid, decoded.password};
  const size_t limits[] = {sizeof(decoded.hostname), sizeof(decoded.ssid),
                           sizeof(decoded.password)};
  size_t offset = 1;
  for (unsigned i = 0; i < 3; ++i) {
    if (offset >= length) return false;
    const uint8_t *end = memchr(payload + offset, 0, length - offset);
    if (!end) return false;
    size_t size = (size_t)(end - (payload + offset)) + 1;
    if (size > limits[i]) return false;
    memcpy(fields[i], payload + offset, size);
    offset += size;
  }
  if (offset != length) return false;
  uint8_t check[sizeof(decoded.hostname) + sizeof(decoded.ssid) +
                sizeof(decoded.password) + 1];
  if (!sony_split_settings_encode(check, sizeof(check), &decoded)) return false;
  *settings = decoded;
  return true;
}
