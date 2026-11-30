#include "DataRetriever.h"

#include <Arduino.h>

DataRetriever::DataRetriever(CanSDO &canSDO, DisplayManager &displayManager) : canSDO(canSDO), displayManager(displayManager) {
}

void DataRetriever::Loop() {
  unsigned long now = millis();
  if (now - lastPoll < POLL_INTERVAL_MS) return;

  // Never queue a new read while one is still outstanding
  if (canSDO.GetQueue().IsBusy()) return;

  lastPoll = now;
  int id = nextId();
  if (id > 0) {
    request(id);
  }
}

int DataRetriever::nextId() {
  int screenIndex = displayManager.GetScreenIndex();

  if (screenIndex == SPOTPARAMSCREEN) {
    return displayManager.GetCurrentSpotParameterId();
  }
  if (screenIndex == PARAMETERSCREEN) {
    return displayManager.GetCurrentParameterId();
  }
  if (screenIndex < 0 || screenIndex >= DATA_SET_COUNT) {
    return 0;  // menu screens: nothing to poll
  }

  if (screenIndex != dataSetIndex) {
    dataSetIndex = screenIndex;
    dataIndex = 0;
  }

  // Skip empty slots so short rows don't waste poll slots
  for (int tries = 0; tries < DATA_SET_SIZE; tries++) {
    int id = dataSet[dataSetIndex][dataIndex];
    dataIndex = (dataIndex + 1) % DATA_SET_SIZE;
    if (id > 0) return id;
  }
  return 0;
}

void DataRetriever::request(int id) {
  DisplayManager *dm = &displayManager;
  canSDO.GetQueue().ReadValue(id, [dm, id](bool ok, int32_t raw) {
    if (!ok) return;  // keep the last good value rather than showing 0
    float value = ((float)raw) / 32.0f;
    dm->UpdateData(id, value);
    dm->UpdateSpotParameterData(id, value);
    dm->UpdateParameterData(id, value);
  });
}
