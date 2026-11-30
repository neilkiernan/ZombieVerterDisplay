#include "Settings.h"
#include "FS.h"
#include "SPIFFS.h"
#include <ArduinoJson.h>

DisplaySettings settings;

void LoadSettings() {
  if (!SPIFFS.exists("/settings.json")) return;
  File file = SPIFFS.open("/settings.json", "r");
  if (!file) return;

  DynamicJsonDocument doc(1024);
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) {
    Serial.print("settings.json parse error: ");
    Serial.println(error.c_str());
    return;
  }

  if (doc.containsKey("rotation")) settings.rotation = doc["rotation"].as<int>();
  if (doc.containsKey("serialRelayEnabled")) settings.serialRelayEnabled = doc["serialRelayEnabled"].as<bool>();
  if (doc.containsKey("wifiEnabled")) settings.wifiEnabled = doc["wifiEnabled"].as<bool>();
  if (doc.containsKey("apPassword")) settings.apPassword = doc["apPassword"].as<String>();
}

bool SaveSettings() {
  DynamicJsonDocument doc(1024);
  doc["rotation"] = settings.rotation;
  doc["serialRelayEnabled"] = settings.serialRelayEnabled;
  doc["wifiEnabled"] = settings.wifiEnabled;
  doc["apPassword"] = settings.apPassword;

  File file = SPIFFS.open("/settings.json", "w");
  if (!file) return false;
  bool ok = serializeJson(doc, file) > 0;
  file.close();
  return ok;
}

String GetApPassword() {
  if (settings.apPassword.length() >= 8 && settings.apPassword.length() <= 63) {
    return settings.apPassword;
  }
  // Per-device default so every display isn't on the same published password
  uint64_t mac = ESP.getEfuseMac();  // works before WiFi is started
  char pwd[16];
  snprintf(pwd, sizeof(pwd), "zv%08lx", (unsigned long)((mac >> 16) & 0xFFFFFFFF));
  return String(pwd);
}
