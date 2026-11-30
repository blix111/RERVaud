// =============================================================================
// mode_manager.cpp — Machine à états des modes d'affichage (Core 1)
// =============================================================================
// Rôle :
//   Orchestre les transitions entre les modes du TrainBoard :
//     - Cycle principal (clic court `NAV2`) : LIVE -> EXPLORE -> PAX -> PMR -> LIVE
//     - Variante temps réel `LIVE_TRAINS`   : bascule sur événement `HOLD_ROTATE`
//     - Menu caché `BRIGHTNESS`             : entrée/sortie par maintien 2.5 s
//       (`HOLD_3S`), 2 sous-pages (0 = LEDs %, 1 = afficheur 0..15) puis
//       sauvegarde NVS automatique à la fermeture.
//     - Changements distants depuis le Web  : consommés dans `tick()` via
//       l'atomique `g_requestedMode`.
//
// Architecture FreeRTOS :
//   - Toutes les fonctions sont appelées depuis Core 1 (`taskCore1Ui`).
//   - À chaque transition, `g_currentMode.store(...)` informe immédiatement Core 0.
// =============================================================================

#include "mode_manager.h"
#include "shared_state.h"
#include "led_driver.h"
#include "display_driver.h"
#include "sys_log.h"

namespace {
  uint8_t brightPage = 0;                 // Sous-page du menu BRIGHTNESS : 0 = LEDs, 1 = afficheur 14 seg.
  Mode currentMode = Mode::LIVE;          // Mode actif courant
  Mode modeBeforeBrightness = Mode::LIVE; // Mode mémorisé pour y revenir en quittant `BRIGHTNESS`

  /// Retourne le nom lisible d'un mode pour les traces `SysLog`.
  const char* modeName(Mode m) {
    switch (m) {
      case Mode::LIVE:        return "LIVE";
      case Mode::LIVE_TRAINS: return "LIVE_TRAINS";
      case Mode::EXPLORE:     return "MODE LIGNE";
      case Mode::PAX:         return "PAX";
      case Mode::PMR:         return "PMR";
      case Mode::CAL:         return "CAL";
      case Mode::BRIGHTNESS:  return "LUMINOSITE";
      default:                return "?";
    }
  }

  /// Définit le cycle de navigation standard déclenché par un clic court sur `NAV2`.
  /// Depuis `LIVE` ou `LIVE_TRAINS`, on passe toujours à `EXPLORE` (Mode Ligne).
  Mode nextInCycle(Mode m) {
    switch (m) {
      case Mode::LIVE:        return Mode::EXPLORE;
      case Mode::LIVE_TRAINS: return Mode::EXPLORE;
      case Mode::EXPLORE:     return Mode::PAX;
      case Mode::PAX:         return Mode::PMR;
      case Mode::PMR:         return Mode::LIVE;
      default:                return Mode::LIVE;
    }
  }
}

namespace ModeManager {
  /// Démarre l'application sur le mode `LIVE` et publie l'état dans `g_currentMode`.
  void begin() {
    currentMode = Mode::LIVE;
    g_currentMode.store((uint8_t)currentMode);
  }

  /// Retourne le mode actif courant.
  Mode current() {
    return currentMode;
  }

  /// Retourne la sous-page active du menu luminosité (0 = LEDs, 1 = afficheur).
  uint8_t brightnessPage() {
    return brightPage;
  }

  /// Applique les transitions de mode provoquées par un événement bouton.
  void handleButtonEvent(const ButtonEvent& ev) {
    // 1. Deuxième mode LIVE (trains en temps réel focalisés sur leur LED rail/gare) :
    //    bascule entre `LIVE` et `LIVE_TRAINS` (en sauvegardant si l'on quitte `BRIGHTNESS`).
    if (ev.type == ButtonEventType::HOLD_ROTATE) {
      if (currentMode == Mode::BRIGHTNESS) {
        LedDriver::saveBrightness();
        DisplayDriver::saveBrightness();
      }
      if (currentMode != Mode::LIVE_TRAINS) {
        currentMode = Mode::LIVE_TRAINS;
      } else {
        currentMode = Mode::LIVE;
      }
      g_currentMode.store((uint8_t)currentMode);
      SysLog::logf(SysLog::Level::INFO, "Mode -> %s", modeName(currentMode));
      return;
    }

    // 2. Menu caché luminosité : maintien 2.5 s (clic encodeur seul, ou encodeur + Nav2).
    //    À l'entrée : mémorise `modeBeforeBrightness` et ouvre la page 0 (LEDs).
    //    À la sortie (ou timeout 15 s depuis `taskCore1Ui`) : restaure le mode précédent
    //    et persiste les deux luminosités en NVS.
    if (ev.button == ButtonId::BOTH && ev.type == ButtonEventType::HOLD_3S) {
      if (currentMode != Mode::BRIGHTNESS) {
        modeBeforeBrightness = currentMode;
        currentMode = Mode::BRIGHTNESS;
        brightPage = 0;
      } else {
        currentMode = modeBeforeBrightness;
        LedDriver::saveBrightness();
        DisplayDriver::saveBrightness();
      }
      g_currentMode.store((uint8_t)currentMode);
      return;
    }

    // 3. Navigation interne au menu luminosité :
    //    1er clic court -> passe de la page 0 (LEDs) à la page 1 (afficheur 14 segments) ;
    //    2e clic court  -> valide, sauvegarde en NVS et revient au mode d'origine.
    if (currentMode == Mode::BRIGHTNESS) {
      if (ev.type == ButtonEventType::SHORT_PRESS) {
        if (brightPage == 0) {
          brightPage = 1;
        } else {
          currentMode = modeBeforeBrightness;
          LedDriver::saveBrightness();
          DisplayDriver::saveBrightness();
          g_currentMode.store((uint8_t)currentMode);
        }
      }
      return;
    }

    // 4. Clic court sur NAV2 : avance dans le cycle principal des modes d'affichage.
    if (ev.button == ButtonId::NAV2 && ev.type == ButtonEventType::SHORT_PRESS) {
      currentMode = nextInCycle(currentMode);
      g_currentMode.store((uint8_t)currentMode);
      SysLog::logf(SysLog::Level::INFO, "Mode -> %s", modeName(currentMode));
    }
    // Note : `ButtonId::ENCODER` est délégué directement au mode actif dans `task_core1_ui.cpp`
    // (ex. navigation dans les sous-menus de `EXPLORE` ou sélection en `LIVE`).
  }

  /// Point d'extension inutilisé : les rotations encodeur sont routées dans `task_core1_ui.cpp`.
  void handleEncoderDelta(int delta) {
    (void)delta;
  }

  /// Consomme atomiquement (`exchange(-1)`) une éventuelle demande de changement
  /// de mode envoyée par le serveur Web (Core 0). Seuls les modes d'affichage
  /// `LIVE..EXPLORE` (0..4) sont acceptés depuis le Web (exclut `CAL`/`BRIGHTNESS`).
  void tick() {
    int8_t req = g_requestedMode.exchange(-1);
    if (req >= 0 && req <= (int8_t)Mode::EXPLORE) {
      Mode m = (Mode)req;
      if (m != currentMode) {
        currentMode = m;
        g_currentMode.store((uint8_t)currentMode);
        SysLog::logf(SysLog::Level::INFO, "Mode (Web) -> %s", modeName(currentMode));
      }
    }
  }
}

