#include <Arduino.h>

#include "pin_config.h"
#include "CanSDO.h"
#include "DisplayManager.h"
#include "InputManager.h"
#include "DataRetriever.h"
#include "Globals.h"
#include "GVRETServer.h"
#include "SerialCommandHandler.h"
#include "Settings.h"

#include "FS.h"
#include "SPIFFS.h"
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <AsyncElegantOTA.h>
#include <ArduinoJson.h>
#include "driver/twai.h"


#define FORMAT_SPIFFS_IF_FAILED true

CanSDO canSdo;
DisplayManager displayManager(canSdo);
DataRetriever dataRetriever(canSdo, displayManager);
InputManager inputManager(displayManager);
SerialCommandHandler serialCommandHandler(canSdo);
AsyncWebServer server(80);

// Global variable to store parsed parameters
DynamicJsonDocument paramsDoc(65536);  // 64KB: stock 2.41A params.json needs ~37KB parsed (incl. isFavorite/isHidden), headroom for custom vehicle classes

volatile bool reloadParamsRequested = false;  // set by web task, handled in loop()
bool gvretRunning = false;
bool webServerStarted = false;
CanSDO::FetchResult lastFetchResult = CanSDO::Failed;
CanSDO::UpdateState lastVcuUpdateState = CanSDO::UPD_IDLE;

void flushThunk( lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p ) {
  displayManager.Flusher(disp, area, color_p);
}

void clickThunk() {
  displayManager.ProcessClickInput();
}

void doubleclickThunk() {
  displayManager.ProcessDoubleClickInput();
}

