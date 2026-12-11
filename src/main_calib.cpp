// =============================================================================
// main_calib.cpp — Point d'entrée autonome de l'outil de calibration (`env:calib`)
// =============================================================================
// Rôle :
//   Démarre directement `CalibTool` (navigation LED par LED à l'encodeur,
//   protocole WebSerial USB 115200 bauds et serveur HTTP local) sans compiler
//   les tâches réseau ni les modes d'affichage de l'application principale.
// =============================================================================

#include <Arduino.h>
#include "calib_tool.h"

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(10);
  delay(1500);
  CalibTool::begin();
}

void loop() {
  CalibTool::loop();
}
