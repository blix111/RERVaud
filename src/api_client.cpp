#include "api_client.h"
#include "json_filter.h"
#include "colors.h"
#include "shared_state.h"
#include "stations.h"
#include "sys_log.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <string.h>
#include <strings.h>

namespace {
  // Client TLS et HTTPClient statiques réutilisés en Keep-Alive (évite ~900 ms de
  // handshake TLS à chaque gare).
  WiFiClientSecure secureClient;
  HTTPClient http;
  bool clientReady = false;

  // "2026-11-18T19:45:00+0100" -> epoch (heure locale CET/CEST via mktime)
  uint32_t parseIso(const char* s) {
    if (!s || !s[0]) return 0;
    int Y, M, D, h, m, sec;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    struct tm t = {};
    t.tm_year = Y - 1900; t.tm_mon = M - 1; t.tm_mday = D;
    t.tm_hour = h; t.tm_min = m; t.tm_sec = sec;
    t.tm_isdst = -1;
    time_t ep = mktime(&t);
    return (ep > 0) ? (uint32_t)ep : 0;
  }

  uint8_t ligneFromCode(const char* code) {
    if (!code || !code[0]) return 0xFF;
    char clean[12];
    size_t o = 0;
    for (size_t i = 0; code[i] && o + 1 < sizeof(clean); i++) {
      if (code[i] != ' ') clean[o++] = code[i];
    }
    clean[o] = '\0';
    for (uint8_t i = 0; i < (uint8_t)LigneId::COUNT; i++) {
      if (strcasecmp(clean, LIGNE_NOMS[i]) == 0) return i;
    }
    // Alias historiques S1..S9 -> R1..R9
    if ((clean[0] == 'S' || clean[0] == 's') && clean[1] >= '1' && clean[1] <= '9' && clean[2] == '\0') {
      char rCode[3] = { 'R', clean[1], '\0' };
      for (uint8_t i = 0; i < (uint8_t)LigneId::COUNT; i++) {
        if (strcasecmp(rCode, LIGNE_NOMS[i]) == 0) return i;
      }
    }
    return 0xFF;
  }

  // Résolution stricte du code de ligne RER Vaud :
  // aucun fallback générique ("R" -> R1 ou "RE" -> RE33), pour ne jamais classer
  // Nyon-St-Cergue, Morges-Bière, Vevey-Blonay, Fribourg-Thun ou des RE hors-réseau.
  uint8_t resolveLine(const char* cat, const char* num) {
    if (!cat) cat = "";
    if (!num) num = "";
    char comb[16];
    snprintf(comb, sizeof(comb), "%s%s", cat, num);

    uint8_t lg = ligneFromCode(comb);
    if (lg != 0xFF) return lg;

    lg = ligneFromCode(cat);
    if (lg != 0xFF) return lg;

    lg = ligneFromCode(num);
    if (lg != 0xFF) return lg;

    return 0xFF;
  }

  // Vérifie que la gare `gareIdx` appartient bien au tracé de la ligne `lg` (via TRONCONS[])
  bool isGareOnLine(uint8_t lg, uint8_t gareIdx) {
    for (uint8_t t = 0; t < NB_TRONCONS; t++) {
      const Troncon& tr = TRONCONS[t];
      for (uint8_t l = 0; l < tr.nbLignes; l++) {
        if ((uint8_t)tr.lignes[l].ligne == lg &&
            (tr.lignes[l].idxGareAmont == gareIdx || tr.lignes[l].idxGareAval == gareIdx)) {
          return true;
        }
      }
    }
    return false;
  }

