#pragma once
#include <Arduino.h>

// =============================================================================
// led_driver.h — Pilote matériel WS2812B multi-bus via périphérique RMT
// =============================================================================
// Rôle :
//   Fournit un tampon d'image RGB en RAM pour les 4 bus LED du TrainBoard
//   (`NUM_BUSES` × `MAX_LEDS_PER_BUS`) et transmet les trames WS2812B (800 kHz,
//   ordre GRB) via le périphérique matériel RMT de l'ESP32-S3, sans jamais
//   désactiver les interruptions CPU.
//
// Architecture FreeRTOS :
//   - Piloté principalement depuis Core 1 (`taskCore1Ui`) à 50 Hz max.
//   - Également utilisé par `CalibTool` lorsque le Studio prend le contrôle
//     (`g_studioLedOverride == true`) ou en mode CAL exclusif.
//   - Les requêtes de luminosité venant du serveur Web (Core 0) passent par
//     l'atomique `g_pendingLedBright` afin que l'accès RMT reste sur Core 1.
//
// Clé NVS (namespace "trainboard") :
//   - "bright" : luminosité globale en pourcentage (uint8_t, 1..10 %).
// =============================================================================

namespace LedDriver {
  /// Restaure la luminosité depuis la NVS, initialise les 4 canaux RMT à 10 MHz
  /// et vide les tampons (sans encore rafraîchir les LEDs).
  void begin();

  /// Définit la couleur RGB brute (0..255) d'une LED dans le tampon RAM.
  /// Ne déclenche aucun envoi matériel tant que `show()` ou `showAll()` n'est pas appelé.
  void setPixel(uint8_t bus, uint16_t index, uint8_t r, uint8_t g, uint8_t b);

  /// Met à zéro (noir) toutes les LEDs d'un bus dans le tampon RAM.
  void clearBus(uint8_t bus);

  /// Met à zéro (noir) les tampons RAM des 4 bus.
  void clearAll();

  /// Encode le tampon RAM du bus demandé (avec mise à l'échelle de luminosité)
  /// et transmet la trame WS2812B sur la broche RMT correspondante.
  void show(uint8_t bus);

  /// Transmet séquentiellement les 4 bus LED vers le matériel.
  void showAll();

  // --- Luminosité globale (1..10 %, cf. LED_BRIGHTNESS_MIN / LED_BRIGHTNESS_MAX) ---

  /// Alias de `setBrightnessPercent()` (conservé pour compatibilité).
  void setBrightness(uint8_t v);
  /// Alias de `getBrightnessPercent()`.
  uint8_t getBrightness();
  /// Modifie la luminosité globale en RAM (bornée à 1..10 %), sans écriture NVS.
  void setBrightnessPercent(uint8_t percent);
  /// Retourne la luminosité globale courante en pourcentage (1..10).
  uint8_t getBrightnessPercent();
  /// Persiste la luminosité courante dans la NVS ("trainboard" / "bright").
  void saveBrightness();
}

