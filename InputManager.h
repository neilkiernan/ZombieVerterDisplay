#ifndef INPUTMANAGER_H
#define INPUTMANAGER_H

#include "DisplayManager.h"
#include <OneButton.h>     // https://github.com/mathertel/OneButton
#include "pin_config.h"

class InputManager
{
   public:
      InputManager(DisplayManager &displayManager);
      void Setup();
      void Loop();

   private:
      DisplayManager &displayManager;
      long lastPosition = 0;
};

#endif
