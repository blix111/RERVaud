// =============================================================================
// led_driver.cpp — Pilote matériel WS2812B (800 kHz) sur périphérique RMT
// =============================================================================
// Rôle :
//   Gère les 4 chaînes de LEDs adressables WS2812B du TrainBoard via les 4
//   canaux matériels RMT TX de l'ESP32-S3. Utiliser le RMT plutôt que du
//   bit-banging logiciel garantit un timing sub-microseconde parfait même
//   lorsque le Wi-Fi (Core 0) et les interruptions encodeur tournent.
//
// Détails du timing RMT (horloge 10 MHz => 1 tick = 100 ns = 0.1 µs) :
//   - Bit '1' WS2812B : HIGH 8 ticks (800 ns) + LOW 4 ticks (400 ns) = 1.2 µs
//   - Bit '0' WS2812B : HIGH 4 ticks (400 ns) + LOW 8 ticks (800 ns) = 1.2 µs
//   - Fréquence effective : 1 / 1.2 µs ≈ 833 kHz (pleinement conforme à la
//     spécification WS2812B 800 kHz ±150 ns).
//   - Ordre des octets sur le fil : GRB (Vert, Rouge, Bleu), poids fort d'abord
//     (MSB-first, bit 23 -> bit 0).
//   - Durée d'envoi d'un bus complet (250 LEDs × 24 bits × 1.2 µs) ≈ 7.2 ms.
//
// Clé NVS : namespace "trainboard", clé "bright" (uint8_t, 1..10 %).
// =============================================================================

#include "led_driver.h"
#include "config.h"
#include <string.h>
#include <Preferences.h>

namespace {
  // Correspondance numéro de bus logique (0..3) -> GPIO physique ESP32-S3.
  const uint8_t LED_BUS[NUM_BUSES] = {PIN_BUS_0, PIN_BUS_1, PIN_BUS_2, PIN_BUS_3};

  // Framebuffer RGB en RAM : stocke les couleurs brutes (0..255) avant
  // application de la luminosité globale `g_brightness`.
  // Taille : 4 × 250 × 3 = 3 000 octets.
  uint8_t frameBuf[NUM_BUSES][MAX_LEDS_PER_BUS][3];

  // Tampon de symboles RMT réutilisé séquentiellement pour chaque bus :
  // 250 LEDs × 24 bits = 6 000 symboles `rmt_data_t` (4 octets/symbole = 24 Ko).
  rmt_data_t rmtBuf[MAX_LEDS_PER_BUS * 24];

  // Luminosité globale en pourcentage (strictement bornée de 1 à 10 %).
  // Valeur par défaut réduite (`LED_BRIGHTNESS = 5`) pour le confort visuel et le budget USB 5 V.
  uint8_t g_brightness = LED_BRIGHTNESS;

  /// Applique la luminosité globale `g_brightness` (%) à une composante RGB.
  /// Préserve un plancher de 1 lorsqu'une composante non nulle est atténuée par
  /// une luminosité non nulle (évite qu'une couleur sombre ne disparaisse à 1..3 %).
  uint8_t scaleBrightness(uint8_t v) {
    if (v == 0 || g_brightness == 0) return 0;
    uint32_t res = ((uint32_t)v * g_brightness) / 100;
    if (res == 0 && v > 0 && g_brightness > 0) res = 1;
    return (uint8_t)res;
  }

  /// Sérialise le framebuffer d'un bus en symboles RMT WS2812B (GRB, MSB-first)
  /// et lance la transmission matérielle bloquante jusqu'à la fin de la trame.
  void flushBus(uint8_t bus) {
    int k = 0;
    for (int i = 0; i < MAX_LEDS_PER_BUS; i++) {
      // Mise à l'échelle dynamique à l'envoi : `frameBuf` reste intact si l'on
      // ajuste la luminosité en direct dans le menu `BRIGHTNESS`.
      uint8_t r = scaleBrightness(frameBuf[bus][i][0]);
      uint8_t g = scaleBrightness(frameBuf[bus][i][1]);
      uint8_t b = scaleBrightness(frameBuf[bus][i][2]);
      // Empaquetage 24 bits au format natif WS2812B : G[23:16], R[15:8], B[7:0].
      uint32_t grb = ((uint32_t)g << 16) | ((uint32_t)r << 8) | b;
      for (int bit = 23; bit >= 0; bit--) {
        if (grb & (1UL << bit)) {
          // Bit '1' : 800 ns HIGH (T1H) puis 400 ns LOW (T1L) à 10 MHz
          rmtBuf[k].level0 = 1; rmtBuf[k].duration0 = 8;
          rmtBuf[k].level1 = 0; rmtBuf[k].duration1 = 4;
        } else {
          // Bit '0' : 400 ns HIGH (T0H) puis 800 ns LOW (T0L) à 10 MHz
          rmtBuf[k].level0 = 1; rmtBuf[k].duration0 = 4;
          rmtBuf[k].level1 = 0; rmtBuf[k].duration1 = 8;
        }
        k++;
      }
    }
    // Envoi complet sur le canal RMT du bus ; le temps entre deux `flushBus()`
    // assure largement le signal RESET (> 50 µs à l'état bas) des WS2812B.
    rmtWrite(LED_BUS[bus], rmtBuf, k, RMT_WAIT_FOR_EVER);
  }
}