  // Correspondance exacte d'un nom de gare CFF issu de passList vers l'index dans GARES[] (0..28)
  // Retourne -1 pour toute halte intermédiaire absente du PCB (ex. Pully, Lutry, Coppet, Genève...).
  int matchPassStationToGareIdx(const char* stName) {
    if (!stName || !stName[0]) return -1;
    size_t len = strlen(stName);

    if (strcasecmp(stName, "Le Brassus") == 0) return 0;
    if (strcasecmp(stName, "Vallorbe") == 0) return 1;
    if (strcasecmp(stName, "Puidoux") == 0 || strcasecmp(stName, "Puidoux-Chexbres") == 0) return 2;
    if (len <= 12 && strcasestr(stName, "Pal") && strcasestr(stName, "zieux")) return 3;
    if (strcasecmp(stName, "Romont") == 0 || strcasecmp(stName, "Romont FR") == 0) return 4;
    if (len <= 20 && (strcasestr(stName, "Fribourg") || strcasestr(stName, "Freiburg"))) return 5;
    if (strcasecmp(stName, "Nyon") == 0) return 6;
    if (strcasecmp(stName, "Gland") == 0) return 7;
    if (strcasecmp(stName, "Rolle") == 0) return 8;
    if (strcasecmp(stName, "Allaman") == 0) return 9;
    if (strcasecmp(stName, "Morges") == 0) return 10;
    if (strcasecmp(stName, "Renens VD") == 0 || strcasecmp(stName, "Renens") == 0) return 11;
    if (strcasecmp(stName, "Lausanne") == 0) return 12;
    if (strcasecmp(stName, "Vevey") == 0) return 13;
    if (strcasecmp(stName, "Montreux") == 0) return 14;
    if (strcasecmp(stName, "Villeneuve") == 0 || strcasecmp(stName, "Villeneuve VD") == 0) return 15;
    if (strcasecmp(stName, "Aigle") == 0) return 16;
    if (strcasecmp(stName, "Bex") == 0) return 17;
    if (strcasecmp(stName, "St-Maurice") == 0) return 18;
    if (len <= 14 && (strcasestr(stName, "Murten") || strcasestr(stName, "Morat"))) return 19;
    if (strcasecmp(stName, "Avenches") == 0) return 20;
    if (strcasecmp(stName, "Payerne") == 0) return 21;
    if (strcasecmp(stName, "Estavayer-le-Lac") == 0) return 22;
    if (strcasecmp(stName, "Kerzers") == 0) return 23;
    if (strcasecmp(stName, "Ins") == 0) return 24;
    if (len <= 11 && strcasestr(stName, "Neuch")) return 25;
    if (strcasecmp(stName, "Grandson") == 0) return 26;
    if (strcasecmp(stName, "Yverdon-les-Bains") == 0) return 27;
    if (strcasecmp(stName, "Bern") == 0) return 28; // HORS (bout de ligne S5/S52 côté Berne)
    return -1;
  }
  // Lecteur tamponné (1 Ko) pour WiFiClientSecure :
  // évite 150 000 appels virtuels read() octet par octet dans deserializeJson(),
  // accélérant le parsing streaming HTTPS d'un facteur ~10x sur ESP32-S3.
  class BufferedClientReader {
  public:
    explicit BufferedClientReader(WiFiClient& c) : client_(c), pos_(0), len_(0) {}

    int read() {
      if (pos_ >= len_) {
        if (!refill()) return -1;
      }
      return buf_[pos_++];
    }

    size_t readBytes(char* dst, size_t n) {
      size_t total = 0;
      while (total < n) {
        if (pos_ >= len_) {
          if (!refill()) break;
        }
        size_t avail = len_ - pos_;
        size_t chunk = (n - total < avail) ? (n - total) : avail;
        memcpy(dst + total, buf_ + pos_, chunk);
        pos_ += chunk;
        total += chunk;
      }
      return total;
    }

  private:
    bool refill() {
      pos_ = 0;
      len_ = 0;
      uint32_t t0 = millis();
      while (millis() - t0 < 8000) {
        int avail = client_.available();
        if (avail > 0) {
          int toRead = (avail > (int)sizeof(buf_)) ? (int)sizeof(buf_) : avail;
          int r = client_.read(buf_, toRead);
          if (r > 0) {
            len_ = (size_t)r;
            return true;
          }
        } else if (!client_.connected()) {
          return false;
        } else {
          delay(1);
        }
      }
      return false;
    }

    WiFiClient& client_;
    uint8_t buf_[1024];
    size_t pos_;
    size_t len_;
  };
}

