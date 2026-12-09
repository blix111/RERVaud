// =============================================================================
// sys_log.cpp — Journal circulaire thread-safe (ring buffer) et export JSON
// =============================================================================
// Rôle :
//   Conserve en mémoire statique les 30 derniers événements horodatés du
//   système (sans allocation dynamique `malloc`/`String`) ainsi que les
//   statistiques de la dernière requête HTTP `search.ch`.
//
// Synchronisation FreeRTOS :
//   - Protégé par le spinlock `g_logMux` (`portMUX_TYPE`), sûr entre Core 0
//     et Core 1.
//   - Les opérations lentes (`vsnprintf`, `Serial.printf`, sérialisation JSON)
//     sont systématiquement effectuées HORS de la section critique pour éviter
//     de bloquer les interruptions ou l'autre cœur.
// =============================================================================

#include "sys_log.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace {
  constexpr uint8_t  LOG_CAPACITY = 30;  // Nombre maximal d'entrées conservées
  constexpr uint8_t  LOG_MSG_LEN  = 112; // Taille maximale d'un message (avec '\0')

  /// Une ligne stockée dans le tampon circulaire.
  struct LogEntry {
    uint32_t seq;           ///< Numéro de séquence monotone (permet le suivi incrémental Web)
    uint32_t uptimeMs;      ///< Temps écoulé depuis le boot (`millis()`)
    SysLog::Level level;    ///< Niveau de log (`INFO`, `OK`, `WARN`, `ERR`, `API`)
    char msg[LOG_MSG_LEN];  ///< Message formaté tronqué si nécessaire
  };

  // Spinlock protégeant `g_ring`, `g_head`, `g_count`, `g_nextSeq` et `g_lastApi`.
  portMUX_TYPE g_logMux = portMUX_INITIALIZER_UNLOCKED;
  LogEntry g_ring[LOG_CAPACITY];
  uint8_t  g_head  = 0;   // Index de la prochaine case à écrire (écrase la plus ancienne si plein)
  uint8_t  g_count = 0;   // Nombre d'entrées actuellement valides (0..LOG_CAPACITY)
  uint32_t g_nextSeq = 1; // Compteur monotone démarrant à 1 (jamais remis à zéro sur `clear()`)

  SysLog::LastApiInfo g_lastApi = {};

  /// Convertit un `SysLog::Level` en étiquette ASCII courte pour JSON et `Serial`.
  const char* levelTag(SysLog::Level lvl) {
    switch (lvl) {
      case SysLog::Level::OK:   return "OK";
      case SysLog::Level::WARN: return "WARN";
      case SysLog::Level::ERR:  return "ERR";
      case SysLog::Level::API:  return "API";
      default:                  return "INFO";
    }
  }

  /// Concatène une chaîne C brute à la position `pos` dans `dst` sans jamais
  /// dépasser `dstSize` (garantit toujours un terminateur nul `'\0'`).
  void appendRaw(char* dst, size_t dstSize, size_t& pos, const char* s) {
    while (*s && pos + 1 < dstSize) {
      dst[pos++] = *s++;
    }
    dst[pos] = '\0';
  }

  /// Sérialise `s` comme chaîne JSON valide entre guillemets dans `dst` :
  /// échappe `"` et `\`, filtre les caractères de contrôle ASCII (< 0x20)
  /// qui invalideraient le JSON, et respecte strictement la capacité `dstSize`.
  void appendJsonStr(char* dst, size_t dstSize, size_t& pos, const char* s) {
    if (pos + 2 >= dstSize) return;
    dst[pos++] = '"';
    for (size_t i = 0; s[i] != '\0'; i++) {
      unsigned char c = (unsigned char)s[i];
      if (c == '"' || c == '\\') {
        if (pos + 3 >= dstSize) break; // Réserve place pour `\\`, `c`, `"` et `'\0'`
        dst[pos++] = '\\';
        dst[pos++] = (char)c;
      } else if (c >= 0x20) {
        if (pos + 2 >= dstSize) break; // Réserve place pour `c`, `"` et `'\0'`
        dst[pos++] = (char)c;
      }
    }
    if (pos + 1 < dstSize) dst[pos++] = '"';
    dst[pos] = '\0';
  }
}