namespace LedDriver {
  /// Restaure la luminosité depuis NVS ("trainboard"/"bright") et initialise
  /// les 4 canaux RMT TX avec 1 bloc mémoire chacun à 10 MHz (100 ns/tick).
  void begin() {
    Preferences prefs;
    prefs.begin("trainboard", true);
    g_brightness = prefs.getUChar("bright", LED_BRIGHTNESS);
    prefs.end();
    if (g_brightness < LED_BRIGHTNESS_MIN) g_brightness = LED_BRIGHTNESS_MIN;
    if (g_brightness > LED_BRIGHTNESS_MAX) g_brightness = LED_BRIGHTNESS_MAX;

    for (int i = 0; i < NUM_BUSES; i++) {
      // L'ESP32-S3 dispose exactement de 4 canaux TX RMT : 1 bloc mémoire par canal.
      rmtInit(LED_BUS[i], RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, 10000000);
    }
    clearAll();
  }

  /// Écrit un pixel RGB dans le framebuffer RAM (avec contrôle de bornes).
  void setPixel(uint8_t bus, uint16_t index, uint8_t r, uint8_t g, uint8_t b) {
    if (bus >= NUM_BUSES || index >= MAX_LEDS_PER_BUS) return;
    frameBuf[bus][index][0] = r;
    frameBuf[bus][index][1] = g;
    frameBuf[bus][index][2] = b;
  }

  /// Efface (met à 0) toutes les LEDs d'un bus dans le framebuffer RAM.
  void clearBus(uint8_t bus) {
    if (bus >= NUM_BUSES) return;
    memset(frameBuf[bus], 0, sizeof(frameBuf[bus]));
  }

  /// Efface les framebuffers RAM des 4 bus.
  void clearAll() {
    for (int bus = 0; bus < NUM_BUSES; bus++) clearBus(bus);
  }

  /// Rafraîchit matériellement un unique bus LED.
  void show(uint8_t bus) {
    if (bus >= NUM_BUSES) return;
    flushBus(bus);
  }

  /// Rafraîchit matériellement les 4 bus LED l'un après l'autre.
  void showAll() {
    for (int bus = 0; bus < NUM_BUSES; bus++) flushBus(bus);
  }

  /// Alias de `setBrightnessPercent()`.
  void setBrightness(uint8_t v) {
    setBrightnessPercent(v);
  }

  /// Alias de `getBrightnessPercent()`.
  uint8_t getBrightness() {
    return getBrightnessPercent();
  }

  /// Définit la luminosité globale en RAM (bornée de `LED_BRIGHTNESS_MIN` à `LED_BRIGHTNESS_MAX` : 1..10 %).
  void setBrightnessPercent(uint8_t percent) {
    if (percent < LED_BRIGHTNESS_MIN) percent = LED_BRIGHTNESS_MIN;
    if (percent > LED_BRIGHTNESS_MAX) percent = LED_BRIGHTNESS_MAX;
    g_brightness = percent;
  }

  /// Retourne la luminosité globale courante en pourcentage (1..10).
  uint8_t getBrightnessPercent() {
    return g_brightness;
  }

  /// Enregistre la luminosité globale dans la NVS ("trainboard"/"bright").
  void saveBrightness() {
    Preferences prefs;
    prefs.begin("trainboard", false);
    prefs.putUChar("bright", g_brightness);
    prefs.end();
  }
}

