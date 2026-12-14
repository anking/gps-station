// Settings kept in flash. Everything is entered through the web UI, none of it is compiled in.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "base_station.h"
#include "control.h"

typedef struct {
    char wifi_ssid[33];
    char wifi_password[65];
    char ui_password[65];
    base_caster_settings_t caster;
    base_mode_t mode;

    // The monitoring service's broker. An empty host turns reporting off.
    char mqtt_host[64];
    uint16_t mqtt_port;
    char mqtt_user[33];
    char mqtt_password[65];

    // Install new firmware without being asked
    bool auto_update;

    // The key the portal signs its commands with, pasted in as its pairing code. It never goes back to the page, the
    // portal or the log: they only see its fingerprint.
    control_key_t control_key;
} settings_t;

void settings_load(settings_t *settings);

// Saves everything except the mode and the portal key, which are each saved on their own whenever they change.
bool settings_save(const settings_t *settings);

void settings_save_mode(const base_mode_t *mode);

// Saves the portal key, or forgets it when key is not paired.
bool settings_save_control_key(const control_key_t *key);

// True once the device can join a network and the UI is protected.
bool settings_complete(const settings_t *settings);

// Forgets everything, the portal key included. The device starts its setup network on the next boot.
void settings_erase(void);