namespace ApiClient {
  bool fetchStationTrips(const char* stationApiName,
                         LiveTrip out[], uint8_t maxOut, uint8_t* outCount) {
    *outCount = 0;
    if (WiFi.status() != WL_CONNECTED) return false;

    uint32_t tStart = millis();
    if (!clientReady) {
      secureClient.setInsecure(); // API publique en lecture seule
      secureClient.setTimeout(12);
      http.setReuse(true);        // Réutilise la session TLS entre les requêtes
      http.setTimeout(12000);
      clientReady = true;
    }

    // Encodage minimal du nom de gare (espaces)
    char station[64];
    size_t k = 0;
    for (const char* p = stationApiName; *p && k < sizeof(station) - 4; p++) {
      if (*p == ' ') { station[k++] = '%'; station[k++] = '2'; station[k++] = '0'; }
      else station[k++] = *p;
    }
    station[k] = '\0';

    // Lookback adaptatif : 10 min dans les grands nœuds chargés (Lausanne, Renens, Morges, Vevey,
    // Nyon, Fribourg, Neuchâtel) pour que `limit` ne coupe jamais avant `now` ; 25 min ailleurs
    // pour couvrir les longs tronçons (Yverdon-Renens, Vallorbe-Renens, Palézieux-Payerne...).
    uint8_t limit = g_settings.apiLimit ? g_settings.apiLimit : 22;
    if (limit < 16) limit = 16;
    if (limit > 24) limit = 24;

    bool isBusyHub = (strcasestr(stationApiName, "Lausanne") != nullptr) ||
                     (strcasestr(stationApiName, "Renens") != nullptr) ||
                     (strcasestr(stationApiName, "Morges") != nullptr) ||
                     (strcasestr(stationApiName, "Vevey") != nullptr) ||
                     (strcasestr(stationApiName, "Nyon") != nullptr) ||
                     (strcasestr(stationApiName, "Fribourg") != nullptr) ||
                     (strcasestr(stationApiName, "Neuch") != nullptr);
    int lookbackMin = isBusyHub ? 10 : 25;
    time_t lookback = time(nullptr) - lookbackMin * 60;
    struct tm tmLb;
    localtime_r(&lookback, &tmLb);
    char dtStr[28];
    snprintf(dtStr, sizeof(dtStr), "%04d-%02d-%02d%%20%02d%%3A%02d",
             tmLb.tm_year + 1900, tmLb.tm_mon + 1, tmLb.tm_mday,
             tmLb.tm_hour, tmLb.tm_min);

    char url[512];
    snprintf(url, sizeof(url),
             "https://transport.opendata.ch/v1/stationboard?station=%s&limit=%u"
             "&datetime=%s"
             "&transportations%%5B%%5D=train"
             "&fields%%5B%%5D=stationboard/name"
             "&fields%%5B%%5D=stationboard/category"
             "&fields%%5B%%5D=stationboard/number"
             "&fields%%5B%%5D=stationboard/to"
             "&fields%%5B%%5D=stationboard/stop/departure"
             "&fields%%5B%%5D=stationboard/stop/delay"
             "&fields%%5B%%5D=stationboard/passList",
             station, (unsigned)limit, dtStr);

    char shortUrl[180];
    snprintf(shortUrl, sizeof(shortUrl),
             "https://transport.opendata.ch/v1/stationboard?station=%s&limit=%u&datetime=%s",
             station, (unsigned)limit, dtStr);

    http.useHTTP10(true);
    if (!http.begin(secureClient, url)) {
      uint16_t dt = (uint16_t)(millis() - tStart);
      SysLog::setLastApiCall(stationApiName, shortUrl, -1, dt, 0, false);
      SysLog::logf(SysLog::Level::ERR, "API %s: http.begin FAIL (%ums)", stationApiName, (unsigned)dt);
      return false;
    }

    int code = http.GET();
    if (code != HTTP_CODE_OK) {
      uint16_t dt = (uint16_t)(millis() - tStart);
      SysLog::setLastApiCall(stationApiName, shortUrl, code, dt, 0, false);
      SysLog::logf(SysLog::Level::ERR, "API %s: HTTP %d (%ums)", stationApiName, code, (unsigned)dt);
      http.end();
      return false;
    }

    JsonDocument filter = buildStationboardFilter();
    JsonDocument doc;
    BufferedClientReader reader(http.getStream());
    DeserializationError err = deserializeJson(doc, reader,
                                               DeserializationOption::Filter(filter));
    http.end();
    if (err) {
      uint16_t dt = (uint16_t)(millis() - tStart);
      SysLog::setLastApiCall(stationApiName, shortUrl, code, dt, 0, false);
      SysLog::logf(SysLog::Level::ERR, "API %s: JSON %s heap=%u (%ums)",
                   stationApiName, err.c_str(), (unsigned)ESP.getFreeHeap(), (unsigned)dt);
      return false;
    }

    uint8_t n = 0;
    for (JsonObject e : doc["stationboard"].as<JsonArray>()) {
      if (n >= maxOut) break;

      const char* cat  = e["category"] | "";
      const char* num  = e["number"] | "";
      const char* to   = e["to"] | "";
      const char* name = e["name"] | "";

      uint8_t lg = resolveLine(cat, num);
      if (lg == 0xFF) continue;

      int polledGareIdx = matchPassStationToGareIdx(stationApiName);
      if (polledGareIdx >= 0 && !isGareOnLine(lg, (uint8_t)polledGareIdx)) continue;

      LiveTrip& tr = out[n];
      memset(&tr, 0, sizeof(tr));
      tr.ligne = lg;
      tr.cancelled = false;
      if (name[0]) {
        strlcpy(tr.tripName, name, sizeof(tr.tripName));
      } else {
        snprintf(tr.tripName, sizeof(tr.tripName), "%s%s", cat, num);
      }
      strlcpy(tr.destination, to, sizeof(tr.destination));

      int16_t baseDelay = (int16_t)(e["stop"]["delay"] | 0);
      uint32_t stopDep = parseIso(e["stop"]["departure"] | (const char*)nullptr);

      JsonArray passList = e["passList"].as<JsonArray>();
      if (!passList.isNull() && passList.size() > 0) {
        uint8_t pi = 0;
        for (JsonObject p : passList) {
          uint8_t curPi = pi++;
          if (tr.nbStops >= MAX_TRIP_STOPS) break;
          const char* stName = p["station"]["name"] | "";
          int gIdx = matchPassStationToGareIdx(stName);
          if (gIdx < 0 || !isGareOnLine(lg, (uint8_t)gIdx)) continue;

          // Évite les doublons consécutifs sur la même gare
          if (tr.nbStops > 0 && tr.stops[tr.nbStops - 1].gareIdx == (uint8_t)gIdx) continue;

          int16_t d = p["delay"].isNull() ? baseDelay : (int16_t)(p["delay"] | 0);
          // Sur passList[0], transport.opendata.ch met parfois l'heure serveur courante dans arrival :
          // on ignore arrival sur le 1er arrêt (et si l'arrêt à quai dépasse 15 min).
          const char* progArr = (curPi == 0) ? nullptr : (p["prognosis"]["arrival"] | (const char*)nullptr);
          const char* progDep = p["prognosis"]["departure"] | (const char*)nullptr;
          const char* rawArr  = (curPi == 0) ? nullptr : (p["arrival"] | (const char*)nullptr);
          const char* rawDep  = p["departure"] | (const char*)nullptr;

          uint32_t arr = progArr ? parseIso(progArr) : parseIso(rawArr);
          uint32_t dep = progDep ? parseIso(progDep) : parseIso(rawDep);
          if (arr > 0 && !progArr) arr = (uint32_t)((int64_t)arr + (int64_t)d * 60);
          if (dep > 0 && !progDep) dep = (uint32_t)((int64_t)dep + (int64_t)d * 60);
          if (arr > 0 && dep > 0 && (dep > arr + 900 || arr > dep + 120)) arr = 0;
          if (arr == 0 && dep == 0) continue;

          TripStop& st = tr.stops[tr.nbStops++];
          st.gareIdx = (uint8_t)gIdx;
          st.delayMin = d;
          st.arrival = arr;
          st.departure = dep;
        }
      }

      // Fallback si passList est vide : au moins l'arrêt de la gare interrogée
      if (tr.nbStops == 0 && stopDep > 0) {
        int gIdx = matchPassStationToGareIdx(stationApiName);
        if (gIdx >= 0) {
          TripStop& st = tr.stops[tr.nbStops++];
          st.gareIdx = (uint8_t)gIdx;
          st.delayMin = baseDelay;
          st.arrival = 0;
          st.departure = (uint32_t)((int64_t)stopDep + (int64_t)baseDelay * 60);
        }
      }

      if (tr.nbStops == 0) continue;

      // Garantit des horaires strictement croissants le long de la passList
      // (évite qu'un train disparaisse si un retard sur stA n'est pas encore propagé sur stB).
      for (uint8_t s = 1; s < tr.nbStops; s++) {
        uint32_t prevT = tr.stops[s - 1].departure ? tr.stops[s - 1].departure : tr.stops[s - 1].arrival;
        int16_t prevD = tr.stops[s - 1].delayMin;
        TripStop& cur = tr.stops[s];
        if (cur.arrival > 0 && cur.arrival <= prevT) {
          if (cur.delayMin < prevD) {
            cur.arrival += (uint32_t)(prevD - cur.delayMin) * 60;
            if (cur.departure > 0) cur.departure += (uint32_t)(prevD - cur.delayMin) * 60;
            cur.delayMin = prevD;
          }
          if (cur.arrival <= prevT) cur.arrival = prevT + 60;
        }
        if (cur.departure > 0 && cur.arrival > 0 && cur.departure < cur.arrival) {
          cur.departure = cur.arrival;
        }
        if (cur.departure > 0 && cur.departure <= prevT) {
          cur.departure = prevT + 60;
        }
      }

      const TripStop& first = tr.stops[0];
      const TripStop& last  = tr.stops[tr.nbStops - 1];
      tr.firstTime = (first.arrival > 0) ? first.arrival : first.departure;
      tr.lastTime  = (last.departure > 0) ? last.departure : last.arrival;
      n++;
    }

    *outCount = n;
    uint16_t dt = (uint16_t)(millis() - tStart);
    SysLog::setLastApiCall(stationApiName, shortUrl, code, dt, n, true);
    SysLog::logf(SysLog::Level::API, "%s -> HTTP %d, %u courses (%ums, heap %uKo)",
                 stationApiName, code, (unsigned)n, (unsigned)dt,
                 (unsigned)(ESP.getFreeHeap() / 1024));
    return true;
  }
}
