#pragma once
#include <Arduino.h>

enum class ButtonId : uint8_t { ENCODER, NAV2, BOTH };
enum class ButtonEventType : uint8_t { SHORT_PRESS, LONG_PRESS, HOLD_3S, HOLD_ROTATE };

struct ButtonEvent {
  ButtonId button;
  ButtonEventType type;
};

namespace ButtonInput {
  void begin();
  void poll();                         // à appeler à chaque tick de task_core1_ui, jamais bloquant
  int takeEncoderDelta();               // delta accumulé depuis le dernier appel, remis à zéro
  int takeNavHeldEncoderDelta();        // delta accumulé pendant que Nav2 est maintenu, remis à zéro
  bool popEvent(ButtonEvent& outEvent); // dépile le prochain événement court/long, false si aucun
}
