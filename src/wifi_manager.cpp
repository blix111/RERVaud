/**
 * @file wifi_manager.cpp
 * @brief Gestionnaire Wi-Fi AP+STA permanent, portail captif DNS, mDNS (`trainboard.local`) et API Web REST (Core 0).
 *
 * Architecture réseau & Web sur Core 0 :
 * - **Mode dual AP+STA permanent** : le point d'accès `TrainBoard-Setup` (`192.168.4.1`) reste actif
 *   en permanence avec un serveur DNS wildcard (`DNSServer` sur port 53) afin de déclencher
 *   automatiquement le portail captif sur iOS, Android, Windows et Firefox même si le Wi-Fi domestique
 *   est absent ou mal configuré. En parallèle, l'interface STA se connecte au réseau enregistré en NVS
 *   et publie le service mDNS `http://trainboard.local`.
 * - **Découplage Web / API `search.ch`** : `handleWeb()` tourne indépendamment de `taskCore0Network`
 *   pour servir instantanément le HTML stocké en flash (`PORTAL_HTML` en PROGMEM) et l'API REST JSON
 *   sans jamais attendre la fin d'une requête HTTP `search.ch`.
 * - **Zéro fragmentation heap** : toutes les réponses JSON sont assemblées manuellement dans un tampon
 *   statique unique `g_jsonBuf[5632]` (Core 0 uniquement), évitant les allocations dynamiques `String`.
 * - **Synchronisation inter-cœurs** : les commandes utilisateur (`/api/mode`, `/api/settings`,
 *   `/api/mode_ctrl`, `/api/poll`) sont transmises à Core 1 ou à `taskCore0Network` via des variables
 *   `std::atomic`, et les lectures de `g_sharedData` se font sous `g_dataMutex`.
 */
