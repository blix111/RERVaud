#pragma once
#include <Arduino.h>

namespace ModeLive {
  struct LiveTrainInfo {
    uint8_t ligne;
    uint8_t gareAmont;
    uint8_t gareAval;
    int16_t delayMin;
    bool cancelled;
    char destination[24];
  };

  void begin(bool trainMode = true);
  void render();
  void handleEncoderDelta(int delta);
  void handleFilterDelta(int delta);
  void handleEncoderButton();

  // Contrôle thread-safe depuis l'interface Web (synchronisé avec g_liveFilterIdx)
  uint8_t getActiveTrains(LiveTrainInfo out[], uint8_t maxOut,
                          int8_t* outSelectedIdx, uint8_t* outFilterIdx);
  void requestSelectTrain(int8_t idx);     // -1 = vue globale (heure)
  void requestSetFilterIdx(uint8_t idx);   // 0=TOUS, 1=ALLR, 2=ALRE, 3=ALLS, 4..17=R1..S52
  void requestSync();                      // équivalent clic court encodeur (SYNC)
}
