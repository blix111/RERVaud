#pragma once

namespace ModeLive {
  void begin(bool trainMode = true);
  void render();
  void handleEncoderDelta(int delta);
  void handleFilterDelta(int delta);
  void handleEncoderButton();
}