#include "wifi_manager.h"
#include "portal_html.h"
#include "config.h"
#include "shared_state.h"
#include "led_driver.h"
#include "display_driver.h"
#include "mode_explore.h"
#include "mode_live.h"
#include "mode_pax.h"
#include "mode_pmr.h"
#include "mode_manager.h"
#include "colors.h"
#include "stations.h"
#include "ntp_time.h"
#include "sys_log.h"
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
  // --- État de la machine d'états Wi-Fi et identifiants chargés depuis NVS ---
  WifiManager::State currentState = WifiManager::State::IDLE;

  char ssid[33] = ""; ///< SSID STA courant (max 32 octets IEEE 802.11 + '\0')
  char pass[65] = ""; ///< Clé WPA/WPA2 STA courante (max 64 octets + '\0')

  uint32_t connectStart        = 0;     ///< Horodatage millis() de la tentative STA en cours
  uint32_t lastReconnect       = 0;     ///< Horodatage de la dernière tentative de reconnexion
  uint32_t lastWebActivityMs   = 0;     ///< Horodatage de la dernière requête HTTP reçue sur le portail
  bool     mdnsStarted         = false; ///< Empêche de réinitialiser mDNS inutilement

  // Temporisations de la supervision Wi-Fi et de la fenêtre d'activité Web
  constexpr uint32_t CONNECT_TIMEOUT_MS   = 15000; ///< Timeout de connexion STA avant bascule AP seul
  constexpr uint32_t RECONNECT_PERIOD_MS  = 30000; ///< Intervalle minimal entre tentatives après coupure STA
  constexpr uint32_t PORTAL_RETRY_MS      = 60000; ///< Retentative discrète STA toutes les 60 s en mode AP
  constexpr uint32_t WEB_ACTIVE_WINDOW_MS = 2500;  ///< Durée pendant laquelle le Web est considéré actif
  constexpr uint8_t  MAX_SCAN_NETS        = 20;    ///< Nombre max de SSID uniques retournés par `/scan`

  WebServer* server = nullptr; ///< Serveur HTTP embarqué (port 80)
  DNSServer* dns    = nullptr; ///< Serveur DNS wildcard (port 53 -> 192.168.4.1 pour le portail captif)

  // Buffer JSON statique partagé entre les endpoints HTTP (Core 0 uniquement, zéro fragmentation)
  char g_jsonBuf[5632];

  /** @brief Entrée dédupliquée et triée d'un réseau Wi-Fi détecté par `WiFi.scanNetworks()`. */
  struct ScannedNet {
    char ssid[33];
    int32_t rssi;
    bool enc;
  };

  /** @brief Marque une activité HTTP récente (ralentit légèrement le polling `search.ch` et suspend les retries STA). */
  void markWebActivity() {
    lastWebActivityMs = millis();
  }

  /** @brief Concatène une chaîne brute dans un tampon fixe sans risque de débordement. */
  void appendRaw(char* dst, size_t dstSize, size_t& pos, const char* txt) {
    while (*txt && pos + 1 < dstSize) {
      dst[pos++] = *txt++;
    }
    dst[pos] = '\0';
  }

  /**
   * @brief Sérialise une chaîne C en littéral JSON entouré de guillemets avec échappement `"` et `\`.
   * Ignore les caractères de contrôle `< 0x20` pour garantir un JSON strictement valide.
   */
  void appendJsonStr(char* dst, size_t dstSize, size_t& pos, const char* src) {
    if (pos + 2 >= dstSize) return;
    dst[pos++] = '"';
    if (src) {
      for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
          if (pos + 3 >= dstSize) break;
          dst[pos++] = '\\';
          dst[pos++] = (char)c;
        } else if (c >= 0x20) {
          if (pos + 2 >= dstSize) break;
          dst[pos++] = (char)c;
        }
      }
    }
    if (pos + 1 < dstSize) dst[pos++] = '"';
    dst[pos] = '\0';
  }

  /** @brief Échappe les caractères spéciaux HTML (`&`, `<`, `>`, `"`, `'`) avant injection dans une page de confirmation. */
  String escapeHtml(const String& in) {
    String out;
    out.reserve(in.length() + 16);
    for (size_t i = 0; i < in.length(); i++) {
      char c = in[i];
      if      (c == '&')  out += "&amp;";
      else if (c == '<')  out += "&lt;";
      else if (c == '>')  out += "&gt;";
      else if (c == '"')  out += "&quot;";
      else if (c == '\'') out += "&#39;";
      else                out += c;
    }
    return out;
  }

  /** @brief Convertit l'énumération `WifiManager::State` en chaîne lisible pour `/api/state`. */
  const char* stateLabel(WifiManager::State st) {
    switch (st) {
      case WifiManager::State::CONNECTED:     return "CONNECTED";
      case WifiManager::State::CONNECTING:    return "CONNECTING";
      case WifiManager::State::PORTAL_ACTIVE: return "AP_ONLY";
      default:                                return "IDLE";
    }
  }

  /** @brief Envoie une réponse HTTP JSON avec en-têtes anti-cache stricts (`no-store`). */
  void sendJson(int code, const char* body) {
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    server->send(code, "application/json; charset=utf-8", body);
  }

  // Interface Web embarquée : `PORTAL_HTML` est défini dans `include/portal_html.h`.

  // =========================================================================
  // Handlers HTTP — Portail Web & API REST JSON (Core 0)
  // =========================================================================
  /** @brief `GET /` — Sert la page unique autonome stockée en flash PROGMEM (`PORTAL_HTML`). */
  void sendPortalPage() {
    markWebActivity();
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    server->send_P(200, "text/html; charset=utf-8", PORTAL_HTML);
  }

  /**
   * @brief `GET /scan` — Lance (si `?refresh=1`) ou renvoie les résultats d'un scan Wi-Fi asynchrone.
   *
   * Déduplique les SSID identiques (réseaux mesh/répéteurs) en gardant le meilleur RSSI,
   * puis trie la liste par puissance de signal décroissante avant sérialisation JSON.
   */
  void handleScan() {
    markWebActivity();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';

    bool forceRefresh = server->hasArg("refresh");
    int n = WiFi.scanComplete();

    if (forceRefresh && n != WIFI_SCAN_RUNNING) {
      // Si STA est bloqué en tentative de connexion, on la met en pause pour laisser le scan réussir
      if (currentState == WifiManager::State::CONNECTING) {
        WiFi.disconnect(false);
      }
      WiFi.scanDelete();
      WiFi.scanNetworks(true, false); // Scan asynchrone non bloquant
      n = WIFI_SCAN_RUNNING;
      SysLog::logf(SysLog::Level::INFO, "Scan Wi-Fi lance depuis le Web");
    } else if (n == WIFI_SCAN_FAILED && currentState == WifiManager::State::PORTAL_ACTIVE) {
      WiFi.scanNetworks(true, false);
      n = WIFI_SCAN_RUNNING;
    }

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"scanning\":");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, (n == WIFI_SCAN_RUNNING) ? "true" : "false");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"savedSsid\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, ssid);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"networks\":[");

    if (n > 0) {
      ScannedNet nets[MAX_SCAN_NETS];
      uint8_t count = 0;

      // Déduplication par SSID en conservant le point d'accès ayant le RSSI le plus élevé
      for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;

        int32_t rssi = WiFi.RSSI(i);
        bool enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);

        int existing = -1;
        for (uint8_t k = 0; k < count; k++) {
          if (strcmp(nets[k].ssid, s.c_str()) == 0) { existing = (int)k; break; }
        }
        if (existing >= 0) {
          if (rssi > nets[existing].rssi) { nets[existing].rssi = rssi; nets[existing].enc = enc; }
        } else if (count < MAX_SCAN_NETS) {
          strlcpy(nets[count].ssid, s.c_str(), sizeof(nets[count].ssid));
          nets[count].rssi = rssi;
          nets[count].enc = enc;
          count++;
        }
      }

      // Tri par puissance de signal décroissante (RSSI le plus proche de 0 en tête)
      for (uint8_t i = 0; i < count; i++) {
        for (uint8_t j = i + 1; j < count; j++) {
          if (nets[j].rssi > nets[i].rssi) {
            ScannedNet tmp = nets[i]; nets[i] = nets[j]; nets[j] = tmp;
          }
        }
      }

      for (uint8_t i = 0; i < count; i++) {
        if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"ssid\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, nets[i].ssid);
        char tail[48];
        snprintf(tail, sizeof(tail), ",\"rssi\":%ld,\"enc\":%s}",
                 (long)nets[i].rssi, nets[i].enc ? "true" : "false");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tail);
      }
    }

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /save` — Enregistre les nouveaux identifiants Wi-Fi (`s`, `p`) en NVS puis redémarre l'ESP32.
   */
  void handleSave() {
    markWebActivity();
    String s = server->arg("s");
    String p = server->arg("p");
    if (s.length() == 0) {
      server->send(400, "text/html; charset=utf-8",
                   "<!DOCTYPE html><html lang='fr'><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
                   "<body style='font-family:sans-serif;background:#0d1017;color:#f1f5f9;text-align:center;padding:40px 16px'>"
                   "<h3>SSID vide</h3><p><a href='/' style='color:#ff2b2b'>Retour</a></p></body></html>");
      return;
    }

    SysLog::logf(SysLog::Level::OK, "Nouveau Wi-Fi enregistre: %s", s.c_str());
    WifiManager::saveCredentials(s.c_str(), p.c_str());

    String resp =
      "<!DOCTYPE html><html lang='fr'><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>TrainBoard — Enregistr&eacute;</title></head>"
      "<body style='font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0d1017;color:#f1f5f9;display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:18px'>"
      "<div style='background:#161b26;border:1px solid #2b3447;border-radius:14px;padding:24px;max-width:380px;width:100%;text-align:center'>"
      "<div style='width:48px;height:48px;margin:0 auto 14px;border-radius:50%;background:rgba(34,197,94,.16);color:#22c55e;display:flex;align-items:center;justify-content:center;font-size:26px'>&#10003;</div>"
      "<h2 style='margin:0 0 8px;font-size:1.15rem'>Wi-Fi enregistr&eacute;</h2>"
      "<p style='margin:0 0 10px;color:#94a3b8;font-size:.9rem'>R&eacute;seau : <strong style='color:#f1f5f9'>" + escapeHtml(s) + "</strong></p>"
      "<p style='margin:0;color:#94a3b8;font-size:.85rem'>Le TrainBoard red&eacute;marre et va se connecter...</p>"
      "</div></body></html>";

    server->send(200, "text/html; charset=utf-8", resp);
    delay(1200); // Laisse le temps au client HTTP de recevoir la page de confirmation avant le reboot
    ESP.restart();
  }

  /**
   * @brief `GET /api/state` — Retourne la télémétrie globale du TrainBoard en JSON.
   *
   * Agrège l'état Wi-Fi (STA/AP/RSSI), la synchronisation NTP, l'uptime, la mémoire heap libre,
   * le mode actif, les luminosités LED/14-segments, les compteurs de santé API `search.ch`,
   * les détails du dernier appel API (`SysLog::getLastApiCall`) et tous les réglages `g_settings`.
   */
  void handleApiState() {
    markWebActivity();
    bool conn = (WiFi.status() == WL_CONNECTED);
    String staIp = conn ? WiFi.localIP().toString() : String("");
    String apIp  = WiFi.softAPIP().toString();
    int32_t rssi = conn ? WiFi.RSSI() : 0;

    bool ntpOk = NtpTime::isSynced();
    char hm[6] = "--:--";
    if (ntpOk) NtpTime::formatHM(hm);

    bool apiOk = false;
    uint32_t pOk = 0, pFail = 0;
    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      apiOk = g_sharedData.apiHealthy;
      pOk   = g_sharedData.totalPollsOk;
      pFail = g_sharedData.totalPollsFail;
      xSemaphoreGive(g_dataMutex);
    }

    SysLog::LastApiInfo la;
    SysLog::getLastApiCall(la);
    uint32_t nowMs = millis();
    uint32_t laAgeSec = la.uptimeMs ? ((nowMs - la.uptimeMs) / 1000) : 0;

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    char tmp[384];

    snprintf(tmp, sizeof(tmp),
             "{\"connected\":%s,\"state\":\"%s\",\"rssi\":%ld,\"ntpSynced\":%s,\"time\":\"%s\","
             "\"uptimeSec\":%lu,\"freeHeap\":%lu,\"mode\":%u,\"ledBright\":%u,\"dispBright\":%u,\"carouselSec\":%u,"
             "\"apiHealthy\":%s,\"pollsOk\":%lu,\"pollsFail\":%lu,\"ssid\":",
             conn ? "true" : "false", stateLabel(currentState), (long)rssi,
             ntpOk ? "true" : "false", hm,
             (unsigned long)(nowMs / 1000), (unsigned long)ESP.getFreeHeap(),
             (unsigned)g_currentMode.load(),
             (unsigned)LedDriver::getBrightnessPercent(),
             (unsigned)DisplayDriver::getBrightness(),
             (unsigned)ModeExplore::getCarouselIntervalSec(),
             apiOk ? "true" : "false", (unsigned long)pOk, (unsigned long)pFail);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, ssid);

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"staIp\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, staIp.c_str());
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"apIp\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, apIp.c_str());
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"build\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, __DATE__ " " __TIME__);

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"lastApi\":{\"station\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, la.station);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"url\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, la.url);
    snprintf(tmp, sizeof(tmp),
             ",\"httpCode\":%d,\"ms\":%u,\"count\":%u,\"ok\":%s,\"ageSec\":%lu},\"settings\":{"
             "\"pollFastMs\":%u,\"pollNormalMs\":%u,\"apiLimit\":%u,\"stationWindowSec\":%u,"
             "\"scrollSpeedMs\":%u}}",
             (int)la.httpCode, (unsigned)la.durationMs, (unsigned)la.count,
             la.ok ? "true" : "false", (unsigned long)laAgeSec,
             (unsigned)g_settings.pollFastMs, (unsigned)g_settings.pollNormalMs,
             (unsigned)g_settings.apiLimit, (unsigned)g_settings.stationWindowSec,
             (unsigned)g_settings.scrollSpeedMs);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);

    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/mode` — Poste une demande atomique de changement de mode (`m=0..Mode::EXPLORE`) vers Core 1.
   */
  void handleApiMode() {
    markWebActivity();
    if (!server->hasArg("m")) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    int m = server->arg("m").toInt();
    if (m < 0 || m > (int)Mode::EXPLORE) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    g_requestedMode.store((int8_t)m);
    sendJson(200, "{\"ok\":true}");
  }

  /**
   * @brief `POST /api/settings` — Met à jour les réglages visuels et avancés (avec bornage sécurisé)
   *        et sauvegarde optionnellement en NVS (`save=1`) ou réinitialise par défaut (`reset=1`).
   */
  void handleApiSettings() {
    markWebActivity();
    if (server->hasArg("reset")) {
      SharedState::resetSettings();
      ModeExplore::setCarouselIntervalSec(3, true);
      SysLog::logf(SysLog::Level::WARN, "Reglages reinitialises par defaut (Web)");
      sendJson(200, "{\"ok\":true}");
      return;
    }

    // Les luminosités LED et 14 segments sont transmises par atomiques pour être appliquées sur Core 1
    if (server->hasArg("ledBright")) {
      int v = constrain(server->arg("ledBright").toInt(), LED_BRIGHTNESS_MIN, LED_BRIGHTNESS_MAX);
      g_pendingLedBright.store((int16_t)v);
    }
    if (server->hasArg("dispBright")) {
      int v = constrain(server->arg("dispBright").toInt(), 0, 15);
      g_pendingDispBright.store((int8_t)v);
    }
    if (server->hasArg("carouselSec")) {
      int v = constrain(server->arg("carouselSec").toInt(), 1, 60);
      ModeExplore::setCarouselIntervalSec((uint8_t)v, true);
    }
    if (server->hasArg("pollFastMs"))
      g_settings.pollFastMs = (uint16_t)constrain(server->arg("pollFastMs").toInt(), 60, 5000);
    if (server->hasArg("pollNormalMs"))
      g_settings.pollNormalMs = (uint16_t)constrain(server->arg("pollNormalMs").toInt(), 1900, 10000);
    if (server->hasArg("apiLimit"))
      g_settings.apiLimit = (uint8_t)constrain(server->arg("apiLimit").toInt(), 16, 24);
    if (server->hasArg("stationWindowSec"))
      g_settings.stationWindowSec = (uint16_t)constrain(server->arg("stationWindowSec").toInt(), 10, 300);
    if (server->hasArg("scrollSpeedMs"))
      g_settings.scrollSpeedMs = (uint16_t)constrain(server->arg("scrollSpeedMs").toInt(), 60, 1000);

    if (server->hasArg("save")) {
      SharedState::saveSettings();
      SysLog::logf(SysLog::Level::OK, "Reglages sauvegardes en NVS (Web)");
    }
    sendJson(200, "{\"ok\":true}");
  }

  /** @brief `GET /api/logs` — Sérialise le tampon circulaire de logs système (`SysLog`). */
  void handleApiLogs() {
    markWebActivity();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"logs\":");
    pos += SysLog::writeJson(g_jsonBuf + pos, sizeof(g_jsonBuf) - pos - 2);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
    sendJson(200, g_jsonBuf);
  }

  /** @brief `POST /api/logs/clear` — Efface le tampon circulaire de logs système. */
  void handleApiLogsClear() {
    markWebActivity();
    SysLog::clear();
    sendJson(200, "{\"ok\":true}");
  }

  /**
   * @brief `GET /api/stations` — Liste toutes les gares pivots avec le nombre de courses RER Vaud
   *        actuellement en cache passant par chacune d'elles.
   */
  void handleApiStations() {
    markWebActivity();
    uint8_t cnt[NB_GARES_PIVOT] = {};
    bool polled[NB_GARES_PIVOT] = {};
    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      uint8_t nt = g_sharedData.nbTrips;
      if (nt > MAX_LIVE_TRIPS) nt = MAX_LIVE_TRIPS;
      for (uint8_t t = 0; t < nt; t++) {
        const LiveTrip& tr = g_sharedData.trips[t];
        for (uint8_t s = 0; s < tr.nbStops && s < MAX_TRIP_STOPS; s++) {
          uint8_t g = tr.stops[s].gareIdx;
          if (g < NB_GARES_PIVOT && cnt[g] < 250) cnt[g]++;
        }
      }
      memcpy(polled, g_sharedData.stationPolled, sizeof(polled));
      xSemaphoreGive(g_dataMutex);
    }

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "[");
    bool first = true;
    for (uint8_t i = 0; i < NB_GARES && i < NB_GARES_PIVOT; i++) {
      if (!GARES[i].pivotAPI) continue;
      if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
      first = false;
      char hdr[64];
      snprintf(hdr, sizeof(hdr), "{\"idx\":%u,\"polled\":%s,\"count\":%u,\"code\":",
               (unsigned)i, (polled[i] || cnt[i] > 0) ? "true" : "false", (unsigned)cnt[i]);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, hdr);
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
    }
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `GET /api/station?idx=N` — Retourne jusqu'à 16 départs triés chronologiquement
   *        en cache pour la gare `idx` (utilisé par le tableau de diagnostic de l'onglet Avancé).
   */
  void handleApiStationDetail() {
    markWebActivity();
    int idx = server->hasArg("idx") ? server->arg("idx").toInt() : -1;
    if (idx < 0 || idx >= (int)NB_GARES || idx >= NB_GARES_PIVOT || !GARES[idx].pivotAPI) {
      sendJson(400, "{\"error\":\"bad idx\"}");
      return;
    }

    struct StationDepRow {
      uint8_t ligne;
      char tripName[12];
      char dest[24];
      uint32_t epoch;
      int16_t delayMin;
    };
    StationDepRow rows[16];
    uint8_t cnt = 0;
    uint8_t totalTrips = 0;

    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      totalTrips = g_sharedData.nbTrips;
      if (totalTrips > MAX_LIVE_TRIPS) totalTrips = MAX_LIVE_TRIPS;
      for (uint8_t t = 0; t < totalTrips && cnt < 16; t++) {
        const LiveTrip& tr = g_sharedData.trips[t];
        for (uint8_t s = 0; s < tr.nbStops && s < MAX_TRIP_STOPS; s++) {
          if (tr.stops[s].gareIdx == (uint8_t)idx) {
            uint32_t ep = tr.stops[s].departure ? tr.stops[s].departure : tr.stops[s].arrival;
            rows[cnt].ligne    = tr.ligne;
            rows[cnt].epoch    = ep;
            rows[cnt].delayMin = tr.stops[s].delayMin;
            strlcpy(rows[cnt].tripName, tr.tripName, sizeof(rows[cnt].tripName));
            strlcpy(rows[cnt].dest, tr.destination, sizeof(rows[cnt].dest));
            cnt++;
            break;
          }
        }
      }
      xSemaphoreGive(g_dataMutex);
    }

    // Tri chronologique par horaire
    for (uint8_t i = 0; i < cnt; i++) {
      for (uint8_t j = i + 1; j < cnt; j++) {
        if (rows[j].epoch < rows[i].epoch) {
          StationDepRow tmp = rows[i]; rows[i] = rows[j]; rows[j] = tmp;
        }
      }
    }

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"polled\":");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, (totalTrips > 0) ? "true" : "false");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[idx].nomAPI);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"departures\":[");

    for (uint8_t i = 0; i < cnt; i++) {
      if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
      char depStr[8] = "--:--";
      if (rows[i].epoch > 0) {
        time_t t = (time_t)rows[i].epoch;
        struct tm tmS;
        localtime_r(&t, &tmS);
        snprintf(depStr, sizeof(depStr), "%02d:%02d", tmS.tm_hour, tmS.tm_min);
      }
      const char* lName = (rows[i].ligne < (uint8_t)LigneId::COUNT) ? LIGNE_NOMS[rows[i].ligne] : "?";
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"line\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, lName);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"dest\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, rows[i].dest);
      char tail[64];
      snprintf(tail, sizeof(tail), ",\"dep\":\"%s\",\"delay\":%d}", depStr, (int)rows[i].delayMin);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tail);
    }
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/poll` — Force immédiatement un appel `search.ch` sur toutes les gares (`all=1`)
   *        ou sur une gare précise (`idx=N`) via l'atomique `g_forcePollGare`.
   */
  void handleApiPoll() {
    markWebActivity();
    if (server->hasArg("all")) {
      g_forcePollGare.store(99);
      sendJson(200, "{\"ok\":true}");
      return;
    }
    int idx = server->hasArg("idx") ? server->arg("idx").toInt() : -1;
    if (idx < 0 || idx >= (int)NB_GARES || !GARES[idx].pivotAPI) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    g_forcePollGare.store((int8_t)idx);
    sendJson(200, "{\"ok\":true}");
  }

  /** @brief `POST /api/reboot` — Redémarre proprement l'ESP32-S3 après avoir accusé réception au navigateur. */
  void handleApiReboot() {
    markWebActivity();
    SysLog::logf(SysLog::Level::WARN, "Redemarrage demande depuis le Web");
    sendJson(200, "{\"ok\":true}");
    delay(400);
    ESP.restart();
  }

  /**
   * @brief Sérialise le catalogue des 14 lignes RER Vaud (`idx`, `name`, couleur primaire hex `#rrggbb`).
   */
  void appendLinesJson(char* dst, size_t dstSize, size_t& pos) {
    appendRaw(dst, dstSize, pos, "[");
    for (uint8_t i = 0; i < (uint8_t)LigneId::COUNT; i++) {
      if (i > 0) appendRaw(dst, dstSize, pos, ",");
      const LineColor& c = specForLigne((LigneId)i).primaire;
      char item[64];
      snprintf(item, sizeof(item), "{\"idx\":%u,\"name\":\"%s\",\"col\":\"#%02x%02x%02x\"}",
               (unsigned)i, LIGNE_NOMS[i], (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
      appendRaw(dst, dstSize, pos, item);
    }
    appendRaw(dst, dstSize, pos, "]");
  }

  /**
   * @brief `GET /api/mode_ctrl` — Retourne le contexte interactif spécifique au mode actuellement actif.
   *
   * Permet à la télécommande Web (onglet Réglages) de s'adapter dynamiquement au mode affiché :
   * - `EXPLORE` : état Carrousel/Serpentin, liste des lignes et gares de la ligne active.
   * - `LIVE` : filtre actif, train sélectionné et liste des trains en circulation.
   * - `PAX` : gare focalisée et liste des gares avec leur pourcentage d'affluence.
   * - `PMR` : gare focalisée et liste des gares avec leur couleur de conformité LHand.
   */
  void handleApiModeCtrlGet() {
    markWebActivity();
    Mode cur = (Mode)g_currentMode.load();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    char tmp[224];

    if (cur == Mode::EXPLORE) {
      ModeExplore::WebState st;
      ModeExplore::getWebState(st);
      const char* activeName = (st.activeLigneIdx < (uint8_t)LigneId::COUNT)
                               ? LIGNE_NOMS[st.activeLigneIdx] : "?";
      snprintf(tmp, sizeof(tmp),
               "{\"mode\":%u,\"isCarousel\":%s,\"activeLigne\":%u,\"activeName\":\"%s\","
               "\"selectedGare\":%d,\"carouselSec\":%u,\"serpentin\":%s,\"serpentinLoop\":%s,\"serpentinMs\":%u,\"lines\":",
               (unsigned)Mode::EXPLORE,
               st.isCarousel ? "true" : "false",
               (unsigned)st.activeLigneIdx, activeName,
               (int)st.selectedGareIdx, (unsigned)st.carouselSec,
               st.serpentinEnabled ? "true" : "false",
               st.serpentinLoop ? "true" : "false",
               (unsigned)st.serpentinMs);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      appendLinesJson(g_jsonBuf, sizeof(g_jsonBuf), pos);

      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"gares\":[");
      if (st.activeLigneIdx < (uint8_t)LigneId::COUNT) {
        uint8_t gares[20];
        uint8_t ng = ModeExplore::getGaresForLigne((LigneId)st.activeLigneIdx, gares, 20);
        for (uint8_t i = 0; i < ng; i++) {
          if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
          uint8_t gi = gares[i];
          snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"code\":", (unsigned)gi);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
          appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[gi].nomCourt);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
          appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[gi].nomAPI);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
        }
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::LIVE) {
      ModeLive::LiveTrainInfo trs[36];
      int8_t selIdx = -1;
      uint8_t fltIdx = 0;
      uint8_t cnt = ModeLive::getActiveTrains(trs, 36, &selIdx, &fltIdx);
      snprintf(tmp, sizeof(tmp),
               "{\"mode\":%u,\"selectedTrain\":%d,\"filterIdx\":%u,\"lines\":",
               (unsigned)Mode::LIVE, (int)selIdx, (unsigned)fltIdx);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      appendLinesJson(g_jsonBuf, sizeof(g_jsonBuf), pos);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"trains\":[");

      bool first = true;
      for (uint8_t i = 0; i < cnt; i++) {
        // Garde une marge de sécurité de 200 octets pour ne jamais tronquer le JSON
        if (pos + 200 >= sizeof(g_jsonBuf)) break;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        const LineColor& c = (trs[i].ligne < (uint8_t)LigneId::COUNT)
                             ? specForLigne((LigneId)trs[i].ligne).primaire
                             : LineColor{230, 0, 0};
        const char* lName = (trs[i].ligne < (uint8_t)LigneId::COUNT)
                            ? LIGNE_NOMS[trs[i].ligne] : "?";
        const char* fromN = (trs[i].gareAmont < NB_GARES) ? GARES[trs[i].gareAmont].nomCourt : "?";
        const char* toN   = (trs[i].gareAval  < NB_GARES) ? GARES[trs[i].gareAval].nomCourt  : "?";

        snprintf(tmp, sizeof(tmp),
                 "{\"idx\":%u,\"ligne\":%u,\"code\":\"%s\",\"col\":\"#%02x%02x%02x\",\"from\":",
                 (unsigned)i, (unsigned)trs[i].ligne, lName,
                 (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, fromN);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"to\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, toN);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"dest\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, trs[i].destination);
        snprintf(tmp, sizeof(tmp), ",\"delay\":%d,\"cancelled\":%s,\"hasRt\":%s}",
                 (int)trs[i].delayMin, trs[i].cancelled ? "true" : "false",
                 trs[i].hasRealtime ? "true" : "false");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::PAX) {
      snprintf(tmp, sizeof(tmp), "{\"mode\":%u,\"selectedGare\":%d,\"gares\":[",
               (unsigned)Mode::PAX, (int)ModePax::getSelectedGare());
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      bool first = true;
      for (uint8_t i = 0; i < NB_GARES; i++) {
        if (!GARES[i].pivotAPI) continue;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"pct\":%u,\"code\":",
                 (unsigned)i, (unsigned)affluencePercentForGare(GARES[i]));
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::PMR) {
      snprintf(tmp, sizeof(tmp), "{\"mode\":%u,\"selectedGare\":%d,\"gares\":[",
               (unsigned)Mode::PMR, (int)ModePmr::getSelectedGare());
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      bool first = true;
      for (uint8_t i = 0; i < NB_GARES; i++) {
        if (!GARES[i].pivotAPI) continue;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        LineColor c = colorForLHand(GARES[i].lhand);
        snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"col\":\"#%02x%02x%02x\",\"code\":",
                 (unsigned)i, (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else {
      snprintf(g_jsonBuf, sizeof(g_jsonBuf), "{\"mode\":%u}", (unsigned)cur);
    }

    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/mode_ctrl` — Route les commandes de la télécommande Web vers le mode cible sur Core 1.
   *
   * Actions supportées : `explore_ligne`, `explore_carousel`, `explore_gare`, `explore_serpentin`,
   * `live_train`, `live_filter`, `live_sync`, `pax_gare`, `pmr_gare`. Si le mode demandé diffère
   * du mode actif, déclenche aussi la bascule de mode via `g_requestedMode`.
   */
  void handleApiModeCtrlPost() {
    markWebActivity();
    String act = server->arg("action");
    if (act == "explore_ligne") {
      int idx = server->arg("idx").toInt();
      if (idx >= 0 && idx < (int)LigneId::COUNT) {
        if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
        ModeExplore::requestSelectLigne((uint8_t)idx);
        SysLog::logf(SysLog::Level::INFO, "Mode Ligne (Web) -> %s", LIGNE_NOMS[idx]);
      }
    } else if (act == "explore_carousel") {
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestStartCarousel();
      SysLog::logf(SysLog::Level::INFO, "Mode Ligne (Web) -> Carrousel AUTO (%us)",
                   (unsigned)ModeExplore::getCarouselIntervalSec());
    } else if (act == "explore_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestSelectGare((int8_t)idx);
    } else if (act == "explore_serpentin") {
      int8_t en = server->hasArg("enabled") ? (int8_t)(server->arg("enabled").toInt() ? 1 : 0) : -1;
      int8_t lp = server->hasArg("loop") ? (int8_t)(server->arg("loop").toInt() ? 1 : 0) : -1;
      int16_t ms = server->hasArg("ms") ? (int16_t)server->arg("ms").toInt() : -1;
      bool rep = server->hasArg("replay") && (server->arg("replay").toInt() != 0);
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestSetSerpentin(en, ms, rep, lp);
      SysLog::logf(SysLog::Level::INFO, "Mode Ligne Serpentin (Web) -> en=%d loop=%d ms=%d", (int)en, (int)lp, (int)ms);
    } else if (act == "live_train") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::LIVE) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSelectTrain((int8_t)idx);
    } else if (act == "live_filter") {
      int fi = server->arg("idx").toInt();
      if (fi < 0) fi = 0;
      if (fi >= 4 + (int)LigneId::COUNT) fi = 0;
      if ((Mode)g_currentMode.load() != Mode::LIVE) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSetFilterIdx((uint8_t)fi);
      SysLog::logf(SysLog::Level::INFO, "LIVE filtre (Web) -> #%d", fi);
    } else if (act == "live_sync") {
      if ((Mode)g_currentMode.load() != Mode::LIVE) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSync();
      SysLog::logf(SysLog::Level::INFO, "LIVE SYNC demande (Web)");
    } else if (act == "pax_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::PAX) g_requestedMode.store((int8_t)Mode::PAX);
      ModePax::requestSelectGare((int8_t)idx);
    } else if (act == "pmr_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::PMR) g_requestedMode.store((int8_t)Mode::PMR);
      ModePmr::requestSelectGare((int8_t)idx);
    } else {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    sendJson(200, "{\"ok\":true}");
  }

  // =========================================================================
  // Infrastructure AP+STA permanent, Portail Captif DNS & Serveur Web
  // =========================================================================

  /**
   * @brief Redirige en HTTP 302 vers le portail principal (supporte à la fois le portail captif
   *        sur l'AP `192.168.4.1` et l'accès direct LAN via IP STA ou `trainboard.local`).
   */
  void sendCaptiveRedirect() {
    String host = server->hostHeader();
    String staIp = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("");
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    if ((staIp.length() > 0 && host == staIp) || host.equalsIgnoreCase("trainboard.local")) {
      server->sendHeader("Location", "/", true);
    } else {
      // Déclenche le portail captif iOS / Android / Windows lorsqu'on se connecte à TrainBoard-Setup
      server->sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    }
    server->send(302, "text/plain", "");
  }

  /**
   * @brief Initialise (de façon idempotente) le mode dual `WIFI_AP_STA`, le point d'accès
   *        `TrainBoard-Setup` (`192.168.4.1`), le serveur DNS wildcard et toutes les routes HTTP.
   */
  void ensureApAndServer() {
    WiFi.mode(WIFI_AP_STA);
    WiFi.setSleep(false); // Désactive le modem sleep : évite les pertes de paquets/DHCP sur l'AP en mode AP+STA
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
    WiFi.softAP("TrainBoard-Setup");

    // Serveur DNS captif : répond 192.168.4.1 à toute résolution de nom ("*") reçue sur l'AP
    if (!dns) {
      DNSServer* d = new DNSServer();
      d->start(53, "*", WiFi.softAPIP());
      dns = d;
    }
    // Serveur HTTP embarqué (port 80) : portail, API REST et sondes de détection portail captif OS
    if (!server) {
      WebServer* s = new WebServer(80);
      s->on("/", HTTP_GET, sendPortalPage);
      s->on("/scan", HTTP_GET, handleScan);
      s->on("/save", HTTP_POST, handleSave);
      s->on("/api/state", HTTP_GET, handleApiState);
      s->on("/api/mode", HTTP_POST, handleApiMode);
      s->on("/api/mode_ctrl", HTTP_GET, handleApiModeCtrlGet);
      s->on("/api/mode_ctrl", HTTP_POST, handleApiModeCtrlPost);
      s->on("/api/settings", HTTP_POST, handleApiSettings);
      s->on("/api/logs", HTTP_GET, handleApiLogs);
      s->on("/api/logs/clear", HTTP_POST, handleApiLogsClear);
      s->on("/api/stations", HTTP_GET, handleApiStations);
      s->on("/api/station", HTTP_GET, handleApiStationDetail);
      s->on("/api/poll", HTTP_POST, handleApiPoll);
      s->on("/api/reboot", HTTP_POST, handleApiReboot);
      s->on("/favicon.ico", HTTP_GET, []() { server->send(204); });
      // Sondes portail captif explicites Android / iOS / Windows / Firefox
      s->on("/generate_204", HTTP_GET, sendCaptiveRedirect);
      s->on("/gen_204", HTTP_GET, sendCaptiveRedirect);
      s->on("/hotspot-detect.html", HTTP_GET, sendCaptiveRedirect);
      s->on("/library/test/success.html", HTTP_GET, sendCaptiveRedirect);
      s->on("/connecttest.txt", HTTP_GET, sendCaptiveRedirect);
      s->on("/redirect", HTTP_GET, sendCaptiveRedirect);
      s->on("/ncsi.txt", HTTP_GET, sendCaptiveRedirect);
      s->on("/canonical.html", HTTP_GET, sendCaptiveRedirect);
      s->onNotFound(sendCaptiveRedirect);
      s->begin();
      server = s;
    }
  }

  /** @brief Lance une tentative de connexion STA vers le réseau configuré tout en maintenant l'AP actif. */
  void startConnect() {
    ensureApAndServer();
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, pass);
    connectStart = millis();
    currentState = WifiManager::State::CONNECTING;
    SysLog::logf(SysLog::Level::INFO, "Connexion Wi-Fi vers %s...", ssid);
  }

  /**
   * @brief Bascule en mode portail captif autonome (AP actif, reconnexion STA en pause)
   *        et pré-lance optionnellement un scan asynchrone pour peupler immédiatement la liste Wi-Fi.
   */
  void enterPortalOnly(bool triggerScan) {
    ensureApAndServer();
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false);
    delay(50);
    if (triggerScan) {
      WiFi.scanDelete();
      WiFi.scanNetworks(true, false);
    }
    lastReconnect = millis();
    currentState = WifiManager::State::PORTAL_ACTIVE;
    SysLog::logf(SysLog::Level::WARN, "Mode AP actif (TrainBoard-Setup / %s)",
                 WiFi.softAPIP().toString().c_str());
  }
}

// ===========================================================================
// Interface publique WifiManager
// ===========================================================================
namespace WifiManager {
  /**
   * @brief Initialise le sous-système Wi-Fi au démarrage de `taskCore0Network`.
   *
   * Lit les identifiants `ssid` / `pass` en NVS (`"trainboard"`), puis démarre soit directement
   * le portail captif (`enterPortalOnly`) si aucun SSID n'est configuré, soit une connexion STA
   * (`startConnect`) en parallèle de l'AP permanent.
   */
  void begin() {
    Preferences prefs;
    prefs.begin("trainboard", true);
    String s = prefs.getString("ssid", "");
    String p = prefs.getString("pass", "");
    prefs.end();
    strlcpy(ssid, s.c_str(), sizeof(ssid));
    strlcpy(pass, p.c_str(), sizeof(pass));

    SysLog::logf(SysLog::Level::INFO, "TrainBoard demarre (AP TrainBoard-Setup / 192.168.4.1, Heap %lu Ko)",
                 (unsigned long)(ESP.getFreeHeap() / 1024));
    if (ssid[0] == '\0') {
      enterPortalOnly(true);
    } else {
      startConnect();
    }
  }

  /** @brief Retourne `true` si la machine d'états est en `CONNECTED` et la couche Wi-Fi associée. */
  bool isConnected() {
    return currentState == State::CONNECTED && WiFi.status() == WL_CONNECTED;
  }

  /** @brief Retourne `true` si le serveur Web a traité une requête dans les `WEB_ACTIVE_WINDOW_MS` dernières ms. */
  bool isWebActive() {
    return (lastWebActivityMs != 0) && (millis() - lastWebActivityMs < WEB_ACTIVE_WINDOW_MS);
  }

  /** @brief Retourne l'état courant de la machine d'états Wi-Fi. */
  State state() {
    return currentState;
  }

  /** @brief Pompe les requêtes DNS (portail captif) et HTTP du serveur Web (non bloqué par `search.ch`). */
  void handleWeb() {
    if (dns)    dns->processNextRequest();
    if (server) server->handleClient();
  }

  /**
   * @brief Exécute un pas de la machine d'états Wi-Fi STA (appelé périodiquement par `taskCore0Network`).
   *
   * - `CONNECTING` : valide l'association, publie `trainboard.local` via mDNS (`MDNS.begin`),
   *   ou bascule sur `PORTAL_ACTIVE` après `CONNECT_TIMEOUT_MS` (15 s).
   * - `CONNECTED` : surveille la liaison et relance `WiFi.reconnect()` toutes les 30 s en cas de perte.
   * - `PORTAL_ACTIVE` : retente silencieusement la connexion STA toutes les 60 s si un SSID existe
   *   et qu'aucun utilisateur n'interagit avec le portail ni ne scanne.
   */
  void loop() {
    uint32_t now = millis();
    switch (currentState) {
      case State::CONNECTING:
        if (WiFi.status() == WL_CONNECTED) {
          currentState = State::CONNECTED;
          // Démarre le répondeur mDNS une seule fois pour l'accès http://trainboard.local
          if (!mdnsStarted) {
            MDNS.end();
            if (MDNS.begin("trainboard")) {
              MDNS.addService("http", "tcp", 80);
              mdnsStarted = true;
            }
          }
          SysLog::logf(SysLog::Level::OK, "Wi-Fi connecte: %s (IP %s, %d dBm, Heap %lu Ko)",
                       ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(),
                       (unsigned long)(ESP.getFreeHeap() / 1024));
        } else if (now - connectStart > CONNECT_TIMEOUT_MS) {
          SysLog::logf(SysLog::Level::ERR, "Timeout connexion Wi-Fi (%s)", ssid);
          enterPortalOnly(true);
        }
        break;

      case State::CONNECTED:
        if (WiFi.status() != WL_CONNECTED && now - lastReconnect > RECONNECT_PERIOD_MS) {
          lastReconnect = now;
          SysLog::logf(SysLog::Level::WARN, "Wi-Fi perdu, reconnexion...");
          WiFi.reconnect();
          connectStart = now;
          currentState = State::CONNECTING;
        }
        break;

      case State::PORTAL_ACTIVE:
        // Si un SSID est connu et que personne ne manipule le portail ni ne scanne,
        // on retente discrètement la connexion toutes les 60 s (ex. après coupure routeur).
        if (ssid[0] != '\0' && !isWebActive() &&
            WiFi.scanComplete() != WIFI_SCAN_RUNNING &&
            (now - lastReconnect > PORTAL_RETRY_MS)) {
          lastReconnect = now;
          startConnect();
        }
        break;

      default:
        break;
    }
  }

  /** @brief Persiste les identifiants Wi-Fi STA dans la partition NVS (namespace `"trainboard"`). */
  void saveCredentials(const char* newSsid, const char* newPass) {
    Preferences prefs;
    prefs.begin("trainboard", false);
    prefs.putString("ssid", newSsid);
    prefs.putString("pass", newPass);
    prefs.end();
  }
}
