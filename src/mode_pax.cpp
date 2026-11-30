/**
 * @file mode_pax.cpp
 * @brief Implémentation du mode Affluence voyageurs (PAX) sur la carte LED (Core 1).
 *
 * Principe visuel et fonctionnel :
 * - Toutes les LEDs de rails sont éteintes ; seules les gares physiques (`pivotAPI == true`)
 *   s'allument en blanc chaud avec une échelle de luminosité non linéaire (courbe gamma en 6 paliers
 *   de 10 % à 100 %) afin que l'œil distingue immédiatement les grands pôles (Lausanne, Renens,
 *   Fribourg, Morges, Neuchâtel) des petites haltes.
 * - L'utilisateur peut inspecter une gare précise à l'encodeur rotatif (timeout 6 s) ou depuis le
 *   portail Web (timeout prolongé à 20 s via décalage de `lastSelectedTime`). La gare sélectionnée
 *   clignote en blanc pur toutes les 300 ms pendant que son nom complet défile sur le 14 segments.
 */
#include "mode_pax.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include <atomic>

namespace {
  // --- État interne du mode PAX (exécuté exclusivement sur Core 1) ---
  int8_t selectedGareIdx = -1; // -1 = vue globale "PAX " (aucune gare focalisée)
  uint32_t lastSelectedTime = 0; // Horodatage millis() de la dernière sélection (base du timeout)
  uint32_t lastBlinkTime = 0;    // Horodatage du dernier basculement de clignotement
  bool blinkState = false;       // Phase courante du clignotement blanc (true = allumé, false = éteint)

  // Boîte aux lettres atomique Core 0 -> Core 1 : -2 = aucune demande, -1 = vue globale, >=0 = gare
  std::atomic<int8_t> g_webReqGare{-2};

  /**
   * @brief Peint l'ensemble des gares physiques selon leur palier d'affluence voyageurs.
   * @param blinkOn État instantané du clignotement blanc pour la gare sélectionnée.
   */
  void paintPax(bool blinkOn) {
    LedDriver::clearAll();

    // Rails éteints : seules les gares sont allumées avec une courbe gamma
    // accentuée pour un fort contraste visuel entre les paliers d'affluence.
    for (uint8_t g = 0; g < NB_GARES; g++) {
      const Gare& ga = GARES[g];
      if (!ga.pivotAPI) continue; // Ignore les gares virtuelles hors-PCB (ex. HORS / Berne)

      if (selectedGareIdx >= 0 && (uint8_t)selectedGareIdx == g) {
        // Gare sélectionnée : clignote en blanc pur pour se détacher nettement du blanc chaud
        if (blinkOn) {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 255, 255, 255);
        } else {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 0, 0, 0);
        }
      } else {
        // Courbe exponentielle (gamma) sur les 6 paliers officiels CFF :
        // 100% (>100k), 80% (>30k), 60% (>25k), 40% (>20k), 20% (>10k), 10% (<10k).
        // Une échelle linéaire paraîtrait écrasée par la réponse logarithmique de l'œil humain.
        uint8_t pct = affluencePercentForGare(ga);
        uint8_t r, gVal, bVal;
        switch (pct) {
          case 100: r = 255; gVal = 225; bVal = 150; break; // > 100k (Lausanne) : éclat maximal
          case 80:  r = 160; gVal = 138; bVal =  88; break; // > 30k  (Renens, Fribourg) : fort
          case 60:  r =  90; gVal =  76; bVal =  48; break; // > 25k  (Morges, Neuchâtel) : moyen+
          case 40:  r =  44; gVal =  37; bVal =  22; break; // > 20k  (Nyon, Vevey) : moyen
          case 20:  r =  18; gVal =  15; bVal =   9; break; // > 10k  (Yverdon, Montreux, Gland, Palézieux) : faible
          default:  r =   5; gVal =   4; bVal =   2; break; // < 10k  (petites gares) : lueur minimale
        }
        LedDriver::setPixel(ga.led.bus, ga.led.index, r, gVal, bVal);
      }
    }

    LedDriver::showAll();
  }
}

