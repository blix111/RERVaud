#pragma once
#include <Arduino.h>
#include <atomic>
#include <time.h>
#include "colors.h"

#define NB_GARES_PIVOT 29   // indexé par index GARES[] (28 gares + HORS)
#define MAX_TRIP_STOPS 16   // nb max d'arrêts PCB suivis par course (RE33 en compte 13)
#define MAX_LIVE_TRIPS 96   // nb max de courses temps réel simultanées sur tout le réseau
#define MAX_FETCH_TRIPS 24  // nb max de courses parsées par requête stationboard

enum class PaxLevel : uint8_t { PAX_UNKNOWN, PAX_LOW, PAX_MEDIUM, PAX_HIGH };

struct TripStop {
  uint8_t gareIdx;     // index dans GARES[] (0..28)
  int16_t delayMin;    // retard réel (minutes) à cet arrêt
  uint32_t arrival;    // epoch réel d'arrivée (0 si gare d'origine)
  uint32_t departure;  // epoch réel de départ (0 si terminus)
};

struct LiveTrip {
  uint8_t ligne;          // (LigneId)
  bool cancelled;
  uint8_t nbStops;
  char tripName[12];      // identifiant unique de course (ex. "RE 18412", "R 12345")
  char destination[24];   // destination (ex. "Annemasse", "St-Maurice")
  uint32_t firstTime;     // premier horaire connu de la course
  uint32_t lastTime;      // dernier horaire connu (pour purge automatique)
  TripStop stops[MAX_TRIP_STOPS];
};

struct SharedData {
  LiveTrip trips[MAX_LIVE_TRIPS];
  uint8_t nbTrips;

  PaxLevel paxByGare[64];

  bool apiHealthy;
  time_t lastGoodPollEpoch;
  uint32_t totalPollsOk;
  uint32_t totalPollsFail;
};

// Paramètres configurables en direct depuis l'interface Web / USB (persistés en NVS)
struct AppSettings {
  uint16_t pollFastMs;          // intervalle premier balayage (défaut: 20 ms)
  uint16_t pollNormalMs;        // intervalle régime établi (défaut: 100 ms)
  uint8_t  apiLimit;            // nb départs demandés à transport.opendata.ch (défaut: 20)
  uint16_t stationWindowSec;    // fenêtre +/- secondes "train à quai" (défaut: 35 s)
  uint16_t gareLookaheadSec;    // fenêtre max prochain train affiché sur une gare en LIVE (défaut: 1800 s)
  uint8_t  gareNoTrainMode;     // 0 = éteinte si aucun train dans la fenêtre, 1 = vert doux
  uint16_t blinkBaseHalfMs;     // demi-période clignotement à 0 min (défaut: 660 ms)
  uint16_t blinkStepPerMinMs;   // accélération par minute de retard (défaut: 108 ms)
  uint16_t scrollSpeedMs;       // vitesse défilement 14 segments (défaut: 220 ms)
  uint16_t travelScalePct;      // facteur d'échelle temps de trajet trains (défaut: 100 %)
};

extern SharedData g_sharedData;
extern AppSettings g_settings;
extern SemaphoreHandle_t g_dataMutex;
extern std::atomic<uint8_t> g_currentMode;
extern std::atomic<uint8_t> g_liveFilterIdx; // filtre actif en mode LIVE (0=TOUS, 1=ALLR, 2=ALRE, 3=ALLS, 4..17=R1..S52)
extern std::atomic<int8_t> g_forcePollGare; // -1 = normal, >=0 = forcer poll immédiat de cette gare, 99 = tout re-poller
extern std::atomic<bool> g_studioLedOverride; // true = le Studio Web/USB contrôle directement les LEDs
extern std::atomic<int8_t> g_requestedMode;     // -1 = aucun, sinon (uint8_t)Mode demandé depuis le Web
extern std::atomic<int16_t> g_pendingLedBright; // -1 = aucun, 0..100 = appliquer & sauvegarder sur Core 1
extern std::atomic<int8_t> g_pendingDispBright; // -1 = aucun, 0..15 = appliquer & sauvegarder sur Core 1

namespace SharedState {
  void begin();
  void saveSettings();
  void resetSettings();
}
