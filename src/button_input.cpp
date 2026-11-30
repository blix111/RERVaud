#include "button_input.h"
#include "config.h"
#include <driver/gpio.h>

namespace {
  const uint32_t LONG_PRESS_MS = 600;
  const uint32_t HOLD_3S_MS = 2500; // 2.5s pour confort et réactivité
  const uint8_t EVENT_QUEUE_SIZE = 8;

  ButtonEvent eventQueue[EVENT_QUEUE_SIZE];
  uint8_t queueHead = 0, queueTail = 0, queueCount = 0;

  void pushEvent(ButtonId id, ButtonEventType type) {
    if (queueCount >= EVENT_QUEUE_SIZE) return;
    eventQueue[queueTail] = {id, type};
    queueTail = (queueTail + 1) % EVENT_QUEUE_SIZE;
    queueCount++;
  }

  // --- Décodage quadrature complet de l'encodeur sur interruptions matérielles ---
  // Table de Gray 16 états : index = (prevState << 2) | curState, state = (A << 1) | B.
  // Les rebonds mécaniques s'annulent naturellement (+1 / -1) sans jamais inverser le sens.
  DRAM_ATTR static const int8_t ENC_TRANSITION_TABLE[16] = {
     0, -1, +1,  0,
    +1,  0,  0, -1,
    -1,  0,  0, +1,
     0, +1, -1,  0
  };
  portMUX_TYPE encMux = portMUX_INITIALIZER_UNLOCKED;
  volatile uint8_t isrEncState = 0x03;
  volatile int8_t isrQuarterSteps = 0;
  volatile int16_t isrDetentDelta = 0;
  int16_t encoderDelta = 0;
  int16_t navHeldEncoderDelta = 0;

  void IRAM_ATTR encoderIsr() {
    uint8_t curState = ((uint8_t)(gpio_get_level((gpio_num_t)PIN_ENCODER_A) ? 1 : 0) << 1) |
                       (uint8_t)(gpio_get_level((gpio_num_t)PIN_ENCODER_B) ? 1 : 0);
    portENTER_CRITICAL_ISR(&encMux);
    if (curState != isrEncState) {
      isrQuarterSteps += ENC_TRANSITION_TABLE[(isrEncState << 2) | curState];
      isrEncState = curState;

      // Crans mécaniques de repos à A=HIGH, B=HIGH (0x03) :
      // un cran complet génère ±4 quarts de pas (seuil >= 2 tolère 1 front manqué
      // tout en rejetant les rebonds simples ±1 qui reviennent à 0).
      if (curState == 0x03) {
        if (isrQuarterSteps >= 2) {
          isrDetentDelta++;
        } else if (isrQuarterSteps <= -2) {
          isrDetentDelta--;
        }
        isrQuarterSteps = 0;
      } else if (isrQuarterSteps >= 4) {
        isrDetentDelta++;
        isrQuarterSteps -= 4;
      } else if (isrQuarterSteps <= -4) {
        isrDetentDelta--;
        isrQuarterSteps += 4;
      }
    }
    portEXIT_CRITICAL_ISR(&encMux);
  }

  // --- Gestion Boutons et Maintien pour Menu caché ---
  uint32_t bothDownSince = 0;
  bool hold3sTriggered = false;
  bool holdRotateTriggered = false;
  uint32_t lockoutUntil = 0;

  bool encWasDown = false;
  uint32_t encDownTime = 0;

  bool navWasDown = false;
  uint32_t navDownTime = 0;
  bool navLongFired = false;
  bool navRotateConsumed = false;

  void pollEncoder() {
    int16_t steps = 0;
    portENTER_CRITICAL(&encMux);
    steps = isrDetentDelta;
    isrDetentDelta = 0;
    portEXIT_CRITICAL(&encMux);

    if (steps == 0) return;

    bool navHeld = (digitalRead(PIN_BTN_NAV2) == LOW);
    bool encHeld = (digitalRead(PIN_ENCODER_BTN) == LOW);
    if (navHeld && !encHeld) {
      // Maintien Nav2 + rotation encodeur : filtrage cran par cran (sans changer de mode au relâchement)
      navHeldEncoderDelta += steps;
      navRotateConsumed = true;
      navLongFired = true;
      navWasDown = false;
    } else if (!navHeld && !encHeld) {
      encoderDelta += steps;
    }
  }

