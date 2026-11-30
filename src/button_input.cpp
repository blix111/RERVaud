// =============================================================================
// button_input.cpp — Décodage quadrature IRAM et gestion des boutons poussoirs
// =============================================================================
// Rôle :
//   Capture les rotations de l'encodeur mécanique sans perte de pas (même en
//   rotation rapide ou pendant les accès flash NVS) grâce à une ISR en IRAM,
//   et échantillonne les deux poussoirs (`ENCODER` et `NAV2`) à 200 Hz sur
//   Core 1 pour générer des événements propres (`SHORT_PRESS`, `LONG_PRESS`,
//   `HOLD_3S`) ainsi que des deltas d'encodeur simples ou combinés à `NAV2`.
//
// Architecture & synchronisation :
//   - ISR `encoderIsr()` (`IRAM_ATTR`) + table `ENC_TRANSITION_TABLE` (`DRAM_ATTR`) :
//     s'exécutent entièrement en RAM interne afin de ne jamais provoquer de
//     Cache-Disable Panic lorsque Core 0/1 écrit dans la flash NVS.
//   - Spinlock FreeRTOS `encMux` (`portMUX_TYPE`) : garantit l'atomicité des
//     transferts de `isrDetentDelta` entre l'ISR et `pollEncoder()` (Core 1).
//   - `poll()`, `take*Delta()` et `popEvent()` tournent exclusivement sur Core 1.
// =============================================================================

#include "button_input.h"
#include "config.h"
#include <driver/gpio.h>

namespace {
  // Seuils temporels des gestes boutons (en millisecondes).
  const uint32_t LONG_PRESS_MS = 600;  // Maintien considéré comme appui long sur NAV2
  const uint32_t HOLD_3S_MS = 2500;    // 2.5 s (nommé HOLD_3S) pour confort et réactivité
  const uint8_t EVENT_QUEUE_SIZE = 8;  // Capacité de la file circulaire d'événements

  // File FIFO circulaire alimentée par `pollButtons()` et vidée par `popEvent()`.
  ButtonEvent eventQueue[EVENT_QUEUE_SIZE];
  uint8_t queueHead = 0, queueTail = 0, queueCount = 0;

  /// Empile un événement bouton si la file n'est pas pleine (les événements
  /// excédentaires sont ignorés silencieusement pour rester strictement non bloquant).
  void pushEvent(ButtonId id, ButtonEventType type) {
    if (queueCount >= EVENT_QUEUE_SIZE) return;
    eventQueue[queueTail] = {id, type};
    queueTail = (queueTail + 1) % EVENT_QUEUE_SIZE;
    queueCount++;
  }

  // --- Décodage quadrature complet de l'encodeur sur interruptions matérielles ---
  // Un encodeur rotatif en quadrature produit un code de Gray sur 2 bits :
  //   state = (A << 1) | B  ∈ {0b00, 0b01, 0b10, 0b11}
  // En tournant d'un cran complet depuis la position de repos (0b11), les signaux
  // parcourent 4 transitions élémentaires ("quarts de pas") :
  //   Sens horaire     : 11 -> 10 -> 00 -> 01 -> 11  (somme = +4)
  //   Sens antihoraire : 11 -> 01 -> 00 -> 10 -> 11  (somme = -4)
  //
  // Table de transition 16 états indexée par `(prevState << 2) | curState` :
  //   - Transitions valides (1 seul bit modifié) : +1 ou -1 selon le sens.
  //   - État inchangé (diag.) ou 2 bits changés d'un coup (glitch) : 0.
  //   - Les rebonds mécaniques font des allers-retours (+1 / -1) qui s'annulent
  //     naturellement sans jamais inverser le sens perçu.
  // `DRAM_ATTR` garantit que la table reste en RAM interne accessible en ISR.
  DRAM_ATTR static const int8_t ENC_TRANSITION_TABLE[16] = {
     0, -1, +1,  0,
    +1,  0,  0, -1,
    -1,  0,  0, +1,
     0, +1, -1,  0
  };

  // Spinlock protégeant l'état partagé entre `encoderIsr()` et `pollEncoder()`.
  portMUX_TYPE encMux = portMUX_INITIALIZER_UNLOCKED;
  volatile uint8_t isrEncState = 0x03;     // Dernier état (A<<1)|B connu (repos = 0b11)
  volatile int8_t isrQuarterSteps = 0;     // Accumulateur de quarts de pas du cran en cours
  volatile int16_t isrDetentDelta = 0;     // Nombre de crans validés en attente de lecture
  int16_t encoderDelta = 0;                // Crans accumulés sans bouton maintenu
  int16_t navHeldEncoderDelta = 0;         // Crans accumulés pendant le maintien de NAV2

