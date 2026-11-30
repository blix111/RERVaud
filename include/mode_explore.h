#pragma once
#include "button_input.h"
#include "colors.h"

namespace ModeExplore {
  struct WebState {
    bool isCarousel;
    uint8_t activeLigneIdx;
    int8_t selectedGareIdx; // -1 si pas en mode gare
    uint8_t carouselSec;
    bool serpentinEnabled;
    bool serpentinLoop;
    uint16_t serpentinMs;
  };

  void begin();
  void render();
  void refreshDisplay();
  uint8_t getCarouselIntervalSec();
  void setCarouselIntervalSec(uint8_t sec, bool saveNvs = true);
  bool isSerpentinEnabled();
  bool isSerpentinLoop();
  uint16_t getSerpentinSpeedMs();

  // Contrôle thread-safe depuis l'interface Web (appliqué sur Core 1)
  void getWebState(WebState& out);
  uint8_t getGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut);
  void requestSelectLigne(uint8_t ligneIdx);
  void requestStartCarousel();
  void requestSelectGare(int8_t gareIdx); // -1 = retour vue ligne entière
  // enabled/loop: -1 = inchangé, 0 = OFF, 1 = ON ; speedMs: <=0 = inchangé, sinon 15..300 ms/LED
  void requestSetSerpentin(int8_t enabled, int16_t speedMs, bool replay = false, int8_t loop = -1);

  // Encodeur : rotation = navigue parmi les lignes + mode CARROUSEL ("AUTO") ou les gares ;
  // clic court = entrer dans les gares (ou régler l'intervalle du carrousel en mode AUTO) ;
  // maintien Nav2 + rotation = ouvre les réglages du Mode Ligne (vitesse -> boucle -> durée carrousel) ;
  // dans les réglages : rotation = ajuste, clic court Nav2 ou Encodeur = OK / réglage suivant.
  bool isInSettingsMenu();
  void handleSettingsOk();
  void handleEncoderDelta(int delta);
  void handleSerpentinDelta(int delta);
  void handleEncoderButton(ButtonEventType type);
}
