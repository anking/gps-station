// Reports to the monitoring service over MQTT, and takes its commands: check for a firmware update now, and, signed with
// the portal key, restart or turn the second band on (core/control.h).
//
//   bases/<mac>/status     {"online":true}, retained, and {"online":false} as the last will
//   bases/<mac>/info       model, firmware, the address of the web UI, and the key's fingerprint once paired, retained
//   bases/<mac>/telemetry  the status the web UI shows, every 5 seconds
//   bases/<mac>/cmd        {"id":"...","action":"update_firmware","params":{"firmware_id":7}}
//   bases/<mac>/control    signed commands from the portal: restart, bands_on
//   bases/<mac>/responses  the answers to both: plain {"id":"...","ok":true} before pairing, signed once paired
#pragma once

#include "base_station.h"
#include "control.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "settings.h"

// Does nothing when no broker is set
void mqtt_link_start(base_station_t *base, SemaphoreHandle_t base_lock, const settings_t *settings);

// The page paired or forgot the portal key. Commands are checked with the new one at once, and info says its
// fingerprint. Does nothing when reporting is off: the key is read from the settings at the next start.
void mqtt_link_key_changed(const control_key_t *key);
