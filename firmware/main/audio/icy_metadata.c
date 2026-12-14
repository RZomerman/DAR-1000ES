#include "icy_metadata.h"

#include <string.h>
#include <strings.h>

void icy_metadata_init(icy_metadata_t *parser, uint32_t interval) {
  memset(parser, 0, sizeof(*parser));
  parser->interval = interval;
  parser->audio_remaining = interval;
}

static bool read_title(const char *block, char *title, size_t capacity) {
  const char *start = strstr(block, "StreamTitle='");
  if (!start || !capacity) return false;
  start += strlen("StreamTitle='");
  const char *end = strstr(start, "';");
  if (!end) return false;
  size_t length = (size_t)(end - start);
  if (length >= capacity) length = capacity - 1;
  memcpy(title, start, length);
  title[length] = 0;
  return true;
}

static void read_artwork(icy_metadata_t *parser) {
  const char *start = strstr(parser->block, "StreamUrl='");
  if (!start) return;
  start += strlen("StreamUrl='");
  const char *end = strstr(start, "';");
  if (!end || (size_t)(end - start) >= sizeof(parser->artwork_url)) return;
  parser->artwork_updated = true;
  parser->artwork_url[0] = 0;
  size_t len = (size_t)(end - start);
  if (!len) return;
  if ((len < 7 || strncasecmp(start, "http://", 7)) &&
      (len < 8 || strncasecmp(start, "https://", 8))) return;
  const char *path_end = memchr(start, '?', len);
  if (!path_end) path_end = end;
  size_t path_len = (size_t)(path_end - start);
  if ((path_len < 4 || (strncasecmp(path_end - 4, ".jpg", 4) &&
                        strncasecmp(path_end - 4, ".png", 4))) &&
      (path_len < 5 || strncasecmp(path_end - 5, ".jpeg", 5)))
    return;
  memcpy(parser->artwork_url, start, len);
  parser->artwork_url[len] = 0;
}

size_t icy_metadata_filter(icy_metadata_t *parser, uint8_t *data, size_t length,
                           bool *updated, char *title, size_t title_size) {
  *updated = false;
  parser->artwork_updated = false;
  if (!parser->interval) return length;
  size_t input = 0, output = 0;
  while (input < length) {
    if (parser->metadata_remaining) {
      size_t count = length - input;
      if (count > parser->metadata_remaining) count = parser->metadata_remaining;
      memcpy(parser->block + parser->metadata_length, data + input, count);
      parser->metadata_length += count;
      parser->metadata_remaining -= count;
      input += count;
      if (!parser->metadata_remaining) {
        parser->block[parser->metadata_length] = 0;
        if (read_title(parser->block, title, title_size)) {
          *updated = true;
          parser->artwork_updated = false;
        }
        read_artwork(parser);
        parser->audio_remaining = parser->interval;
      }
    } else if (parser->awaiting_length) {
      parser->metadata_remaining = (size_t)data[input++] * 16;
      parser->metadata_length = 0;
      parser->awaiting_length = false;
      if (!parser->metadata_remaining) parser->audio_remaining = parser->interval;
    } else {
      size_t count = length - input;
      if (count > parser->audio_remaining) count = parser->audio_remaining;
      memmove(data + output, data + input, count);
      input += count;
      output += count;
      parser->audio_remaining -= count;
      if (!parser->audio_remaining) parser->awaiting_length = true;
    }
  }
  return output;
}
