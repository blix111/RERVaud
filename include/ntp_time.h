#pragma once
#include <Arduino.h>
#include <time.h>

// =============================================================================
// ntp_time.h — Synchronisation horaire SNTP et heure locale suisse (Europe/Zurich)
// =============================================================================
// Rôle :
//   Configure le client SNTP d'ESP-IDF/Arduino avec le fuseau horaire suisse
//   (CET/CEST, changement d'heure automatique) afin de disposer d'un timestamp
//   Unix fiable pour positionner les trains temps réel par rapport aux horaires
//   fournis par l'API `search.ch`.
//
// Architecture FreeRTOS :
//   - `begin()` est appelé depuis Core 0 (`taskCore0Network`) dès que la
//     connexion Wi-Fi est établie.
//   - `isSynced()`, `now()` et `formatHM()` sont réentrants et utilisables
//     depuis Core 0 comme depuis Core 1.
// =============================================================================

namespace NtpTime {
  /// Démarre la synchronisation SNTP (`pool.ntp.org`, `time.google.com`) avec
  /// la règle POSIX `Europe/Zurich`. Idempotent ; à appeler une fois le Wi-Fi prêt.
  void begin();

  /// Indique si l'horloge système a reçu une date valide (epoch > 1er janv. 2020).
  bool isSynced();

  /// Retourne le timestamp Unix courant (secondes UTC depuis le 1er janv. 1970).
  time_t now();

  /// Formate l'heure locale courante (CET/CEST) dans `out` sous la forme `"HH:MM\0"`.
  void formatHM(char out[6]);
}

