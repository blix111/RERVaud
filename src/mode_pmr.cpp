#include "mode_pmr.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include <atomic>

namespace {
  int8_t selectedGareIdx = -1; // -1 = vue globale "PMR "
  uint32_t lastSelectedTime = 0;
  uint32_t lastBlinkTime = 0;
  bool blinkState = false;
  std::atomic<int8_t> g_webReqGare{-2};

  void paintPmr(bool blinkOn) {
    LedDriver::clearAll();

    // Rails éteints : seules les gares sont allumées dans leur couleur LHand
    // Vert = Conforme entièrement, Orange = Partiellement conforme,
    // Rouge = Non conforme, Bleu = Statut inconnu
    for (uint8_t g = 0; g < NB_GARES; g++) {
      const Gare& ga = GARES[g];
      if (!ga.pivotAPI) continue;

      if (selectedGareIdx >= 0 && (uint8_t)selectedGareIdx == g) {
        // Gare sélectionnée : clignote en blanc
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
  void begin() {
    selectedGareIdx = -1;
    g_webReqGare.store(-2);
    lastSelectedTime = 0;
    lastBlinkTime = millis();
    blinkState = true;
    DisplayDriver::showScrolling("ACCESIBILITE", 220);
    paintPmr(true);
  }

  void render() {
    uint32_t now = millis();

    int8_t req = g_webReqGare.exchange(-2);
    if (req != -2) {
      if (req < 0) {
        selectedGareIdx = -1;
        DisplayDriver::showScrolling("ACCESIBILITE", 220);
        paintPmr(true);
      } else if (req < (int8_t)NB_GARES && GARES[req].pivotAPI) {
        selectedGareIdx = req;
        lastSelectedTime = now + 16000;
        DisplayDriver::showText(GARES[selectedGareIdx].nomCourt);
        paintPmr(true);
      }
    }

    // Retour automatique au défilement "ACCESIBILITE" après 4s sans toucher l'encodeur
    if (selectedGareIdx >= 0 && (int32_t)(now - lastSelectedTime) > 4000) {
      selectedGareIdx = -1;
      DisplayDriver::showScrolling("ACCESIBILITE", 220);
      paintPmr(true);
    }

    if (now - lastBlinkTime >= 300) {
      lastBlinkTime = now;
      blinkState = !blinkState;
      if (selectedGareIdx >= 0) {
        paintPmr(blinkState);
      }
    }

    DisplayDriver::update();
  }

  void handleEncoderDelta(int delta) {
    if (NB_GARES == 0) return;
    int next = (selectedGareIdx < 0) ? 0 : (selectedGareIdx + delta);
    next = ((next % (int)NB_GARES) + (int)NB_GARES) % (int)NB_GARES;
    while (!GARES[next].pivotAPI) {
      next = (next + (delta >= 0 ? 1 : -1) + (int)NB_GARES) % (int)NB_GARES;
    }
    selectedGareIdx = (int8_t)next;
    lastSelectedTime = millis();
    DisplayDriver::showText(GARES[selectedGareIdx].nomCourt);
    paintPmr(true);
  }

  int8_t getSelectedGare() { return selectedGareIdx; }
  void requestSelectGare(int8_t gareIdx) { g_webReqGare.store(gareIdx); }
}
