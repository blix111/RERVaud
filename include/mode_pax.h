#pragma once
#include <Arduino.h>

namespace ModePax {
  void begin();
  void render();
  void handleEncoderDelta(int delta);
  int8_t getSelectedGare();
  void requestSelectGare(int8_t gareIdx); // -1 = vue globale
}