namespace SysLog {
  /// Formate le message sur la pile, l'insère dans le ring buffer sous spinlock,
  /// puis l'affiche sur `Serial` (hors section critique).
  void logf(Level lvl, const char* fmt, ...) {
    char buf[LOG_MSG_LEN];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    uint32_t now = millis();
    portENTER_CRITICAL(&g_logMux);
    LogEntry& e = g_ring[g_head];
    e.seq      = g_nextSeq++;
    e.uptimeMs = now;
    e.level    = lvl;
    strlcpy(e.msg, buf, sizeof(e.msg));
    g_head = (uint8_t)((g_head + 1) % LOG_CAPACITY);
    if (g_count < LOG_CAPACITY) g_count++;
    portEXIT_CRITICAL(&g_logMux);

    // Duplication sur USB CDC : exécutée après `portEXIT_CRITICAL` car `Serial`
    // peut attendre jusqu'à `tx_timeout_ms` (10 ms).
    if (Serial) {
      Serial.printf("[%lu.%01lu][%s] %s\n", (unsigned long)(now / 1000),
                    (unsigned long)((now % 1000) / 100), levelTag(lvl), buf);
    }
  }

  /// Réinitialise les pointeurs du tampon circulaire (sans réinitialiser `g_nextSeq`).
  void clear() {
    portENTER_CRITICAL(&g_logMux);
    g_head  = 0;
    g_count = 0;
    portEXIT_CRITICAL(&g_logMux);
  }

  /// Prend un instantané ordonné chronologiquement du tampon circulaire sous
  /// spinlock, puis construit le tableau JSON dans `out` hors section critique.
  size_t writeJson(char* out, size_t outSize) {
    if (outSize < 4) return 0;
    // Tampon statique (~3,7 Ko) pour ne pas saturer la pile de taskCore0Web
    // (appelé uniquement depuis le serveur HTTP mono-thread sur Core 0).
    static LogEntry snap[LOG_CAPACITY];
    uint8_t n = 0;

    // Copie rapide sous verrou dans `snap[]`, du plus ancien (`start`) au plus récent.
    // L'ajout de `LOG_CAPACITY` avant la soustraction évite tout underflow non signé.
    portENTER_CRITICAL(&g_logMux);
    n = g_count;
    uint8_t start = (uint8_t)((g_head + LOG_CAPACITY - g_count) % LOG_CAPACITY);
    for (uint8_t i = 0; i < n; i++) {
      snap[i] = g_ring[(start + i) % LOG_CAPACITY];
    }
    portEXIT_CRITICAL(&g_logMux);

    size_t pos = 0;
    out[0] = '\0';
    appendRaw(out, outSize, pos, "[");
    for (uint8_t i = 0; i < n; i++) {
      // Marge de sécurité (180 octets) garantissant que l'entrée complète + `]`
      // tiennent dans `out` sans jamais produire un JSON tronqué.
      if (pos + 180 >= outSize) break;
      if (i > 0) appendRaw(out, outSize, pos, ",");
      char hdr[64];
      snprintf(hdr, sizeof(hdr), "{\"id\":%lu,\"ms\":%lu,\"lvl\":\"%s\",\"msg\":",
               (unsigned long)snap[i].seq,
               (unsigned long)snap[i].uptimeMs,
               levelTag(snap[i].level));
      appendRaw(out, outSize, pos, hdr);
      appendJsonStr(out, outSize, pos, snap[i].msg);
      appendRaw(out, outSize, pos, "}");
    }
    appendRaw(out, outSize, pos, "]");
    return pos;
  }

  /// Met à jour de manière atomique le résumé de la dernière requête API HTTP.
  void setLastApiCall(const char* station, const char* url, int httpCode,
                      uint16_t durationMs, uint8_t count, bool ok) {
    uint32_t now = millis();
    portENTER_CRITICAL(&g_logMux);
    strlcpy(g_lastApi.station, station ? station : "", sizeof(g_lastApi.station));
    strlcpy(g_lastApi.url, url ? url : "", sizeof(g_lastApi.url));
    g_lastApi.httpCode   = (int16_t)httpCode;
    g_lastApi.durationMs = durationMs;
    g_lastApi.count      = count;
    g_lastApi.uptimeMs   = now;
    g_lastApi.ok         = ok;
    portEXIT_CRITICAL(&g_logMux);
  }

  /// Copie le résumé de la dernière requête API sous spinlock.
  void getLastApiCall(LastApiInfo& out) {
    portENTER_CRITICAL(&g_logMux);
    out = g_lastApi;
    portEXIT_CRITICAL(&g_logMux);
  }
}

