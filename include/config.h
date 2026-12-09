#pragma once

// =============================================================================
// config.h — Configuration matérielle et brochage (pinout) du TrainBoard
// =============================================================================
// Cible matérielle : ESP32-S3-WROOM-1-N4 (double cœur Xtensa LX7, USB natif)
//
// Ce fichier centralise toutes les affectations de broches GPIO, les limites
// des chaînes LED et l'adresse I2C de l'afficheur. Il ne contient aucune
// logique exécutable et peut être inclus depuis n'importe quel cœur FreeRTOS.
// =============================================================================

// --- Bus LED adressables (WS2812B SMD pour les voies / LEDs THT 5 mm pour les gares) ---
// Les 4 sorties GPIO en 3.3 V traversent un translateur de niveau 74AHCT125
// afin de fournir un signal 5 V propre aux chaînes WS2812B pilotées via RMT.
// Les commentaires indiquent le code couleur des buffers sur le schéma/PCB.
#define PIN_BUS_0 4   // BufferVert   — Canal RMT 0
#define PIN_BUS_1 5   // BufferBlanc  — Canal RMT 1
#define PIN_BUS_2 6   // BufferBleu   — Canal RMT 2
#define PIN_BUS_3 7   // BufferViolet — Canal RMT 3

// Capacité maximale par bus (250 LEDs pour couvrir la plus longue chaîne du PCB).
// Dimensionne les tampons mémoire `frameBuf` et `rmtBuf` dans `led_driver.cpp`.
#define NUM_LEDS_BUS_0 250
#define NUM_LEDS_BUS_1 250
#define NUM_LEDS_BUS_2 250
#define NUM_LEDS_BUS_3 250
#define MAX_LEDS_PER_BUS 250

#define NUM_BUSES 4
// Luminosité globale LED (en %, bornée strictement de 1 à 10 % : niveau 1 = 1 %, niveau 10 = 10 %).
// Protège le confort visuel et garantit une consommation compatible USB 5 V dans tous les modes.
#define LED_BRIGHTNESS_MIN 1
#define LED_BRIGHTNESS_MAX 10
#define LED_BRIGHTNESS     5

// --- Interface utilisateur (boutons & encodeur en INPUT_PULLUP, actifs à LOW) ---
// L'encodeur rotatif est lu en quadrature par interruptions matérielles (A/B) ;
// les poussoirs sont échantillonnés à 200 Hz sur Core 1 dans `button_input.cpp`.
#define PIN_ENCODER_A   10  // Signal quadrature A de l'encodeur rotatif
#define PIN_ENCODER_B   11  // Signal quadrature B de l'encodeur rotatif
#define PIN_ENCODER_BTN 12  // Bouton poussoir intégré à l'axe de l'encodeur
#define PIN_BTN_NAV2    8   // Bouton de navigation secondaire (maintenu au boot -> mode CAL)

// --- Afficheur alphanumérique 4 digits × 14 segments I2C (HT16K33 en 3.3 V) ---
#define PIN_I2C_SDA      14   // Ligne de données I2C (SDA)
#define PIN_I2C_SCL      13   // Ligne d'horloge I2C (SCL)
#define DISPLAY_I2C_ADDR 0x70 // Adresse I2C 7 bits par défaut du contrôleur HT16K33