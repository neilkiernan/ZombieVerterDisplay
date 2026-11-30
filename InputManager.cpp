#include "InputManager.h"
#include "soc/gpio_reg.h"
#include "soc/soc.h"

OneButton button(PIN_ENCODE_BTN, true);

// Rotary encoder decoding, kept in IRAM and reading the GPIO register directly so it
// stays safe if the core is ever built with CONFIG_ARDUINO_ISR_IRAM (ISR active while the
// flash cache is off). Same state table and two-steps-per-detent latching as
// RotaryEncoder in LatchMode::TWO03, so direction and feel are unchanged.
// Loop() now acts on every detent turned since the last pass; the library's getDirection()
// only ever reported one step per loop, so fast turns were lost while the loop was busy.
static const int8_t DRAM_ATTR KNOBDIR[16] = {
  0, -1, 1, 0,
  1, 0, 0, -1,
  -1, 0, 0, 1,
  0, 1, -1, 0
};

static volatile int8_t encOldState = 3;
static volatile long encPosition = 0;     // raw transitions
static volatile long encPositionExt = 0;  // detents

static void IRAM_ATTR encoderISR() {
  uint32_t in = REG_READ(GPIO_IN_REG);  // GPIO 0-31; encoder is on GPIO 1 and 2
  int8_t sig1 = (in >> PIN_ENCODE_A) & 1;
  int8_t sig2 = (in >> PIN_ENCODE_B) & 1;
  int8_t thisState = sig1 | (sig2 << 1);

  if (encOldState != thisState) {
    encPosition += KNOBDIR[thisState | (encOldState << 2)];
    encOldState = thisState;
    if (thisState == 0 || thisState == 3) {  // LatchMode::TWO03
      encPositionExt = encPosition >> 1;
    }
  }
}

extern void clickThunk();
extern void doubleclickThunk();

InputManager::InputManager(DisplayManager &displayManager) : displayManager(displayManager) {
}

void InputManager::Setup() {
  pinMode(PIN_ENCODE_A, INPUT_PULLUP);
  pinMode(PIN_ENCODE_B, INPUT_PULLUP);
  uint32_t in = REG_READ(GPIO_IN_REG);
  encOldState = ((in >> PIN_ENCODE_A) & 1) | (((in >> PIN_ENCODE_B) & 1) << 1);

  attachInterrupt(digitalPinToInterrupt(PIN_ENCODE_A), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_ENCODE_B), encoderISR, CHANGE);

  button.attachClick([]() {
    clickThunk();
  });

  button.attachDoubleClick([]() {
      doubleclickThunk();
  });
}

void InputManager::Loop() {
  long position;
  noInterrupts();
  position = encPositionExt;
  interrupts();

  // Handle every detent turned since the last loop, not just one
  long delta = position - lastPosition;
  lastPosition = position;

  // Original mapping: library "clockwise" (position increasing) called the anticlockwise handler
  while (delta > 0) {
    displayManager.ProcessAnticlockwiseInput();
    delta--;
  }
  while (delta < 0) {
    displayManager.ProcessClockwiseInput();
    delta++;
  }

  button.tick();
}
