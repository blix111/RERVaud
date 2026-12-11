#pragma once
#include <Arduino.h>
#include "button_input.h"

// =============================================================================
// mode_manager.h — Machine à états des modes d'affichage du TrainBoard
// =============================================================================
// Rôle :
//   Gère les transitions entre les différents modes fonctionnels du TrainBoard
//   (cycle principal via `NAV2`, menu caché `BRIGHTNESS`, et changements de
//   mode commandés à distance depuis le portail Web).
//
// Architecture FreeRTOS :
//   - Exécuté exclusivement sur Core 1 dans `taskCore1Ui`.
//   - Publie le mode actif dans `g_currentMode` (atomique) pour l'interface Web
//     (Core 0) et consomme les requêtes Web dans `g_requestedMode` via `tick()`.
// =============================================================================

/// Ensemble des modes d'affichage et de réglage du TrainBoard.
/// Les valeurs `0..3` sont partagées avec l'API Web (`/api/mode`, `g_requestedMode`).
enum class Mode : uint8_t {
  LIVE       = 0, ///< Trafic temps réel : position des trains et ponctualité (retards)
  PAX        = 1, ///< Carte d'affluence journalière des gares (6 paliers voyageurs/jour)
  PMR        = 2, ///< Carte d'accessibilité des gares selon la loi LHand (4 statuts)
  EXPLORE    = 3, ///< Mode Ligne : exploration interactive ligne par ligne, Carrousel & Serpentin
  BRIGHTNESS = 4  ///< Menu caché de réglage de luminosité (page 0 : LEDs 1..10 %, page 1 : afficheur 0..15)
};

namespace ModeManager {
  /// Initialise le mode de départ à `Mode::LIVE` et synchronise `g_currentMode`.
  void begin();

  /// Retourne le mode actuellement actif sur Core 1.
  Mode current();

  /// Retourne la sous-page active du menu `BRIGHTNESS` (0 = LEDs %, 1 = afficheur 0..15).
  uint8_t brightnessPage();

  /// Traite un événement bouton (`NAV2` court = cycle LIVE -> EXPLORE -> PAX -> PMR,
  /// `BOTH`/`HOLD_3S` = entrée/sortie `BRIGHTNESS`).
  void handleButtonEvent(const ButtonEvent& ev);

  /// Consomme une éventuelle demande asynchrone de changement de mode émise par
  /// l'interface Web (`g_requestedMode`). À appeler à chaque tour de `taskCore1Ui`.
  void tick();
}
