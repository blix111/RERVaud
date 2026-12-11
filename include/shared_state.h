#pragma once
#include <Arduino.h>
#include <atomic>
#include <time.h>
#include "colors.h"

// =============================================================================
// shared_state.h — État global partagé et synchronisation inter-cœurs FreeRTOS
// =============================================================================
// Rôle :
//   Centralise les données temps réel issues de l'API horaires `search.ch`,
//   les paramètres configurables à chaud (`AppSettings`) et les variables
//   d'échange entre les tâches réseau (Core 0) et l'interface physique (Core 1).
//
// Architecture de synchronisation FreeRTOS :
//   1. `g_sharedData` (structure volumineuse ~quelques Ko) : protégée par le
//      mutex FreeRTOS `g_dataMutex`. Core 0 (`taskCore0Network`) y écrit les
//      courses fusionnées ; Core 1 (`ModeLive`) et Core 0 (`taskCore0Web`)
//      la lisent en prenant temporairement `g_dataMutex`.
//   2. Commandes/états scalaires (`g_currentMode`, `g_requestedMode`,
//      `g_pendingLedBright`, `g_pendingDispBright`, etc.) : `std::atomic`
//      sans verrou (lock-free), échangés via `.load()`, `.store()` ou `.exchange()`.
//   3. `g_settings` : paramètres utilisateur chargés au boot et modifiables
//      depuis le portail Web ou le Studio USB.
//
// Clés NVS :
//   - Namespace "tb_cfg", clé "cfg" : bloc binaire `AppSettings`.
//   - Délègue aussi `Colors::begin()` -> namespace "tb_colors" ("specs", "alt_ms").
// =============================================================================

#define NB_GARES_PIVOT 29   // Nombre d'entrées indexées par GARES[] (28 gares + HORS)
#define MAX_TRIP_STOPS 16   // Nombre max d'arrêts PCB suivis par course (RE33 en compte 13)
#define MAX_LIVE_TRIPS 96   // Nombre max de courses temps réel simultanées sur tout le réseau
#define MAX_FETCH_TRIPS 24  // Nombre max de courses parsées par requête stationboard `search.ch`

/// Un arrêt d'une course temps réel correspondant à une gare du PCB (`GARES[]`).
struct TripStop {
  uint8_t gareIdx;     ///< Index dans `GARES[]` (0..28)
  int16_t delayMin;    ///< Retard réel en minutes à cet arrêt (0 = à l'heure, >0 = en retard)
  bool    hasRealtime; ///< true si l'API a fourni une donnée de retard temps réel (`dep_delay`/`arr_delay`)
  bool    cancelled;   ///< true si cet arrêt précis est signalé supprimé (`"X"`)
  uint32_t arrival;    ///< Timestamp Unix réel d'arrivée (0 si gare d'origine)
  uint32_t departure;  ///< Timestamp Unix réel de départ (0 si terminus)
};

/// Représentation fusionnée d'une course ferroviaire active sur le réseau RER Vaud.
/// Construite et mise à jour par `taskCore0Network` au fil des réponses `search.ch`.
struct LiveTrip {
  uint8_t ligne;          ///< Identifiant de ligne (cast de `LigneId`)
  bool cancelled;         ///< true si la course est signalée supprimée
  uint8_t nbStops;        ///< Nombre d'arrêts valides dans `stops[]` (<= MAX_TRIP_STOPS)
  char tripName[12];      ///< Identifiant unique de course (ex. "18412", "R1")
  char destination[24];   ///< Libellé de la destination finale (ex. "Annemasse", "St-Maurice")
  uint32_t firstTime;     ///< Premier horaire connu de la course (epoch Unix)
  uint32_t lastTime;      ///< Dernier horaire connu (utilisé pour la purge automatique)
  TripStop stops[MAX_TRIP_STOPS]; ///< Liste chronologique des arrêts mappés sur le PCB
};

/// Données temps réel partagées entre Core 0 (producteur réseau) et Core 1 (consommateur UI).
/// Toujours accéder sous protection de `xSemaphoreTake(g_dataMutex, ...)`.
struct SharedData {
  LiveTrip trips[MAX_LIVE_TRIPS];     ///< Table des courses actives actuellement suivies
  uint8_t nbTrips;                    ///< Nombre de courses valides dans `trips[]`

  bool apiHealthy;                    ///< true si le dernier cycle API s'est déroulé sans erreur critique
  bool stationPolled[NB_GARES_PIVOT]; ///< true dès que la gare a été interrogée avec succès au moins une fois
  time_t lastGoodPollEpoch;           ///< Epoch Unix du dernier poll API réussi
  uint32_t totalPollsOk;              ///< Compteur cumulé de requêtes API réussies
  uint32_t totalPollsFail;            ///< Compteur cumulé de requêtes API en échec
};

/// Paramètres configurables en direct depuis l'interface Web / USB (persistés en NVS "tb_cfg"/"cfg").
struct AppSettings {
  uint16_t pollFastMs;       ///< Intervalle entre requêtes lors du balayage initial rapide (défaut : 60 ms)
  uint16_t pollNormalMs;     ///< Intervalle entre requêtes en régime établi (défaut : 1900 ms, cycle < 1 min)
  uint8_t  apiLimit;         ///< Nombre de départs demandés à `search.ch` par gare (16..24, défaut : 20)
  uint16_t stationWindowSec; ///< Fenêtre +/- secondes considérant un train "à quai" (défaut : 35 s)
  uint16_t scrollSpeedMs;    ///< Vitesse de défilement de l'afficheur 14 segments (défaut : 220 ms/pas)
};

// --- Instances globales partagées ---
extern SharedData g_sharedData;
extern AppSettings g_settings;
/// Mutex FreeRTOS protégeant exclusivement les lectures/écritures de `g_sharedData`.
extern SemaphoreHandle_t g_dataMutex;

// --- Canaux atomiques lock-free (communication Core 0 <-> Core 1) ---
extern std::atomic<uint8_t> g_currentMode;      ///< Mode UI actif (écrit par Core 1, lu par Core 0/Web)
extern std::atomic<uint8_t> g_liveFilterIdx;    ///< Filtre actif en mode LIVE (0=TOUS, 1=ALLR, 2=ALRE, 3=ALLS, 4..17=R1..S52)
extern std::atomic<int8_t>  g_forcePollGare;    ///< -1 = normal, >=0 = forcer poll immédiat de cette gare, 99 = tout re-poller
extern std::atomic<bool>    g_studioLedOverride;///< true = le Studio Web/USB contrôle directement les LEDs (suspend le rendu UI)
extern std::atomic<int8_t>  g_requestedMode;    ///< -1 = aucun, sinon (uint8_t)`Mode` demandé par le Web (consommé par Core 1)
extern std::atomic<int16_t> g_pendingLedBright; ///< -1 = aucun, 1..10 = luminosité LED (%) à appliquer & sauver sur Core 1
extern std::atomic<int8_t>  g_pendingDispBright;///< -1 = aucun, 0..15 = luminosité afficheur à appliquer & sauver sur Core 1

namespace SharedState {
  /// Met à zéro `g_sharedData`, crée `g_dataMutex`, charge `g_settings` depuis
  /// NVS ("tb_cfg") puis initialise la palette de couleurs (`Colors::begin()`).
  void begin();

  /// Enregistre la structure `g_settings` courante dans la NVS ("tb_cfg" / "cfg").
  void saveSettings();

  /// Restaure les réglages d'usine dans `g_settings` et les persiste en NVS.
  void resetSettings();
}
