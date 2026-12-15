#include "sony_controller_radio.h"
#include "radio.h"
#include "nvs.h"
#include <string.h>

esp_err_t sony_controller_select_station(const sony_station_command_t *station) {
  return station ? radio_controller_select(station->name, station->url)
                 : ESP_ERR_INVALID_ARG;
}

esp_err_t sony_controller_get_preset(unsigned number, sony_station_command_t *station) {
  if (!station)
    return ESP_ERR_INVALID_ARG;
  radio_preset_t preset;
  esp_err_t err = radio_preset_read(number, &preset, NULL);
  if (err != ESP_OK)
    return err;
  if (!preset.url[0])
    return ESP_ERR_NVS_NOT_FOUND;
  memset(station, 0, sizeof(*station));
  strlcpy(station->name, preset.name, sizeof(station->name));
  strlcpy(station->url, preset.url, sizeof(station->url));
  return ESP_OK;
}

esp_err_t sony_controller_save_preset(unsigned number, const sony_station_command_t *station) {
  if (!station)
    return ESP_ERR_INVALID_ARG;
  radio_preset_t preset = {0};
  strlcpy(preset.name, station->name, sizeof(preset.name));
  strlcpy(preset.url, station->url, sizeof(preset.url));
  return radio_preset_write(number, &preset, false);
}

bool sony_controller_current_station(sony_station_command_t *station) {
  if (!station)
    return false;
  radio_preset_t preset;
  if (!radio_controller_current(&preset))
    return false;
  memset(station, 0, sizeof(*station));
  strlcpy(station->name, preset.name, sizeof(station->name));
  strlcpy(station->url, preset.url, sizeof(station->url));
  return true;
}
