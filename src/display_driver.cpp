// =============================================================================
// display_driver.cpp — Pilote I2C de l'afficheur 4 × 14 segments (HT16K33)
// =============================================================================
// Rôle :
//   Contrôle directement le circuit Holtek HT16K33 sur le bus I2C (50 kHz,
//   adresse `DISPLAY_I2C_ADDR` = 0x70) sans bibliothèque externe lourde.
//
// Commandes I2C du HT16K33 utilisées :
//   - `0x00`        : Pointeur d'adresse Display Data RAM (digit 0..3, 2 octets/digit,
//                     auto-incrémenté à chaque octet écrit, format little-endian).
//   - `0x21`        : System Setup (`0x20 | 0x01`) — sort du mode veille et
//                     démarre l'oscillateur interne.
//   - `0xA0`        : ROW/INT Set — configure la broche ROW/INT en pilote de ligne.
//   - `0xE0 | lvl`  : Dimming Set — règle le PWM matériel de (lvl+1)/16 (lvl = 0..15).
//   - `0x81`        : Display Setup (`0x80 | 0x01`) — allume l'affichage, blink OFF.
//
// Architecture FreeRTOS : appelé sur Core 1 (`taskCore1Ui`) et en mode CAL.
// Clé NVS : namespace "trainboard", clé "dbright" (uint8_t, 0..15, défaut 4).
// =============================================================================

#include "display_driver.h"
#include <Wire.h>
#include "config.h"
#include <string.h>
#include <ctype.h>
#include <Preferences.h>

namespace {
  // Niveau de luminosité matériel courant du HT16K33 (0..15).
  uint8_t g_level = 4;

  /// Convertit un caractère ASCII (insensible à la casse) en masque binaire
  /// 16 bits pour un digit 14 segments (brochage standard Quad Alphanumeric :
  /// bits 0..5 = contour A..F, bits 6..7 = barre centrale G1/G2, bits 8..13 =
  /// diagonales et barres verticales H..N ; bit 14 = point décimal, inutilisé).
  uint16_t charTo14Seg(char c) {
    switch (toupper((unsigned char)c)) {
      case '0': return 0x0C3F; case '1': return 0x0006; case '2': return 0x00DB;
      case '3': return 0x008F; case '4': return 0x00E6; case '5': return 0x2069;
      case '6': return 0x00FD; case '7': return 0x0007; case '8': return 0x00FF;
      case '9': return 0x00EF; case 'A': return 0x00F7; case 'B': return 0x128F;
      case 'C': return 0x0039; case 'D': return 0x120F; case 'E': return 0x0079;
      case 'F': return 0x0071; case 'G': return 0x00BD; case 'H': return 0x00F6;
      case 'I': return 0x1209; case 'J': return 0x001E; case 'K': return 0x2470;
      case 'L': return 0x0038; case 'M': return 0x0536; case 'N': return 0x2136;
      case 'O': return 0x003F; case 'P': return 0x00F3; case 'Q': return 0x203F;
      case 'R': return 0x20F3; case 'S': return 0x00ED; case 'T': return 0x1201;
      case 'U': return 0x003E; case 'V': return 0x0C30; case 'W': return 0x2836;
      case 'X': return 0x2D00; case 'Y': return 0x1500; case 'Z': return 0x0C09;
      case '-': return 0x00C0; case '+': return 0x12C0; case '/': return 0x0C00;
      case '%': return 0x0CED; case ' ': default: return 0x0000;
    }
  }

  /// Écrit directement 4 caractères dans la RAM d'affichage du HT16K33 via I2C.
  /// Les positions au-delà de la fin de `text4` sont complétées par des espaces.
  void writeRaw(const char* text4) {
    Wire.beginTransmission(DISPLAY_I2C_ADDR);
    Wire.write(0x00); // Adresse RAM de départ (COM0 / digit 0)
    for (int i = 0; i < 4; i++) {
      char c = (i < (int)strlen(text4)) ? text4[i] : ' ';
      uint16_t seg = charTo14Seg(c);
      // Chaque digit 14 segments occupe 2 octets consécutifs (LSB puis MSB).
      Wire.write(seg & 0xFF);
      Wire.write((seg >> 8) & 0xFF);
    }
    Wire.endTransmission();
  }

