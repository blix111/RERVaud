#pragma once
#include <Arduino.h>

// =============================================================================
// display_driver.h — Pilote de l'afficheur 4 × 14 segments I2C (HT16K33)
// =============================================================================
// Rôle :
//   Pilote l'afficheur alphanumérique 4 caractères 14 segments connecté sur le
//   bus I2C (50 kHz, adresse `DISPLAY_I2C_ADDR` = 0x70). Supporte l'affichage
//   fixe sur 4 caractères, le défilement horizontal non bloquant pour les
//   textes longs (noms de gares, messages d'état) et le réglage matériel de
//   luminosité PWM du contrôleur HT16K33 (16 niveaux : 0..15).
//
// Architecture FreeRTOS :
//   - Utilisé exclusivement depuis Core 1 (`taskCore1Ui`) afin d'éviter toute
//     contention sur le bus I2C `Wire`.
//   - Les demandes de changement de luminosité issues du Web (Core 0) passent
//     par l'atomique `g_pendingDispBright`.
//
// Clé NVS (namespace "trainboard") :
//   - "dbright" : niveau matériel de luminosité HT16K33 (uint8_t, 0..15, défaut 4).
// =============================================================================

namespace DisplayDriver {
  /// Initialise le bus I2C à 50 kHz, réveille l'oscillateur du HT16K33,
  /// restaure la luminosité depuis la NVS et active l'affichage.
  void begin();

  /// Affiche immédiatement jusqu'à 4 caractères fixes (complétés par des espaces)
  /// et interrompt tout défilement en cours.
  void showText(const char* text4);

  /// Lance un défilement horizontal non bloquant de `fullText` (tronqué à 63 car.),
  /// avançant d'un caractère toutes les `stepIntervalMs` millisecondes via `update()`.
  void showScrolling(const char* fullText, uint32_t stepIntervalMs);

  /// À appeler périodiquement (ex. à 50 Hz) : fait avancer la fenêtre de
  /// défilement d'un cran lorsque l'intervalle écoulé atteint `stepIntervalMs`.
  void update();

  /// Applique un niveau de luminosité matériel HT16K33 (0 = minimal .. 15 = maximal).
  void setBrightness(uint8_t level0to15);

  /// Retourne le niveau matériel de luminosité courant (0..15).
  uint8_t getBrightness();

  /// Sauvegarde le niveau de luminosité courant en NVS ("trainboard" / "dbright").
  void saveBrightness();

  /// Convertit un pourcentage (0..100 %) en niveau matériel (0..15) et l'applique.
  void setBrightnessPercent(uint8_t percent);
}

