#pragma once
#include <Arduino.h>

// =============================================================================
// sys_log.h — Journal système circulaire en RAM et diagnostic API
// =============================================================================
// Rôle :
//   Enregistre les 30 derniers événements système dans un tampon circulaire
//   (ring buffer) consultable en JSON depuis l'interface Web/USB, duplique
//   chaque entrée sur `Serial`, et mémorise les métriques du dernier appel
//   HTTP vers l'API horaires `search.ch`.
//
// Architecture FreeRTOS :
//   - Entièrement thread-safe entre Core 0 (`taskCore0Network`, `taskCore0Web`)
//     et Core 1 (`taskCore1Ui`, `loop()`) via un spinlock `portMUX_TYPE`
//     (`g_logMux`) qui protège uniquement de courtes copies en RAM.
// =============================================================================

namespace SysLog {
  /// Niveau de sévérité / catégorie d'un message du journal.
  enum class Level : uint8_t {
    INFO, ///< Information générale (changement de mode, état système)
    OK,   ///< Succès notable (connexion Wi-Fi, synchronisation NTP, etc.)
    WARN, ///< Avertissement non bloquant (retry, donnée partielle)
    ERR,  ///< Erreur critique ou échec réseau/HTTP
    API   ///< Trace dédiée aux requêtes vers l'API `search.ch`
  };

  /// Résumé de la dernière requête HTTP effectuée vers l'API horaires,
  /// affiché dans la vue de diagnostic du Studio Web/USB.
  struct LastApiInfo {
    char station[32];    ///< Nom API de la dernière gare interrogée
    char url[192];       ///< URL complète de la requête HTTP envoyée
    int16_t httpCode;    ///< Code de retour HTTP (200 = OK, < 0 = erreur client/socket)
    uint16_t durationMs; ///< Latence mesurée de la requête en millisecondes
    uint8_t count;       ///< Nombre de départs/courses extraits de la réponse
    uint32_t uptimeMs;   ///< Horodatage `millis()` au moment de l'enregistrement
    bool ok;             ///< true si la requête et le parsing ont réussi
  };

  /// Formate (style `printf`) et ajoute une entrée dans le ring buffer + `Serial`.
  void logf(Level lvl, const char* fmt, ...);

  /// Vide logiquement le tampon circulaire (conserve le compteur de séquence `seq`).
  void clear();

  /// Sérialise un instantané du journal en tableau JSON (`[{"id":...},...]`)
  /// dans `out` (sans allocation dynamique sur le tas). Retourne le nombre d'octets écrits.
  size_t writeJson(char* out, size_t outSize);

  /// Enregistre les métriques du dernier appel HTTP API (appelé depuis Core 0).
  void setLastApiCall(const char* station, const char* url, int httpCode,
                      uint16_t durationMs, uint8_t count, bool ok);

  /// Copie de manière atomique (sous spinlock) les infos du dernier appel API dans `out`.
  void getLastApiCall(LastApiInfo& out);
}

