// =============================================================================
// shared_state.cpp — Instanciation de l'état partagé et persistance NVS
// =============================================================================
// Rôle :
//   Définit les instances uniques des structures partagées entre Core 0 et
//   Core 1 (`g_sharedData`, `g_settings`, `g_dataMutex` et tous les canaux
//   atomiques `std::atomic`), et gère le chargement/sauvegarde de `AppSettings`
//   dans la NVS (namespace `"tb_cfg"`, clé `"cfg"`).
// =============================================================================

#include "shared_state.h"
#include <Preferences.h>
#include <string.h>

// --- Définition des instances globales déclarées dans `shared_state.h` ---
SharedData g_sharedData;
AppSettings g_settings;
SemaphoreHandle_t g_dataMutex = nullptr;

// Canaux atomiques inter-cœurs initialisés à leur valeur neutre/sentinelle (-1 ou 0).
std::atomic<uint8_t> g_currentMode{0};
std::atomic<uint8_t> g_liveFilterIdx{0};
std::atomic<int8_t> g_forcePollGare{-1};
std::atomic<bool> g_studioLedOverride{false};
std::atomic<int8_t> g_requestedMode{-1};
std::atomic<int16_t> g_pendingLedBright{-1};
std::atomic<int8_t> g_pendingDispBright{-1};

namespace {
  /// Remplit `g_settings` avec les valeurs d'usine éprouvées pour l'API `search.ch`
  /// et l'affichage temps réel sur la carte RER Vaud.
  void setDefaultSettings() {
    g_settings.pollFastMs        = 20;   // Balayage initial rapide au démarrage
    g_settings.pollNormalMs      = 100;  // Cadence de croisière entre deux gares
    g_settings.apiLimit          = 20;   // 20 départs demandés par gare à `search.ch`
    g_settings.stationWindowSec  = 35;   // +/- 35 s autour d'un arrêt = train "à quai"
    g_settings.gareLookaheadSec  = 1800; // Horizon 30 min pour la ponctualité d'une gare
    g_settings.gareNoTrainMode   = 1;    // 1 = vert doux si aucun train dans les 30 min
    g_settings.blinkBaseHalfMs   = 660;  // Clignotement doux (~0.75 Hz) à 0 min de retard
    g_settings.blinkStepPerMinMs = 108;  // Accélération progressive par minute de retard
    g_settings.scrollSpeedMs     = 220;  // 220 ms par caractère sur le 14 segments
    g_settings.travelScalePct    = 100;  // Temps de trajet 100 % réel (sans accélération)
  }
}

namespace SharedState {
  /// Initialise l'état partagé avant le lancement des tâches FreeRTOS (appelé dans `setup()`).
  /// Crée `g_dataMutex`, restaure `g_settings` depuis la NVS si la taille du blob
  /// correspond exactement à `sizeof(AppSettings)` (évite de lire une ancienne version
  /// incompatible après mise à jour firmware), puis charge la palette `Colors`.
  void begin() {
    memset(&g_sharedData, 0, sizeof(g_sharedData));
    g_dataMutex = xSemaphoreCreateMutex();
    setDefaultSettings();
    Preferences prefs;
    if (prefs.begin("tb_cfg", true)) {
      if (prefs.getBytesLength("cfg") == sizeof(AppSettings)) {
        prefs.getBytes("cfg", &g_settings, sizeof(AppSettings));
      }
      prefs.end();
    }
    Colors::begin();
  }

  /// Sauvegarde le bloc binaire `g_settings` en flash NVS ("tb_cfg"/"cfg").
  void saveSettings() {
    Preferences prefs;
    if (prefs.begin("tb_cfg", false)) {
      prefs.putBytes("cfg", &g_settings, sizeof(AppSettings));
      prefs.end();
    }
  }

  /// Réinitialise tous les paramètres aux valeurs par défaut et les persiste en NVS.
  void resetSettings() {
    setDefaultSettings();
    saveSettings();
  }
}

