#ifndef DATARETRIEVER_H
#define DATARETRIEVER_H

#include "CanSDO.h"
#include "Globals.h"
#include "DisplayManager.h"

// Polls values from the VCU without blocking the main loop.
// Only one SDO read is ever outstanding, so requests can't pile up when the VCU is slow or absent.
class DataRetriever
{
   public:
      DataRetriever(CanSDO &canSDO, DisplayManager &displayManager);
      void Loop();

   private:
      static const unsigned long POLL_INTERVAL_MS = 50;
      static const int DATA_SET_COUNT = 5;
      static const int DATA_SET_SIZE = 5;

      CanSDO &canSDO;
      DisplayManager &displayManager;
      int dataSetIndex = 0;
      int dataIndex = 0;
      unsigned long lastPoll = 0;

      // One row per dashboard screen (screen index 0..4). Other screens have no fixed data.
      int dataSet[DATA_SET_COUNT][DATA_SET_SIZE] = {
        { KWH_VALUE_ID, DIR_VALUE_ID, IDC_VALUE_ID, BMS_T_MAX_VALUE_ID, SOC_VALUE_ID}, //screen 1 data ids
        { MOTOR_TEMP_VALUE_ID, INVERTER_TEMP_VALUE_ID }, //screen 2 data ids
        { GEAR_PARAM_ID }, //screen 3 data ids
        { MOTORS_ACTIVE_PARAM_ID }, //screen 4 data ids
        { REGEN_MAX_PARAM_ID }, //screen 5 data ids
      };

      int nextId();
      void request(int id);
};

#endif
