// =============================================================================
// ntp_time.cpp — Implémentation de la synchronisation horaire SNTP
// =============================================================================
// Rôle :
//   Configure le démon SNTP intégré à ESP-IDF/lwIP pour synchroniser l'horloge
//   système UTC avec les serveurs NTP publics, et définit la règle de fuseau
//   horaire suisse (`Europe/Zurich`) pour le formatage en heure locale.
//
// Architecture FreeRTOS :
//   - `begin()` est déclenché depuis Core 0 (`taskCore0Network`) après connexion Wi-Fi.
//   - `formatHM()` utilise `localtime_r()` (variante réentrante / thread-safe).
// =============================================================================

#include "ntp_time.h"
#include <Arduino.h>
#include <atomic>

namespace {
  // Garde d'idempotence atomique (écrit sur Core 0, lu sur Core 1).
  std::atomic<bool> started{false};
}

namespace NtpTime {
  /// Configure le fuseau horaire POSIX et lance la synchronisation SNTP asynchrone.
  /// Décodage de la règle POSIX `"CET-1CEST,M3.5.0,M10.5.0/3"` :
  ///   - `CET-1`    : heure d'hiver UTC+1 (en notation POSIX, le signe est inversé) ;
  ///   - `CEST`     : heure d'été UTC+2 ;
  ///   - `M3.5.0`   : passage en heure d'été le dernier dimanche (5.0) de mars (M3) à 02h00 ;
  ///   - `M10.5.0/3`: retour à l'heure d'hiver le dernier dimanche d'octobre (M10) à 03h00.
  void begin() {
    if (started.load()) return;
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
    started.store(true);
  }

  /// Indique si au moins une réponse NTP valide a mis à jour le RTC système.
  /// Avant synchronisation, `time(nullptr)` démarre à 0 (1er janvier 1970) ;
  /// `1577836800` correspond au 1er janvier 2020 00:00:00 UTC.
  bool isSynced() {
    // Synchronisé quand l'heure dépasse 2020 (epoch par défaut = 1970)
    return started.load() && time(nullptr) > 1577836800;
  }

  /// Retourne le timestamp Unix courant (secondes UTC).
  time_t now() {
    return time(nullptr);
  }

  /// Formate l'heure locale suisse dans `out` sous la forme `"HH:MM\0"`.
  /// Utilise `localtime_r()` (tampon `tmStruct` sur la pile) pour rester
  /// entièrement sûr en environnement multi-tâches FreeRTOS.
  void formatHM(char out[6]) {
    time_t t = now();
    struct tm tmStruct;
    localtime_r(&t, &tmStruct);
    snprintf(out, 6, "%02d:%02d", tmStruct.tm_hour, tmStruct.tm_min);
  }
}

