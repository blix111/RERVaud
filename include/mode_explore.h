#pragma once
#include "button_input.h"
#include "colors.h"

namespace ModeExplore {
  struct WebState {
    bool isCarousel;
    uint8_t activeLigneIdx;
    int8_t selectedGareIdx; // -1 si pas en mode gare
    uint8_t carouselSec;
  };

  void begin();
  void render();
  void refreshDisplay();
  uint8_t getCarouselIntervalSec();
  void setCarouselIntervalSec(uint8_t sec, bool saveNvs = true);

  // Contrôle thread-safe depuis l'interface Web (appliqué sur Core 1)
  void getWebState(WebState& out);
  uint8_t getGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut);
  void requestSelectLigne(uint8_t ligneIdx);
  void requestStartCarousel();
  void requestSelectGare(int8_t gareIdx); // -1 = retour vue ligne entière

  // Encodeur : rotation = navigue parmi les lignes + mode CARROUSEL ("AUTO") ou les gares ;
  // clic court = entrer dans les gares (ou régler l'intervalle du carrousel en mode AUTO) ;
  // clic long = retour au niveau supérieur.
  void handleEncoderDelta(int delta);
  void handleEncoderButton(ButtonEventType type);
}