namespace ModePax {
  /**
   * @brief Initialise le mode PAX lors de son activation par ModeManager.
   */
  void begin() {
    selectedGareIdx = -1;
    g_webReqGare.store(-2); // Purge toute requête Web résiduelle
    lastSelectedTime = 0;
    lastBlinkTime = millis();
    blinkState = true;
    DisplayDriver::showScrolling("INFLUENCE", 220);
    paintPax(true);
  }

  /**
   * @brief Met à jour l'état du mode PAX à chaque cycle de la tâche d'affichage (Core 1).
   *
   * Consomme l'éventuelle sélection provenant du Web, applique le retour automatique
   * à la vue globale après inactivité, cadence le clignotement (300 ms) et fait avancer
   * le texte défilant de l'afficheur 14 segments.
   */
  void render() {
    uint32_t now = millis();

    // Consommation atomique d'une éventuelle commande provenant du serveur Web (Core 0)
    int8_t req = g_webReqGare.exchange(-2);
    if (req != -2) {
      if (req < 0) {
        // Retour explicite à la vue globale
        selectedGareIdx = -1;
        DisplayDriver::showScrolling("INFLUENCE", 220);
        paintPax(true);
      } else if (req < (int8_t)NB_GARES && GARES[req].pivotAPI) {
        selectedGareIdx = req;
        // Décalage de +14 s ajouté au timeout de 6 s => ~20 s de maintien depuis le Web
        lastSelectedTime = now + 14000;
        DisplayDriver::showScrolling(GARES[selectedGareIdx].nomAPI, 220);
        paintPax(true);
      }
    }

    // Retour automatique au défilement "INFLUENCE" après 6s sans toucher l'encodeur
    // (différence signée int32_t pour gérer correctement le décalage futur Web et le rollover millis)
    if (selectedGareIdx >= 0 && (int32_t)(now - lastSelectedTime) > 6000) {
      selectedGareIdx = -1;
      DisplayDriver::showScrolling("INFLUENCE", 220);
      paintPax(true);
    }

    // Cadencement du clignotement blanc de la gare focalisée (période 600 ms : 300 ms ON / 300 ms OFF)
    if (now - lastBlinkTime >= 300) {
      lastBlinkTime = now;
      blinkState = !blinkState;
      if (selectedGareIdx >= 0) {
        paintPax(blinkState);
      }
    }

    DisplayDriver::update();
  }

  /**
   * @brief Fait défiler circulairement la sélection sur les gares physiques lors d'une rotation encodeur.
   * @param delta Nombre de crans (+1 horaire, -1 anti-horaire).
   */
  void handleEncoderDelta(int delta) {
    if (NB_GARES == 0) return;
    int next = (selectedGareIdx < 0) ? 0 : (selectedGareIdx + delta);
    next = ((next % (int)NB_GARES) + (int)NB_GARES) % (int)NB_GARES;
    // Saute les entrées non-physiques (pivotAPI == false) comme la gare virtuelle HORS
    while (!GARES[next].pivotAPI) {
      next = (next + (delta >= 0 ? 1 : -1) + (int)NB_GARES) % (int)NB_GARES;
    }
    selectedGareIdx = (int8_t)next;
    lastSelectedTime = millis();
    DisplayDriver::showScrolling(GARES[selectedGareIdx].nomAPI, 220);
    paintPax(true);
  }

  /** @brief Retourne l'indice `GARES[]` de la gare actuellement sélectionnée (`-1` = vue globale). */
  int8_t getSelectedGare() { return selectedGareIdx; }

  /** @brief Poste de manière thread-safe une demande de sélection de gare depuis le portail Web. */
  void requestSelectGare(int8_t gareIdx) { g_webReqGare.store(gareIdx); }
}
