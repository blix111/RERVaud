#pragma once
#include <Arduino.h>
#include "button_input.h"

// =============================================================================
// mode_manager.h — Machine à états des modes d'affichage du TrainBoard
// =============================================================================
// Rôle :
//   Gère les transitions entre les différents modes fonctionnels du TrainBoard
//   (cycle principal via `NAV2`, accès au mode `LIVE_TRAINS`, menu caché
//   `BRIGHTNESS`, et changements de mode commandés à distance depuis le Web).
//
// Architecture FreeRTOS :
//   - Exécuté exclusivement sur Core 1 dans `taskCore1Ui`.
//   - Publie le mode actif dans `g_currentMode` (atomique) pour l'interface Web
//     (Core 0) et consomme les requêtes Web dans `g_requestedMode` via `tick()`.
// =============================================================================

/// Ensemble des modes d'affichage et de réglage du TrainBoard.
/// L'ordre des premières valeurs (0..4) est partagé avec l'API Web (`g_requestedMode`).
enum class Mode : uint8_t {
  LIVE,        ///< Trafic temps réel : ponctualité/retards aux gares et trains en circulation
  LIVE_TRAINS, ///< Variante temps réel focalisée sur la position des trains sur rail/gare
  PAX,         ///< Carte thermique de fréquentation journalière des gares (voyageurs/jour)
  PMR,         ///< Carte d'accessibilité des gares selon la loi LHand (conforme/partiel/non)
  EXPLORE,     ///< Mode Ligne : exploration interactive ligne par ligne + sous-menu Settings
  CAL,         ///< Mode calibration matériel
  BRIGHTNESS   ///< Menu caché de réglage de luminosité (page 0 : LEDs, page 1 : afficheur)
};

namespace ModeManager {
  /// Initialise le mode de départ à `Mode::LIVE` et synchronise `g_currentMode`.
  void begin();

  /// Retourne le mode actuellement actif sur Core 1.
  Mode current();

  /// Retourne la sous-page active du menu `BRIGHTNESS` (0 = LEDs %, 1 = afficheur 0..15).
  uint8_t brightnessPage();

  /// Traite un événement bouton (`NAV2` court = cycle LIVE -> EXPLORE -> PAX -> PMR,
  /// `BOTH`/`HOLD_3S` = entrée/sortie `BRIGHTNESS`, `HOLD_ROTATE` = bascule `LIVE_TRAINS`).
  void handleButtonEvent(const ButtonEvent& ev);

  /// Point d'extension pour une rotation encodeur gérée au niveau global (actuellement
  /// déléguée directement à chaque mode dans `task_core1_ui.cpp`).
  void handleEncoderDelta(int delta);

  /// Consomme une éventuelle demande asynchrone de changement de mode émise par
  /// l'interface Web (`g_requestedMode`). À appeler à chaque tour de `taskCore1Ui`.
  void tick();
}

