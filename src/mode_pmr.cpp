/**
 * @file mode_pmr.cpp
 * @brief Implémentation du mode Accessibilité PMR / LHand sur la carte LED (Core 1).
 *
 * Principe visuel et fonctionnel :
 * - Tous les tronçons ferroviaires sont éteints afin de mettre en relief l'état de conformité
 *   LHand (Loi sur l'égalité pour les handicapés) de chaque gare physique du PCB :
 *   vert = entièrement conforme, orange = partiellement conforme, rouge = non conforme,
 *   bleu = statut inconnu (couleurs fournies par `colorForLHand()`).
 * - L'utilisateur peut cibler une gare à l'encodeur (timeout 4 s) ou depuis le portail Web
 *   (timeout étendu à ~20 s) : la gare choisie clignote en blanc toutes les 300 ms et son code
 *   court à 4 caractères (`nomCourt`) s'affiche instantanément sur l'afficheur 14 segments.
 */
#include "mode_pmr.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include "shared_state.h"
#include <atomic>

namespace {
  // --- État interne du mode PMR (exécuté exclusivement sur Core 1) ---
  int8_t selectedGareIdx = -1;   // -1 = vue globale "PMR " (aucune gare focalisée)
  uint32_t lastSelectedTime = 0; // Horodatage millis() de la dernière sélection (base du timeout)
  uint32_t lastBlinkTime = 0;    // Horodatage du dernier basculement de clignotement
  bool blinkState = false;       // Phase courante du clignotement blanc (true = allumé, false = éteint)

  // Boîte aux lettres atomique Core 0 -> Core 1 : -2 = aucune demande, -1 = vue globale, >=0 = gare
  std::atomic<int8_t> g_webReqGare{-2};

  /**
   * @brief Peint toutes les gares physiques dans leur couleur réglementaire LHand.
   * @param blinkOn État instantané du clignotement blanc pour la gare sélectionnée.
   */
  void paintPmr(bool blinkOn) {
    LedDriver::clearAll();

    // Rails éteints : seules les gares sont allumées dans leur couleur LHand
    // Vert = Conforme entièrement, Orange = Partiellement conforme,
    // Rouge = Non conforme, Bleu = Statut inconnu
    for (uint8_t g = 0; g < NB_GARES; g++) {
      const Gare& ga = GARES[g];
      if (!ga.pivotAPI) continue; // Ignore les gares virtuelles sans LED physique (ex. HORS)

      if (selectedGareIdx >= 0 && (uint8_t)selectedGareIdx == g) {
        // Gare sélectionnée : clignote en blanc pur pour la localiser immédiatement sur le PCB
        if (blinkOn) {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 255, 255, 255);
        } else {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 0, 0, 0);
        }
      } else {
        LineColor c = colorForLHand(ga.lhand);
        LedDriver::setPixel(ga.led.bus, ga.led.index, c.r, c.g, c.b);
      }
    }

    LedDriver::showAll();
  }
}

namespace ModePmr {
  /**
   * @brief Initialise le mode PMR lors de son activation par ModeManager.
   */
  void begin() {
    selectedGareIdx = -1;
    // Conserve une éventuelle requête Web en attente lors d'un changement de mode
    lastSelectedTime = 0;
    lastBlinkTime = millis();
    blinkState = true;
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;
    DisplayDriver::showScrolling("ACCESSIBILITE", speed);
    paintPmr(true);
  }

  /**
   * @brief Met à jour l'état du mode PMR à chaque cycle de rendu sur Core 1.
   *
   * Traite les demandes atomiques du Web, gère le retour automatique au bandeau
   * `"ACCESSIBILITE"` après inactivité et pilote le clignotement 300 ms.
   */
  void render() {
    uint32_t now = millis();
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;

    // Consommation atomique d'une éventuelle commande issue du portail Web (Core 0)
    int8_t req = g_webReqGare.exchange(-2);
    if (req != -2) {
      if (req < 0) {
        // Retour immédiat à la vue globale
        selectedGareIdx = -1;
        DisplayDriver::showScrolling("ACCESSIBILITE", speed);
        paintPmr(true);
      } else if (req < (int8_t)NB_GARES && GARES[req].pivotAPI) {
        selectedGareIdx = req;
        // Décalage +16 s ajouté au timeout 4 s => maintien ~20 s pour une sélection Web
        lastSelectedTime = now + 16000;
        DisplayDriver::showText(GARES[selectedGareIdx].nomCourt);
        paintPmr(true);
      }
    }

    // Retour automatique au défilement "ACCESSIBILITE" après 4s sans toucher l'encodeur
    // (soustraction signée int32_t compatible avec le décalage futur Web et le rollover millis)
    if (selectedGareIdx >= 0 && (int32_t)(now - lastSelectedTime) > 4000) {
      selectedGareIdx = -1;
      DisplayDriver::showScrolling("ACCESSIBILITE", speed);
      paintPmr(true);
    }

    // Cadencement du clignotement blanc de la gare sélectionnée (300 ms ON / 300 ms OFF)
    if (now - lastBlinkTime >= 300) {
      lastBlinkTime = now;
      blinkState = !blinkState;
      if (selectedGareIdx >= 0) {
        paintPmr(blinkState);
      }
    }

    DisplayDriver::update();
  }

  /**
   * @brief Déplace circulairement la sélection parmi les gares physiques lors d'une rotation encodeur.
   * @param delta Nombre de crans (+1 horaire, -1 anti-horaire).
   */
  void handleEncoderDelta(int delta) {
    if (NB_GARES == 0) return;
    int next = (selectedGareIdx < 0) ? 0 : (selectedGareIdx + delta);
    next = ((next % (int)NB_GARES) + (int)NB_GARES) % (int)NB_GARES;
    // Ignore les gares virtuelles (pivotAPI == false)
    for (uint8_t tries = 0; tries < NB_GARES && !GARES[next].pivotAPI; tries++) {
      next = (next + (delta >= 0 ? 1 : -1) + (int)NB_GARES) % (int)NB_GARES;
    }
    if (!GARES[next].pivotAPI) return;
    selectedGareIdx = (int8_t)next;
    lastSelectedTime = millis();
    DisplayDriver::showText(GARES[selectedGareIdx].nomCourt);
    paintPmr(true);
  }

  /** @brief Retourne l'indice `GARES[]` de la gare actuellement sélectionnée (`-1` = vue globale). */
  int8_t getSelectedGare() { return selectedGareIdx; }

  /** @brief Poste de manière thread-safe une demande de sélection de gare depuis le portail Web. */
  void requestSelectGare(int8_t gareIdx) { g_webReqGare.store(gareIdx); }
}