  // --- État interne du moteur de défilement horizontal non bloquant ---
  const size_t SCROLL_BUF_SIZE = 64;
  char scrollBuf[SCROLL_BUF_SIZE];
  size_t scrollLen = 0;
  size_t scrollPos = 0;
  uint32_t scrollIntervalMs = 0;
  uint32_t lastScrollStep = 0;
  bool scrolling = false;

  /// Extrait la fenêtre de 4 caractères à partir de `scrollPos` (complétée par
  /// des espaces en fin de chaîne) et l'envoie vers l'afficheur.
  void renderScrollFrame() {
    char frame[5];
    for (int i = 0; i < 4; i++) {
      size_t srcIdx = scrollPos + i;
      frame[i] = (srcIdx < scrollLen) ? scrollBuf[srcIdx] : ' ';
    }
    frame[4] = '\0';
    writeRaw(frame);
  }
}

namespace DisplayDriver {
  /// Initialise le bus I2C à 50 kHz (vitesse prudente pour la robustesse du
  /// câblage en 3.3 V), exécute la séquence de démarrage HT16K33 et restaure
  /// la luminosité enregistrée en NVS ("trainboard"/"dbright").
  void begin() {
    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    Wire.setClock(50000);
    // 0x21 : active l'oscillateur interne ; 20 ms d'attente pour stabilisation.
    Wire.beginTransmission(DISPLAY_I2C_ADDR); Wire.write(0x21); Wire.endTransmission(); delay(20);
    // 0xA0 : broche ROW/INT configurée en sortie driver de ligne (pas d'IRQ).
    Wire.beginTransmission(DISPLAY_I2C_ADDR); Wire.write(0xA0); Wire.endTransmission();
    Preferences prefs;
    prefs.begin("trainboard", true);
    uint8_t lvl = prefs.getUChar("dbright", 4); // niveau matériel 0..15 sauvegardé
    prefs.end();
    setBrightness(lvl);
    // 0x81 : active l'affichage (display ON, clignotement matériel désactivé).
    Wire.beginTransmission(DISPLAY_I2C_ADDR); Wire.write(0x81); Wire.endTransmission();
  }

  /// Envoie la commande de gradation PWM HT16K33 (`0xE0 | level`, 0..15).
  void setBrightness(uint8_t level0to15) {
    if (level0to15 > 15) level0to15 = 15;
    g_level = level0to15;
    Wire.beginTransmission(DISPLAY_I2C_ADDR);
    Wire.write(0xE0 | level0to15);
    Wire.endTransmission();
  }

  /// Retourne le niveau matériel courant (0..15).
  uint8_t getBrightness() {
    return g_level;
  }

  /// Persiste `g_level` dans la NVS ("trainboard"/"dbright").
  void saveBrightness() {
    Preferences prefs;
    prefs.begin("trainboard", false);
    prefs.putUChar("dbright", g_level);
    prefs.end();
  }

  /// Convertit un pourcentage (0..100 %) vers l'échelle matérielle (0..15).
  void setBrightnessPercent(uint8_t percent) {
    if (percent > 100) percent = 100;
    uint8_t level = (uint16_t)percent * 15 / 100;
    setBrightness(level);
  }

  /// Affiche un texte statique sur 4 digits et arrête le défilement en cours.
  void showText(const char* text4) {
    scrolling = false;
    writeRaw(text4);
  }

  /// Copie `fullText` dans le tampon de défilement et affiche la première trame.
  void showScrolling(const char* fullText, uint32_t stepIntervalMs) {
    size_t len = strlen(fullText);
    if (len >= SCROLL_BUF_SIZE) len = SCROLL_BUF_SIZE - 1;
    memcpy(scrollBuf, fullText, len);
    scrollBuf[len] = '\0';
    scrollLen = len;
    scrollPos = 0;
    scrollIntervalMs = stepIntervalMs;
    lastScrollStep = millis();
    scrolling = true;
    renderScrollFrame();
  }

  /// Fait avancer le défilement d'un caractère lorsque l'intervalle est écoulé.
  /// Remarque : `scrollPos > scrollLen` (et non `>=`) laisse passer une trame
  /// entièrement vide en fin de texte avant de reboucler au début pour la lisibilité.
  void update() {
    if (!scrolling) return;
    uint32_t now = millis();
    if (now - lastScrollStep < scrollIntervalMs) return;
    lastScrollStep = now;
    scrollPos++;
    if (scrollPos > scrollLen) scrollPos = 0;
    renderScrollFrame();
  }
}

