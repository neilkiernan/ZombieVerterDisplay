#ifndef SETTINGS_H
#define SETTINGS_H

#include <Arduino.h>

// All persistent display settings, kept in /settings.json.
// One place to load/save so writing one setting no longer wipes the others.
#define AP_SSID_NAME "ZombieDisplay"

struct DisplaySettings {
  int rotation = 0;                 // degrees: 0 or 180
  bool serialRelayEnabled = false;  // off by default: the relay writes VCU params on timeout
  bool wifiEnabled = false;         // off by default: the access point allows VCU param writes and VCU firmware flashing
  String apPassword;                // empty = per-device default derived from the MAC address
};

extern DisplaySettings settings;

void LoadSettings();
bool SaveSettings();
String GetApPassword();   // configured password, or the per-device default

#endif
