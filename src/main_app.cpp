// =============================================================================
// main_app.cpp — Point d'entrée du firmware TrainBoard (RER Vaud)
// =============================================================================
// Rôle :
//   Initialise le matériel et les sous-systèmes partagés dans `setup()`, détecte
//   l'entrée forcée en mode calibration (`BNav2` maintenu au boot), puis lance
//   les tâches FreeRTOS réparties sur les deux cœurs de l'ESP32-S3 :
//
//   Core 0 (Réseau & Web) :
//     - `taskCore0Network` (pile 16 Ko, prio 1) : Wi-Fi, SNTP, polling HTTP
//       de l'API `search.ch`, fusion et purge des courses temps réel.
//     - `taskCore0Web`     (pile 10 Ko, prio 1) : serveur HTTP/Studio, API
//       locale et portail captif Wi-Fi (cadencé toutes les 5 ms).
//
//   Core 1 (Interface physique temps réel & USB Studio) :
//     - `taskCore1Ui`      (pile  8 Ko, prio 1) : passerelle USB WebSerial
//       (`CalibTool::pollBackground()`), boutons/encodeur à 200 Hz,
//       machine à états des modes, rendu LEDs RMT et afficheur I2C à 50 Hz.
//     - `loop()` Arduino   : veille passive (toute la logique I/O réside dans
//       `taskCore1Ui` pour éviter toute contention sur RMT et I2C).
// =============================================================================

#include <Arduino.h>
#include "config.h"
#include "shared_state.h"
#include "button_input.h"
#include "mode_manager.h"
#include "led_driver.h"
#include "display_driver.h"
#include "calib_tool.h"
#include "mode_explore.h"
#include "wifi_manager.h"

// Déclarations anticipées des deux tâches principales définies dans leurs modules respectifs.
void taskCore0Network(void* param);
void taskCore1Ui(void* param);

/// Tâche FreeRTOS dédiée au serveur Web et au portail captif (Core 0).
/// Isolée de `taskCore0Network` afin que les requêtes HTTP sortantes vers
/// `search.ch` ne figent pas la réactivité de l'interface Web locale.
void taskCore0Web(void* param) {
  (void)param;
  for (;;) {
    WifiManager::handleWeb();
    vTaskDelay(pdMS_TO_TICKS(5)); // Cède le CPU 5 ms (~200 Hz max pour le serveur HTTP)
  }
}

/// Séquence d'initialisation unique au démarrage de l'ESP32-S3.
void setup() {
  Serial.begin(115200);
  // IMPORTANT : ne JAMAIS passer 0 sur ESP32-S3 ! Dans Arduino-ESP32 3.1.1,
  // `HWCDC::write()` fait `uint32_t tries = tx_timeout_ms; tries--;` ce qui
  // provoque un underflow à 0xFFFFFFFF (blocage ~49 jours) dès que le tampon
  // USB TX de 256 octets est plein sans moniteur série ouvert côté PC.
  Serial.setTxTimeoutMs(10);
  // Laisse le temps à l'hôte USB d'énumérer le port série natif CDC au boot.
  delay(1500);

  // Vérification matérielle au démarrage : si le bouton NAV2 est maintenu enfoncé,
  // on bascule directement en mode calibration autonome sans lancer Wi-Fi ni UI.
  pinMode(PIN_BTN_NAV2, INPUT_PULLUP);
  if (digitalRead(PIN_BTN_NAV2) == LOW) {
    // BNav2 maintenu au boot : mode CAL dédié, contourne les tâches FreeRTOS
    CalibTool::run(); // bloquant, ne retourne jamais
  }

  // Ordre d'initialisation important :
  // 1. `SharedState::begin()` crée `g_dataMutex` et charge NVS (`tb_cfg` + `tb_colors`).
  // 2. Les pilotes matériels (LEDs RMT, afficheur I2C, encodeur/boutons) s'initialisent.
  // 3. `ModeManager` démarre en mode LIVE et `CalibTool` active l'écouteur USB de fond.
  SharedState::begin();
  ModeExplore::initPrefs();
  LedDriver::begin();
  DisplayDriver::begin();
  ButtonInput::begin();
  ModeManager::begin();
  CalibTool::beginBackground();

  // Lancement des tâches FreeRTOS épinglées (pinned) sur leurs cœurs dédiés.
  // La pile réseau (16 Ko) absorbe le contexte HTTPClient/JSON ; la pile Web (10 Ko)
  // garantit une marge confortable pour le rendu JSON et la pile TCP/lwIP.
  xTaskCreatePinnedToCore(taskCore0Network, "core0_network", 16384, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(taskCore0Web,     "core0_web",     10240, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(taskCore1Ui,      "core1_ui",       8192, nullptr, 1, nullptr, 1);
}

/// Boucle principale Arduino (exécutée par `loopTask` sur Core 1).
/// `CalibTool::pollBackground()` est désormais exécuté dans `taskCore1Ui` afin
/// qu'une seule tâche manipule les bus matériels RMT (LEDs) et I2C (afficheur).
void loop() {
  vTaskDelay(pdMS_TO_TICKS(100));
}