  void pollButtons() {
    uint32_t now = millis();
    bool encDown = (digitalRead(PIN_ENCODER_BTN) == LOW);
    bool navDown = (digitalRead(PIN_BTN_NAV2) == LOW);

    if (!navDown) {
      navRotateConsumed = false;
    }
    if (!encDown && !navDown) {
      holdRotateTriggered = false;
    }

    if (holdRotateTriggered) {
      bothDownSince = 0;
      encWasDown = false;
      navWasDown = false;
      return;
    }

    // Verrou post-déclenchement pour ne jamais émettre de faux clics au relâchement
    if (now < lockoutUntil) {
      encWasDown = false;
      navWasDown = false;
      return;
    }

    // 1. Détection maintien pour Menu caché (2.5s) :
    //    Déclenché soit par les 2 boutons enfoncés, soit par le clic encodeur maintenu !
    bool comboPressed = (encDown && navDown) || encDown;
    if (comboPressed) {
      if (bothDownSince == 0) {
        bothDownSince = now;
        hold3sTriggered = false;
      } else if (!hold3sTriggered && (now - bothDownSince >= HOLD_3S_MS)) {
        hold3sTriggered = true;
        lockoutUntil = now + 800; // 800 ms de verrouillage pour relâcher tranquillement
        pushEvent(ButtonId::BOTH, ButtonEventType::HOLD_3S);
        bothDownSince = 0;
        encWasDown = false;
        navWasDown = false;
        return;
      }
    } else {
      bothDownSince = 0;
      hold3sTriggered = false;
    }

    // 2. Gestion bouton Nav2 individuel (changement de mode au clic court)
    if (navRotateConsumed) {
      navWasDown = false;
    } else if (navDown && !encDown) {
      if (!navWasDown) {
        navWasDown = true;
        navDownTime = now;
        navLongFired = false;
      } else if (!navLongFired && (now - navDownTime >= LONG_PRESS_MS)) {
        navLongFired = true;
        pushEvent(ButtonId::NAV2, ButtonEventType::LONG_PRESS);
      }
    } else if (!navDown && navWasDown) {
      navWasDown = false;
      if (!navLongFired && (now - navDownTime >= 30) && (now - navDownTime < LONG_PRESS_MS)) {
        pushEvent(ButtonId::NAV2, ButtonEventType::SHORT_PRESS);
      }
    }

    // 3. Gestion bouton Encodeur individuel (clic court)
    if (encDown && !navDown) {
      if (!encWasDown) {
        encWasDown = true;
        encDownTime = now;
      }
    } else if (!encDown && encWasDown) {
      encWasDown = false;
      if (!hold3sTriggered && (now - encDownTime >= 30) && (now - encDownTime < HOLD_3S_MS)) {
        pushEvent(ButtonId::ENCODER, ButtonEventType::SHORT_PRESS);
      }
    }
  }
}

namespace ButtonInput {
  void begin() {
    pinMode(PIN_ENCODER_A, INPUT_PULLUP);
    pinMode(PIN_ENCODER_B, INPUT_PULLUP);
    pinMode(PIN_ENCODER_BTN, INPUT_PULLUP);
    pinMode(PIN_BTN_NAV2, INPUT_PULLUP);
    isrEncState = ((uint8_t)(digitalRead(PIN_ENCODER_A) ? 1 : 0) << 1) |
                  (uint8_t)(digitalRead(PIN_ENCODER_B) ? 1 : 0);
    isrQuarterSteps = 0;
    isrDetentDelta = 0;
    encoderDelta = 0;
    attachInterrupt(digitalPinToInterrupt(PIN_ENCODER_A), encoderIsr, CHANGE);
    attachInterrupt(digitalPinToInterrupt(PIN_ENCODER_B), encoderIsr, CHANGE);
  }

  void poll() {
    pollEncoder();
    pollButtons();
  }

  int takeEncoderDelta() {
    int d = encoderDelta;
    encoderDelta = 0;
    return d;
  }

  int takeNavHeldEncoderDelta() {
    int d = navHeldEncoderDelta;
    navHeldEncoderDelta = 0;
    return d;
  }

  bool popEvent(ButtonEvent& outEvent) {
    if (queueCount == 0) return false;
    outEvent = eventQueue[queueHead];
    queueHead = (queueHead + 1) % EVENT_QUEUE_SIZE;
    queueCount--;
    return true;
  }
}
