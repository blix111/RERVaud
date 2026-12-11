#pragma once
#include <Arduino.h>

// =============================================================================
// calib_tool.h — Outil de calibration matériel et passerelle Studio WebSerial
// =============================================================================
// Rôle :
//   Implémente l'interpréteur de commandes série (USB CDC / WebSerial) utilisé
//   par le TrainBoard Studio pour :
//     - allumer/tester individuellement les LEDs par `(bus, index)` ;
//     - relever la cartographie des gares et tronçons (`GARES[]`/`TRONCONS[]`) ;
//     - modifier à chaud les couleurs, les réglages NVS et la luminosité.
//
// Deux modes de fonctionnement :
//   1. Mode exclusif (`run()`) : lancé depuis `setup()` si `PIN_BTN_NAV2` est
//      maintenu au démarrage. Contourne entièrement les tâches FreeRTOS/Wi-Fi.
//   2. Mode arrière-plan (`beginBackground()` + `pollBackground()`) : tourne
//      dans `taskCore1Ui` (Core 1) en parallèle de l'application normale pour se
//      connecter au Studio USB à tout moment sans redémarrer la carte.
// =============================================================================

namespace CalibTool {
  /// Initialise le mode calibration exclusif (matériel LED/afficheur et protocole série).
  void begin();

  /// Traite une itération de la boucle interactive de calibration (mode exclusif).
  void loop();

  /// Wrapper bloquant utilisé au démarrage lorsque `BNav2` est enfoncé :
  /// exécute `begin()` puis boucle indéfiniment sur `loop()` sans jamais retourner.
  void run();

  // --- Service non bloquant en arrière-plan (application normale active) ---

  /// Prépare l'écouteur série WebSerial en arrière-plan (appelé dans `setup()`).
  void beginBackground();

  /// Lit et exécute les commandes USB WebSerial éventuellement reçues, sans bloquer
  /// (appelé périodiquement dans `taskCore1Ui` sur Core 1).
  void pollBackground();
}