  /// Routine d'interruption (ISR) déclenchée sur chaque front (`CHANGE`) de A ou B.
  /// Placée en `IRAM_ATTR` et utilise `gpio_get_level()` (accès registre direct,
  /// sûr en ISR contrairement à `digitalRead()`).
  void IRAM_ATTR encoderIsr() {
    uint8_t curState = ((uint8_t)(gpio_get_level((gpio_num_t)PIN_ENCODER_A) ? 1 : 0) << 1) |
                       (uint8_t)(gpio_get_level((gpio_num_t)PIN_ENCODER_B) ? 1 : 0);
    portENTER_CRITICAL_ISR(&encMux);
    if (curState != isrEncState) {
      isrQuarterSteps += ENC_TRANSITION_TABLE[(isrEncState << 2) | curState];
      isrEncState = curState;

      // Validation des crans mécaniques :
      // Au repos entre deux crans, l'encodeur revient toujours à A=HIGH, B=HIGH (0x03).
      // Un cran propre vaut ±4 quarts de pas : au retour sur 0x03, un seuil de ±2
      // tolère un front manqué lors d'une rotation rapide tout en rejetant un rebond
      // simple (±1 qui retombe à 0). Les branches `±4` prennent le relais si l'utilisateur
      // enchaîne plusieurs crans si vite que 0x03 n'est pas échantillonné entre deux.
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

  // --- État interne de la machine à états des boutons poussoirs ---
  uint32_t bothDownSince = 0;        // Horodatage début de maintien (combo / clic encodeur)
  bool hold3sTriggered = false;      // Empêche de réémettre `HOLD_3S` tant que maintenu
  bool holdRotateTriggered = false;  // Verrou dédié aux combinaisons maintien+rotation
  uint32_t lockoutUntil = 0;         // Fenêtre de grâce post-HOLD_3S anti-faux-clic

  bool encWasDown = false;           // État précédent du poussoir encodeur
  uint32_t encDownTime = 0;          // Instant d'enfoncement du poussoir encodeur

  bool navWasDown = false;           // État précédent du bouton NAV2
  uint32_t navDownTime = 0;          // Instant d'enfoncement du bouton NAV2
  bool navLongFired = false;         // true une fois `LONG_PRESS` émis sur cet appui
  bool navRotateConsumed = false;    // true si NAV2 a servi de modificateur de rotation

  /// Transfère atomiquement les crans accumulés par l'ISR vers l'un des deux
  /// compteurs applicatifs (`navHeldEncoderDelta` ou `encoderDelta`).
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
      // Maintien Nav2 + rotation encodeur : filtrage cran par cran en LIVE ou
      // vitesse du serpentin en EXPLORE. On marque l'appui NAV2 comme consommé
      // afin qu'il ne déclenche ni `LONG_PRESS` ni `SHORT_PRESS` au relâchement.
      navHeldEncoderDelta += steps;
      navRotateConsumed = true;
      navLongFired = true;
      navWasDown = false;
    } else if (!navHeld && !encHeld) {
      // Rotation libre standard (navigation dans le mode actif ou luminosité).
      encoderDelta += steps;
    }
  }

  /// Échantillonne les deux poussoirs (actifs à LOW) et détecte :
  /// 1. Maintien 2.5 s -> `BOTH` / `HOLD_3S` (menu caché luminosité) ;
  /// 2. Appui long (>= 600 ms) ou court (30..599 ms au relâchement) sur `NAV2` ;
  /// 3. Appui court (30..2499 ms au relâchement) sur `ENCODER`.
  void pollButtons() {
    uint32_t now = millis();
    bool encDown = (digitalRead(PIN_ENCODER_BTN) == LOW);
    bool navDown = (digitalRead(PIN_BTN_NAV2) == LOW);

    // Réarme les drapeaux de combinaison dès que le/les boutons sont relâchés.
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

    // Verrou temporaire post-déclenchement (800 ms après `HOLD_3S`) pour que
    // le relâchement naturel des boutons n'émette jamais de clic parasite.
    if (now < lockoutUntil) {
      encWasDown = false;
      navWasDown = false;
      return;
    }

    // 1. Détection maintien prolongé pour Menu caché Luminosité (2.5 s) :
    //    Déclenché soit par les 2 boutons enfoncés, soit par le clic encodeur maintenu.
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
        // Appui long émis dès que le seuil est atteint (sans attendre le relâchement).
        navLongFired = true;
        pushEvent(ButtonId::NAV2, ButtonEventType::LONG_PRESS);
      }
    } else if (!navDown && navWasDown) {
      navWasDown = false;
      // Anti-rebond minimal de 30 ms : un appui plus court est ignoré comme rebond.
      if (!navLongFired && (now - navDownTime >= 30) && (now - navDownTime < LONG_PRESS_MS)) {
        pushEvent(ButtonId::NAV2, ButtonEventType::SHORT_PRESS);
      }
    }

    // 3. Gestion bouton Encodeur individuel (clic court validé au relâchement)
    if (encDown && !navDown) {
      if (!encWasDown) {
        encWasDown = true;
        encDownTime = now;
      }
    } else if (!encDown && encWasDown) {
      encWasDown = false;
      // Validé uniquement si le maintien n'a pas déjà déclenché `HOLD_3S`.
      if (!hold3sTriggered && (now - encDownTime >= 30) && (now - encDownTime < HOLD_3S_MS)) {
        pushEvent(ButtonId::ENCODER, ButtonEventType::SHORT_PRESS);
      }
    }
  }
}

namespace ButtonInput {
  /// Configure les broches en `INPUT_PULLUP`, initialise l'état quadrature de
  /// départ et attache l'ISR `encoderIsr` sur les deux voies A et B (`CHANGE`).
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

  /// Met à jour les compteurs d'encodeur puis l'état des boutons.
  /// L'ordre est important : `pollEncoder()` doit tourner avant `pollButtons()`
  /// afin que `navRotateConsumed` soit positionné avant l'évaluation de `NAV2`.
  void poll() {
    pollEncoder();
    pollButtons();
  }

  /// Retourne et remet à zéro le delta de rotation libre de l'encodeur.
  int takeEncoderDelta() {
    int d = encoderDelta;
    encoderDelta = 0;
    return d;
  }

  /// Retourne et remet à zéro le delta de rotation effectué avec `NAV2` maintenu.
  int takeNavHeldEncoderDelta() {
    int d = navHeldEncoderDelta;
    navHeldEncoderDelta = 0;
    return d;
  }

  /// Dépile l'événement le plus ancien de la file FIFO (`false` si vide).
  bool popEvent(ButtonEvent& outEvent) {
    if (queueCount == 0) return false;
    outEvent = eventQueue[queueHead];
    queueHead = (queueHead + 1) % EVENT_QUEUE_SIZE;
    queueCount--;
    return true;
  }
}