// handles uploads
void handleUpload(AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {

  if (!index) {
    // open the file on first call and store the file handle in the request object
    request->_tempFile = SPIFFS.open("/" + filename, "w");
  }

  if (len) {
    // stream the incoming chunk to the opened file
    request->_tempFile.write(data, len);
  }

  if (final) {
    // close the file handle as the upload is now done
    request->_tempFile.close();
    request->redirect("/");
  }
}

// handles VCU firmware uploads
void handleVcuFirmwareUpload(AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
  if (!index) {
    Serial.println("=== Starting VCU firmware upload ===");
    Serial.print("Filename: ");
    Serial.println(filename);

    // Delete old file if it exists
    if (SPIFFS.exists("/vcu_firmware.bin")) {
      SPIFFS.remove("/vcu_firmware.bin");
      Serial.println("Deleted old VCU firmware file");
    }

    request->_tempFile = SPIFFS.open("/vcu_firmware.bin", "w");
    if (!request->_tempFile) {
      Serial.println("ERROR: Failed to open VCU firmware file for writing");
    } else {
      Serial.println("VCU firmware file opened for writing");
    }
  }

  if (len) {
    size_t written = request->_tempFile.write(data, len);
    if (written != len) {
      Serial.print("WARNING: Write mismatch - requested: ");
      Serial.print(len);
      Serial.print(", written: ");
      Serial.println(written);
    }
  }

  if (final) {
    request->_tempFile.close();
    size_t totalSize = index + len;
    Serial.print("VCU firmware upload complete: ");
    Serial.print(totalSize);
    Serial.println(" bytes");

    // Verify file was written
    if (SPIFFS.exists("/vcu_firmware.bin")) {
      File f = SPIFFS.open("/vcu_firmware.bin", "r");
      if (f) {
        Serial.print("Verified file size: ");
        Serial.print(f.size());
        Serial.println(" bytes");
        f.close();
      }
    } else {
      Serial.println("ERROR: VCU firmware file was not saved!");
    }

    request->send(200, "application/json", "{\"success\":true,\"message\":\"VCU firmware uploaded\"}");
  }
}

bool parseParamsFile() {
  // Open file for reading
  File file = SPIFFS.open("/params.json", "r");
  if (!file) {
    Serial.println("Failed to open params.json file");
    return false;
  }

  // Parse JSON from file
  DeserializationError error = deserializeJson(paramsDoc, file);
  file.close();

  if (error) {
    Serial.print("Failed to parse params.json: ");
    Serial.println(error.c_str());
    return false;
  }

  Serial.print("JSON parsed successfully. Parameter count: ");
  Serial.println(paramsDoc.size());
  Serial.print("params.json memory used: ");
  Serial.print(paramsDoc.memoryUsage());
  Serial.print(" of ");
  Serial.println(paramsDoc.capacity());

  // Add isFavorite and isHidden fields to all parameters if they don't exist
  for (JsonPair param : paramsDoc.as<JsonObject>()) {
    JsonObject paramObj = param.value().as<JsonObject>();
    if (paramObj.containsKey("isparam") && paramObj["isparam"].as<bool>()) {
      if (!paramObj.containsKey("isFavorite")) {
        paramObj["isFavorite"] = false;
      }
      if (!paramObj.containsKey("isHidden")) {
        paramObj["isHidden"] = false;
      }
    }
  }

  if (paramsDoc.overflowed()) {
    Serial.println("WARNING: paramsDoc full - some favourite/hidden flags not added. Increase paramsDoc size.");
  }

  return true;
}

// Save parameters back to SPIFFS
bool saveParamsFile() {
  File file = SPIFFS.open("/params.json", "w");
  if (!file) {
    Serial.println("Failed to open params.json for writing");
    return false;
  }

  if (serializeJson(paramsDoc, file) == 0) {
    Serial.println("Failed to write params.json");
    file.close();
    return false;
  }

  file.close();
  return true;
}

// Start or stop the WiFi access point to match settings.wifiEnabled.
// Off by default: anyone on the AP can change VCU parameters and flash VCU firmware.
void ApplyWifiSetting() {
  if (settings.wifiEnabled) {
    WiFi.mode(WIFI_AP);
    String pwd = GetApPassword();
    WiFi.softAP(AP_SSID_NAME, pwd.c_str());
    if (!webServerStarted) {
      server.begin();  // needs the network stack, so only once WiFi has been started
      webServerStarted = true;
    }
    Serial.print("WiFi AP on: ");
    Serial.print(AP_SSID_NAME);
    Serial.print(" / ");
    Serial.println(pwd);
  } else {
    if (gvretRunning) {
      GVRETServer::getInstance().stop();
      gvretRunning = false;
    }
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("WiFi AP off");
  }
}

void setup() {
  // put your setup code here, to run once:

  Serial.begin(115200);
  delay(500);


  if (!SPIFFS.begin(FORMAT_SPIFFS_IF_FAILED)) {
    Serial.println("SPIFFS Mount Failed");
    return;
  }

  LoadSettings();

  if (parseParamsFile()) {
    Serial.println("Parameters loaded successfully!");
    ////    printParams();
  } else {
    Serial.println("Failed to load parameters");
  }

  displayManager.Setup();
  inputManager.Setup();
  canSdo.Setup();
  serialCommandHandler.Setup();

  // Give DisplayManager access to SerialCommandHandler for on-screen settings
  displayManager.SetSerialCommandHandler(&serialCommandHandler);

  serialCommandHandler.SetEnabled(settings.serialRelayEnabled);


  server.on("/", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/index.html")) {
      request->send(SPIFFS, "/index.html", "text/html");
    } else {
      // Serve embedded HTML if index.html doesn't exist
      request->send(200, "text/html", "No SPIFFS Files");
    }
  });

  // Serve the params page
  server.on("/params", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/params.html")) {
      request->send(SPIFFS, "/params.html", "text/html");
    } else {
      request->send(404, "text/plain", "Params page not found");
    }
  });

  // Serve the settings page
  server.on("/settings", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/settings.html")) {
      request->send(SPIFFS, "/settings.html", "text/html");
    } else {
      request->send(404, "text/plain", "Settings page not found");
    }
  });

  // Serve the spot params page
  server.on("/spotparams", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/spotparams.html")) {
      request->send(SPIFFS, "/spotparams.html", "text/html");
    } else {
      request->send(404, "text/plain", "Spot params page not found");
    }
  });

  // API endpoint to get all parameters (structure and metadata)
  server.on("/api/params", HTTP_GET, [](AsyncWebServerRequest * request) {
    String response;
    serializeJson(paramsDoc, response);
    request->send(200, "application/json", response);
  });

  // API endpoint to get current parameter values from VCU
  server.on("/api/params/values", HTTP_GET, [](AsyncWebServerRequest * request) {
    DynamicJsonDocument valuesDoc(8192);

    // Iterate through all parameters and get current values
    for (JsonPair param : paramsDoc.as<JsonObject>()) {
      JsonObject paramObj = param.value().as<JsonObject>();
      if (paramObj.containsKey("id") && paramObj.containsKey("isparam")) {
        int id = paramObj["id"].as<int>();

        // Get current value from VCU. Stop at the first failure: with the VCU absent,
        // ~200 reads x 0.6 s each would stall the web server task long enough to trip its watchdog.
        double currentValue = 0;
        if (!canSdo.TryGetValue(id, currentValue)) {
          request->send(504, "application/json", "{\"error\":\"No response from VCU\"}");
          return;
        }

        // Add to response
        valuesDoc[param.key().c_str()] = currentValue;
      }
    }

    String response;
    serializeJson(valuesDoc, response);
    request->send(200, "application/json", response);
  });

  // API endpoint to set a parameter value
  server.on("/api/params/set", HTTP_POST,
  [](AsyncWebServerRequest * request) {
    // This will be called when the request is complete
  },
  NULL,
  [](AsyncWebServerRequest * request, uint8_t *data, size_t len, size_t index, size_t total) {
    static String jsonBuffer = "";

    // Accumulate data chunks
    if (index == 0) {
      jsonBuffer = "";
    }

    // Add current chunk to buffer
    for (size_t i = 0; i < len; i++) {
      jsonBuffer += (char)data[i];
    }

    // Process when all data is received
    if (index + len == total) {
      Serial.println("=== Parameter Set Request ===");
      Serial.print("JSON: ");
      Serial.println(jsonBuffer);

      // Parse the JSON data
      DynamicJsonDocument doc(512);
      DeserializationError error = deserializeJson(doc, jsonBuffer);

      if (error) {
        Serial.print("JSON parse error: ");
        Serial.println(error.c_str());
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
        jsonBuffer = "";
        return;
      }

      if (!doc.containsKey("id") || !doc.containsKey("value")) {
        Serial.println("Missing id or value in request");
        request->send(400, "application/json", "{\"error\":\"Missing id or value\"}");
        jsonBuffer = "";
        return;
      }

      int id = doc["id"].as<int>();
      double value = doc["value"].as<double>();

      Serial.print("Setting parameter ID ");
      Serial.print(id);
      Serial.print(" to value ");
      Serial.println(value);

      // Use CanSDO to set the value
      CanSDO::SetResult result = canSdo.SetValue(id, value);

      Serial.print("SetValue result: ");
      Serial.println(result);

      switch (result) {
        case CanSDO::Ok:
          request->send(200, "application/json", "{\"success\":true}");
          Serial.println("Parameter updated successfully");
          break;
        case CanSDO::ValueOutOfRange:
          Serial.println("Error: Value out of range");
          request->send(400, "application/json", "{\"error\":\"Value out of range\"}");
          break;
        case CanSDO::UnknownIndex:
          Serial.println("Error: Unknown parameter ID");
          request->send(400, "application/json", "{\"error\":\"Unknown parameter ID\"}");
          break;
        case CanSDO::Locked:
          request->send(409, "application/json", "{\"error\":\"Locked: VCU is in Run/Precharge or not responding\"}");
          break;
        case CanSDO::CommError:
          Serial.println("Error: Communication error");
          request->send(500, "application/json", "{\"error\":\"Communication error\"}");
          break;
        default:
          Serial.print("Error: Unknown result code ");
          Serial.println(result);
          request->send(500, "application/json", "{\"error\":\"Unknown error\"}");
          break;
      }

      // Clear buffer for next request
      jsonBuffer = "";
    }
  });

  // API endpoint to save favorites
  server.on("/api/favorites", HTTP_POST,
  [](AsyncWebServerRequest * request) {
    // This will be called when the request is complete
  },
  NULL,
  [](AsyncWebServerRequest * request, uint8_t *data, size_t len, size_t index, size_t total) {
    static String jsonBuffer = "";

    // Accumulate data chunks
    if (index == 0) {
      jsonBuffer = "";
    }

    // Add current chunk to buffer
    for (size_t i = 0; i < len; i++) {
      jsonBuffer += (char)data[i];
    }

    // Process when all data is received
    if (index + len == total) {
      Serial.print("Received JSON data: ");
      Serial.println(jsonBuffer.length());

      // Parse the complete JSON data
      DynamicJsonDocument tempDoc(65536);  // must match paramsDoc
      DeserializationError error = deserializeJson(tempDoc, jsonBuffer);

      if (error) {
        Serial.print("JSON parse error: ");
        Serial.println(error.c_str());
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
        return;
      }

      // Write to SPIFFS here; the main loop reloads it into paramsDoc and the screens,
      // so the global document is never swapped out from under the display code.
      bool saved = false;
      File file = SPIFFS.open("/params.json", "w");
      if (file) {
        saved = serializeJson(tempDoc, file) > 0;
        file.close();
      }
      if (saved) reloadParamsRequested = true;

      if (saved) {
        request->send(200, "application/json", "{\"success\":true,\"message\":\"Favorites saved successfully\"}");
        Serial.println("Favorites saved successfully");
      } else {
        request->send(500, "application/json", "{\"error\":\"Failed to save to SPIFFS\"}");
        Serial.println("Failed to save favorites to SPIFFS");
      }

      // Clear buffer for next request
      jsonBuffer = "";
    }
  });

  // API endpoint to get settings
  server.on("/api/settings", HTTP_GET, [](AsyncWebServerRequest * request) {
    // Password is never sent back, only whether a custom one is set
    String response = "{\"rotation\":";
    response += settings.rotation;
    response += ",\"serialRelayEnabled\":";
    response += settings.serialRelayEnabled ? "true" : "false";
    response += ",\"wifiEnabled\":";
    response += settings.wifiEnabled ? "true" : "false";
    response += ",\"customApPassword\":";
    response += settings.apPassword.length() >= 8 ? "true" : "false";
    response += "}";
    request->send(200, "application/json", response);
  });

  // API endpoint to save settings
  server.on("/api/settings", HTTP_POST,
  [](AsyncWebServerRequest * request) {
    // This will be called when the request is complete
  },
  NULL,
  [](AsyncWebServerRequest * request, uint8_t *data, size_t len, size_t index, size_t total) {
    static String jsonBuffer = "";

    // Accumulate data chunks
    if (index == 0) {
      jsonBuffer = "";
    }

    // Add current chunk to buffer
    for (size_t i = 0; i < len; i++) {
      jsonBuffer += (char)data[i];
    }

    // Process when all data is received
    if (index + len == total) {
      Serial.println("Received settings data");

      // Parse the JSON data
      DynamicJsonDocument settingsDoc(1024);
      DeserializationError error = deserializeJson(settingsDoc, jsonBuffer);

      if (error) {
        Serial.print("Settings JSON parse error: ");
        Serial.println(error.c_str());
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
        return;
      }

      // Merge posted keys into the current settings (a key not posted keeps its value)
      if (settingsDoc.containsKey("serialRelayEnabled")) {
        settings.serialRelayEnabled = settingsDoc["serialRelayEnabled"].as<bool>();
        serialCommandHandler.SetEnabled(settings.serialRelayEnabled);
      }
      if (settingsDoc.containsKey("rotation")) {
        settings.rotation = settingsDoc["rotation"].as<int>();  // applied on next boot
      }
      if (settingsDoc.containsKey("apPassword")) {
        String pwd = settingsDoc["apPassword"].as<String>();
        if (pwd.length() == 0 || (pwd.length() >= 8 && pwd.length() <= 63)) {
          settings.apPassword = pwd;  // takes effect next time WiFi is switched on
        } else {
          request->send(400, "application/json", "{\"error\":\"WiFi password must be 8-63 characters\"}");
          return;
        }
      }
      // wifiEnabled is only changed from the display itself, so the web page can't lock you out

      if (!SaveSettings()) {
        request->send(500, "application/json", "{\"error\":\"Failed to save settings\"}");
        Serial.println("Failed to write settings.json");
        return;
      }

      request->send(200, "application/json", "{\"success\":true,\"message\":\"Settings saved successfully\"}");
      Serial.println("Settings saved successfully");

      // Clear buffer for next request
      jsonBuffer = "";
    }
  });

  server.on("/upload", HTTP_POST, [](AsyncWebServerRequest * request) {
    request->send(200);
  }, handleUpload);

  // Serve the setup page
  server.on("/setup", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/setup.html")) {
      request->send(SPIFFS, "/setup.html", "text/html");
    } else {
      request->send(404, "text/plain", "Setup page not found");
    }
  });

  // GVRET server status API
  server.on("/api/gvret/status", HTTP_GET, [](AsyncWebServerRequest * request) {
    String response = "{\"running\":";
    response += gvretRunning ? "true" : "false";
    response += ",\"clientCount\":";
    response += gvretRunning ? (GVRETServer::getInstance().hasClients() ? "1" : "0") : "0";
    response += "}";
    request->send(200, "application/json", response);
  });

  // GVRET server start API
  server.on("/api/gvret/start", HTTP_POST, [](AsyncWebServerRequest * request) {
    if (!gvretRunning) {
      GVRETServer::getInstance().begin();
      gvretRunning = true;
      Serial.println("GVRET server started via web UI");
      request->send(200, "application/json", "{\"success\":true}");
    } else {
      request->send(200, "application/json", "{\"success\":false,\"error\":\"Server already running\"}");
    }
  });

  // GVRET server stop API
  server.on("/api/gvret/stop", HTTP_POST, [](AsyncWebServerRequest * request) {
    if (gvretRunning) {
      GVRETServer::getInstance().stop();
      gvretRunning = false;
      Serial.println("GVRET server stopped via web UI");
      request->send(200, "application/json", "{\"success\":true}");
    } else {
      request->send(200, "application/json", "{\"success\":false,\"error\":\"Server not running\"}");
    }
  });

  // Fetch params from VCU API
  server.on("/api/fetch-params", HTTP_POST, [](AsyncWebServerRequest * request) {
    Serial.println("Fetch params from VCU requested via web UI");

    // Check if already fetching
    CanSDO::FetchResult status = canSdo.GetJsonFetchStatus();
    if (status == CanSDO::InProgress) {
      request->send(200, "application/json", "{\"success\":false,\"error\":\"Fetch already in progress\"}");
      return;
    }

    // Start the fetch (runs on the main loop)
    canSdo.RequestJsonFetch();
    request->send(200, "application/json", "{\"success\":true,\"message\":\"Parameter fetch started\"}");
  });

  // VCU firmware upload API
  server.on("/api/vcu-firmware/upload", HTTP_POST,
  [](AsyncWebServerRequest * request) {
    // This will be called when the request is complete
  },
  handleVcuFirmwareUpload);

  // Start VCU firmware update API
  server.on("/api/vcu-firmware/update", HTTP_POST, [](AsyncWebServerRequest * request) {
    Serial.println("=== VCU firmware update requested via web UI ===");

    // Stop GVRET if running to avoid CAN message conflicts
    if (gvretRunning) {
      Serial.println("Stopping GVRET server for VCU update...");
      GVRETServer::getInstance().stop();
      gvretRunning = false;
    }

    // Check if firmware file exists
    if (!SPIFFS.exists("/vcu_firmware.bin")) {
      Serial.println("ERROR: /vcu_firmware.bin does not exist");
      request->send(200, "application/json", "{\"success\":false,\"error\":\"No firmware file uploaded\"}");
      return;
    }

    // Get file info
    File f = SPIFFS.open("/vcu_firmware.bin", "r");
    if (f) {
      Serial.print("VCU firmware file size: ");
      Serial.print(f.size());
      Serial.println(" bytes");
      f.close();
    } else {
      Serial.println("ERROR: Could not open /vcu_firmware.bin for reading");
      request->send(200, "application/json", "{\"success\":false,\"error\":\"Cannot read firmware file\"}");
      return;
    }

    // Check if already updating
    CanSDO::UpdateState updateState = canSdo.GetVcuUpdateStatus();
    Serial.print("Current VCU update state: ");
    Serial.println(updateState);
    if (updateState != CanSDO::UPD_IDLE && updateState != CanSDO::UPDATE_COMPLETE && updateState != CanSDO::UPDATE_ERROR) {
      Serial.println("ERROR: Update already in progress");
      request->send(200, "application/json", "{\"success\":false,\"error\":\"Update already in progress\"}");
      return;
    }

    // Flashing resets the VCU: only allow it when the VCU confirms it is Off
    if (!canSdo.IsSafeToFlash()) {
      request->send(200, "application/json", "{\"success\":false,\"error\":\"VCU must be in opmode Off (and responding) to update\"}");
      return;
    }

    // Start the update on the main loop; progress/errors are reported via /api/vcu-firmware/status
    canSdo.RequestVcuUpdate("/vcu_firmware.bin");
    request->send(200, "application/json", "{\"success\":true,\"message\":\"VCU firmware update requested\"}");
  });

  // VCU firmware update status API
  server.on("/api/vcu-firmware/status", HTTP_GET, [](AsyncWebServerRequest * request) {
    CanSDO::UpdateState updateState = canSdo.GetVcuUpdateStatus();
    const char* message = canSdo.GetVcuUpdateProgressMessage();
    int progress = canSdo.GetVcuUpdateProgressPercent();

    String response = "{\"state\":";
    response += (int)updateState;
    response += ",\"message\":\"";
    response += message;
    response += "\",\"progress\":";
    response += progress;
    response += "}";

    request->send(200, "application/json", response);
  });

  // Serve our styled firmware update page wrapper
  server.on("/firmware", HTTP_GET, [](AsyncWebServerRequest * request) {
    if (SPIFFS.exists("/update.html")) {
      request->send(SPIFFS, "/update.html", "text/html");
    } else {
      request->send(404, "text/plain", "Update page not found");
    }
  });

  AsyncElegantOTA.begin(&server);    // Start AsyncElegantOTA at /update

  // WiFi (and the web server with it) only runs if enabled in Settings
  ApplyWifiSetting();


}

void loop() {

  displayManager.Loop();
  inputManager.Loop();
  canSdo.Loop();
  serialCommandHandler.Loop();

  // Check if JSON fetch completed and update loading screen
  CanSDO::FetchResult currentFetchResult = canSdo.GetJsonFetchStatus();

  // Show loading screen when fetch is in progress
  if (currentFetchResult == CanSDO::InProgress) {
    const char* message = canSdo.GetFetchProgressMessage();
    int progress = canSdo.GetFetchProgressPercent();
    displayManager.ShowLoadingScreen(message, progress);
  }

  // Hide loading screen when fetch completes or fails
  if (lastFetchResult == CanSDO::InProgress && currentFetchResult != CanSDO::InProgress) {
    displayManager.HideLoadingScreen();

    if (currentFetchResult == CanSDO::Success) {
      Serial.println("JSON fetch completed! Reloading parameters...");

      if (SPIFFS.exists("/params.json")) {
        if (parseParamsFile()) {
          Serial.println("Parameters reloaded successfully!");
          displayManager.LoadParameters();
          displayManager.ShowErrorMessage("Success!", "Parameters loaded\nfrom VCU", 2000);
        } else {
          Serial.println("Failed to parse parameters");
          displayManager.ShowErrorMessage("Parse Error", "Failed to parse\nparams.json", 3000);
        }
      } else {
        Serial.println("params.json not found");
        displayManager.ShowErrorMessage("File Error", "params.json not found", 3000);
      }
    } else if (currentFetchResult == CanSDO::Failed) {
      Serial.println("JSON fetch failed!");
      displayManager.ShowErrorMessage("Fetch Failed", "Could not download\nparameters from VCU", 3000);
      // Clear the error so normal value polling resumes (reads are refused while in ERROR)
      canSdo.ResetError();
    }
  }

  lastFetchResult = currentFetchResult;

  // Check VCU firmware update status and update loading screen
  CanSDO::UpdateState currentVcuUpdateState = canSdo.GetVcuUpdateStatus();

  // Show loading screen when VCU update is in progress
  if (currentVcuUpdateState != CanSDO::UPD_IDLE &&
      currentVcuUpdateState != CanSDO::UPDATE_COMPLETE &&
      currentVcuUpdateState != CanSDO::UPDATE_ERROR) {
    const char* message = canSdo.GetVcuUpdateProgressMessage();
    int progress = canSdo.GetVcuUpdateProgressPercent();
    displayManager.ShowLoadingScreen(message, progress);
  }

  // Hide loading screen and show result when VCU update completes or fails
  if ((lastVcuUpdateState != CanSDO::UPD_IDLE &&
       lastVcuUpdateState != CanSDO::UPDATE_COMPLETE &&
       lastVcuUpdateState != CanSDO::UPDATE_ERROR) &&
      (currentVcuUpdateState == CanSDO::UPDATE_COMPLETE ||
       currentVcuUpdateState == CanSDO::UPDATE_ERROR)) {
    displayManager.HideLoadingScreen();

    if (currentVcuUpdateState == CanSDO::UPDATE_COMPLETE) {
      Serial.println("VCU firmware update completed!");
      displayManager.ShowErrorMessage("Success!", "VCU firmware\nupdated successfully", 3000);

      // Delete the firmware file
      if (SPIFFS.exists("/vcu_firmware.bin")) {
        SPIFFS.remove("/vcu_firmware.bin");
        Serial.println("Deleted VCU firmware file");
      }
    } else if (currentVcuUpdateState == CanSDO::UPDATE_ERROR) {
      Serial.println("VCU firmware update failed!");
      displayManager.ShowErrorMessage("Update Failed", "VCU firmware update\nfailed", 3000);
    }
  }

  lastVcuUpdateState = currentVcuUpdateState;

  // Update GVRET server and forward CAN frames if running
  // Pause forwarding when CanSDO is fetching/updating to avoid consuming SDO response messages
  if (gvretRunning && currentFetchResult != CanSDO::InProgress &&
      currentVcuUpdateState == CanSDO::UPD_IDLE) {
    GVRETServer::getInstance().update();

    // Forward all CAN frames to GVRET clients
    twai_message_t message;
    while (twai_receive(&message, pdMS_TO_TICKS(0)) == ESP_OK) {
      // Push frame to SavvyCAN clients
      GVRETServer::getInstance().pushFrame(
        message.identifier,
        message.extd,
        message.data,
        message.data_length_code
      );
    }
  }

  // Params saved from the web page: reload them here, on the main loop
  if (reloadParamsRequested) {
    reloadParamsRequested = false;
    if (parseParamsFile()) {
      displayManager.LoadParameters();
    }
  }

  // Pause data retrieval when fetching params.json or updating VCU firmware to avoid CAN message conflicts
  CanSDO::UpdateState vcuUpdateStatus = canSdo.GetVcuUpdateStatus();
  if (currentFetchResult != CanSDO::InProgress &&
      (vcuUpdateStatus == CanSDO::UPD_IDLE || vcuUpdateStatus == CanSDO::UPDATE_COMPLETE || vcuUpdateStatus == CanSDO::UPDATE_ERROR)) {
    dataRetriever.Loop();
  }

}
