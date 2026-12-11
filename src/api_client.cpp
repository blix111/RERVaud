/**
 * @file api_client.cpp
 * @brief Client HTTP direct vers l'API `search.ch` et décodeur de courses temps réel RER Vaud.
 *
 * Rôle dans l'architecture (exécuté sur Core 0 dans `taskCore0Network`) :
 * 1. Construit une requête HTTP 1.0 directe vers `http://search.ch/timetable/api/stationboard.json`
 *    avec lookback temporel adaptatif (15 min à Lausanne, 18 min sur les grands hubs, 20..45 min
 *    sur les lignes régionales/Broye, jusqu'à 65 min sur Le Brassus / Vallorbe).
 * 2. Lit et filtre le flux JSON en streaming via `BufferedClientReader` (tampon 1 Ko) et
 *    `buildStationboardFilter()` (ArduinoJson `DeserializationOption::Filter`), afin de tenir
 *    confortablement dans la RAM interne de l'ESP32-S3 (0 PSRAM) avec une latence minimale.
 * 3. Identifie strictement les lignes RER Vaud (`R1..R13`, `RE33`, `S5..S52`), mappe chaque arrêt
 *    de `subsequent_stops[]` sur les 29 gares du PCB (`GARES[]`) avec son retard temps réel propre
 *    (`dep_delay`/`arr_delay`, suppression `"X"`), puis garantit des horaires strictement
 *    croissants pour une interpolation fiable sur les LEDs.
 */
#include "api_client.h"
#include "json_filter.h"
#include "colors.h"
#include "shared_state.h"
#include "stations.h"
#include "sys_log.h"
#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <string.h>
#include <strings.h>

namespace {
  // Client HTTP direct : search.ch sert l'API publique en HTTP 200 sans redirection TLS,
  // ce qui est ~6x plus rapide que HTTPS, libère ~50 Ko de heap interne et évite les
  // blocages mbedTLS/NetworkClientSecure d'Arduino-ESP32 3.1.1.
  WiFiClient tcpClient;
  HTTPClient http;

  /**
   * @brief Convertit un horodatage texte `search.ch` en timestamp Unix (secondes).
   *
   * Accepte les formats `"2026-11-30 15:28:00"` (search.ch) ou `"2026-11-30T15:28:00+0100"`.
   * Utilise `mktime()` avec `tm_isdst = -1` pour interpréter l'heure dans le fuseau local
   * suisse (CET/CEST configuré par `NtpTime`).
   *
   * @param s Chaîne horaire issue du JSON.
   * @return Timestamp Unix en secondes, ou `0` si la chaîne est vide ou invalide.
   */
  uint32_t parseIso(const char* s) {
    if (!s || !s[0]) return 0;
    int Y, M, D, h, m, sec;
    if (sscanf(s, "%d-%d-%d%*c%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    struct tm t = {};
    t.tm_year = Y - 1900; t.tm_mon = M - 1; t.tm_mday = D;
    t.tm_hour = h; t.tm_min = m; t.tm_sec = sec;
    t.tm_isdst = -1; // Laisse la libc déterminer automatiquement heure d'été / d'hiver
    time_t ep = mktime(&t);
    return (ep > 0) ? (uint32_t)ep : 0;
  }

  /**
   * @brief Décode un champ de retard renvoyé par `search.ch` (`dep_delay` / `arr_delay`).
   *
   * `search.ch` encode les retards sous forme de chaînes : `"+0"`, `"+5"`, `"-1"`, ou `"X"`
   * lorsque la course / l'arrêt est supprimé.
   *
   * @param s            Chaîne de retard brute (peut être `nullptr`).
   * @param outCancelled Optionnel : mis à `true` si la chaîne commence par `'X'` / `'x'`.
   * @return Retard entier en minutes (`0` si nul, absent ou supprimé).
   */
  int16_t parseDelayStr(const char* s, bool* outCancelled) {
    if (!s || !s[0]) return 0;
    if (s[0] == 'X' || s[0] == 'x') {
      if (outCancelled) *outCancelled = true;
      return 0;
    }
    return (int16_t)atoi(s);
  }

  /**
   * @brief Convertit un code de ligne textuel (ex. `"R 1"`, `"RE33"`, `"S40"`) en indice `LigneId`.
   *
   * Supprime les espaces éventuels, compare de façon insensible à la casse avec `LIGNE_NOMS[]`,
   * et gère la compatibilité avec les anciens codes S1..S9 renommés en R1..R9 sur le RER Vaud.
   *
   * @param code Chaîne représentant la ligne.
   * @return Indice `0..LigneId::COUNT-1`, ou `0xFF` si la ligne n'appartient pas au RER Vaud.
   */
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
    // Alias historiques S1..S9 -> R1..R9 (compatibilité horaire CFF)
    if ((clean[0] == 'S' || clean[0] == 's') && clean[1] >= '1' && clean[1] <= '9' && clean[2] == '\0') {
      char rCode[3] = { 'R', clean[1], '\0' };
      for (uint8_t i = 0; i < (uint8_t)LigneId::COUNT; i++) {
        if (strcasecmp(rCode, LIGNE_NOMS[i]) == 0) return i;
      }
    }
    return 0xFF;
  }

  /**
   * @brief Résolution stricte du code de ligne RER Vaud à partir des champs `*G` (catégorie) et `*L` (numéro).
   *
   * Teste dans l'ordre la concaténation `cat+num` (ex. `"R"+"1"` -> `"R1"`), puis `cat` seul,
   * puis `num` seul. Aucun fallback générique (`"R"` -> R1 ou `"RE"` -> RE33) n'est appliqué,
   * pour ne jamais classer par erreur des trains hors-réseau (Nyon–St-Cergue, Morges–Bière,
   * Vevey–Blonay, Fribourg–Thoune ou RE d'autres cantons).
   *
   * @param cat Catégorie CFF (`*G`).
   * @param num Numéro de ligne (`*L`).
   * @return Indice `LigneId`, ou `0xFF` si non reconnu.
   */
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

  /**
   * @brief Vérifie topologiquement que la gare `gareIdx` appartient bien au tracé de la ligne `lg`.
   *
   * Parcourt la table physique `TRONCONS[]` pour rejeter toute homonymie de code de ligne
   * (par exemple un S5 bernois ou un R étranger passant par une gare non desservie par cette ligne).
   */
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

  /**
   * @brief Associe un nom officiel de gare issu de `search.ch` (`subsequent_stops[].name`) à son indice `GARES[]` (0..28).
   *
   * Gère les variantes orthographiques et bilingues CFF (ex. `"Fribourg/Freiburg"`, `"Murten/Morat"`,
   * `"Palézieux"`, `"Neuchâtel"`, `"Renens VD"`, `"Le Day"` -> `VALL(1)` pour la jonction R4,
   * `"Bern"` / `"Gümmenen"` (racine) -> gare virtuelle `28` HORS).
   * Retourne `-1` pour toute halte intermédiaire absente du PCB (Pully, Lutry, Coppet, Genève, etc.).
   */
  int matchPassStationToGareIdx(const char* stName, bool isRootQuery = false) {
    if (!stName || !stName[0]) return -1;

    if (strcasecmp(stName, "Le Brassus") == 0) return 0;
    if (strcasecmp(stName, "Vallorbe") == 0 || strcasecmp(stName, "Le Day") == 0) return 1;
    if (strcasecmp(stName, "Puidoux") == 0 || strcasecmp(stName, "Puidoux-Chexbres") == 0) return 2;
    if (strcasecmp(stName, "Pal\xC3\xA9zieux") == 0 || strcasecmp(stName, "Palezieux") == 0) return 3;
    if (strcasecmp(stName, "Romont") == 0 || strcasecmp(stName, "Romont FR") == 0) return 4;
    if (strcasecmp(stName, "Fribourg/Freiburg") == 0 || strcasecmp(stName, "Fribourg") == 0 ||
        strcasecmp(stName, "Freiburg") == 0) return 5;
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
    if (strcasecmp(stName, "Murten/Morat") == 0 || strcasecmp(stName, "Morat") == 0 ||
        strcasecmp(stName, "Murten") == 0) return 19;
    if (strcasecmp(stName, "Avenches") == 0) return 20;
    if (strcasecmp(stName, "Payerne") == 0) return 21;
    if (strcasecmp(stName, "Estavayer-le-Lac") == 0) return 22;
    if (strcasecmp(stName, "Kerzers") == 0) return 23;
    if (strcasecmp(stName, "Ins") == 0) return 24;
    if (strcasecmp(stName, "Neuch\xC3\xA2tel") == 0 || strcasecmp(stName, "Neuchatel") == 0) return 25;
    if (strcasecmp(stName, "Grandson") == 0) return 26;
    if (strcasecmp(stName, "Yverdon-les-Bains") == 0) return 27;
    if (strcasecmp(stName, "Bern") == 0 || strcasecmp(stName, "Berne") == 0) return 28; // HORS (côté Berne)
    // Gümmenen (jonction S5/S52 juste avant Kerzers) : utilisé uniquement comme gare racine
    // de polling pour capter les trains entrants Berne -> Kerzers sur les LEDs {3,0..9}.
    if (isRootQuery && (strcasecmp(stName, "G\xC3\xBCmmenen") == 0 || strcasecmp(stName, "Gummenen") == 0)) return 28;
    return -1;
  }

  /// Indique si une chaîne de retard `search.ch` transporte une vraie donnée temps réel (non vide, non "?").
  bool isRealtimeDelayStr(const char* s) {
    if (!s || !s[0]) return false;
    while (*s == ' ') s++;
    if (!*s || *s == '?') return false;
    return true;
  }

  /**
   * @brief Adaptateur lecteur tamponné (1 Ko) sur `WiFiClient` pour `ArduinoJson::deserializeJson()`.
   *
   * Par défaut, `ArduinoJson` lit un `Stream` octet par octet en appelant `client.read()`, ce qui
   * déclenche des dizaines de milliers d'appels virtuels et de verrouillages lwIP pour une seule
   * réponse `search.ch`. En lisant le socket TCP par blocs allant jusqu'à 1024 octets dans `buf_[]`,
   * cette classe accélère le parsing streaming HTTP d'un facteur ~10x sur ESP32-S3 tout en gardant
   * une empreinte pile négligeable (1 Ko).
   */
  class BufferedClientReader {
  public:
    explicit BufferedClientReader(WiFiClient& c) : client_(c), pos_(0), len_(0) {}

    /// Lit un octet depuis le tampon interne (recharge le tampon depuis TCP si épuisé ; `-1` en fin de flux).
    int read() {
      if (pos_ >= len_) {
        if (!refill()) return -1;
      }
      return buf_[pos_++];
    }

    /// Lit jusqu'à `n` octets consécutifs (méthode attendue par le concept CustomReader d'ArduinoJson).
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
    /// Recharge `buf_[]` depuis `WiFiClient` avec attente non-bloquante (`delay(1)`) jusqu'à 8 s de timeout.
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
          return false; // Fin normale du flux HTTP 1.0 (connexion fermée par le serveur)
        } else {
          delay(1); // Laisse tourner le scheduler FreeRTOS en attendant les prochains paquets TCP
        }
      }
      return false;
    }

    WiFiClient& client_;
    uint8_t buf_[1024]; ///< Tampon de lecture bloc 1 Ko (sur pile de taskCore0Network)
    size_t pos_;        ///< Curseur de lecture courant dans `buf_`
    size_t len_;        ///< Nombre d'octets valides actuellement présents dans `buf_`
  };
}

namespace ApiClient {
  /**
   * @brief Interroge `http://search.ch/timetable/api/stationboard.json` pour une gare pivot
   *        et produit un tableau de courses `LiveTrip` exploitables par `ModeLive`.
   *
   * Étapes clés :
   * 1. Encodage URL minimal du nom de gare et calcul du lookback temporel adaptatif (15..65 min).
   * 2. Requête HTTP 1.0 sans réutilisation de socket (`useHTTP10(true)` évite le chunked transfer encoding).
   * 3. Décodage JSON filtré en streaming via `BufferedClientReader` + `buildStationboardFilter()`.
   * 4. Filtrage RER Vaud, mappage des arrêts PCB, extraction des retards/suppressions par arrêt
   *    et lissage monotone croissant des timestamps le long de chaque course.
   */
  bool fetchStationTrips(const char* stationApiName,
                         LiveTrip out[], uint8_t maxOut, uint8_t* outCount) {
    *outCount = 0;
    if (WiFi.status() != WL_CONNECTED) return false;

    uint32_t tStart = millis();
    tcpClient.stop();
    tcpClient.setTimeout(8); // secondes (API NetworkClient ESP32 v3)

    // 1) Encodage URL du nom de gare (espaces et octets UTF-8 >= 0x80 ex. "Gümmenen")
    char station[96];
    size_t k = 0;
    static const char HEX_DIGITS[] = "0123456789ABCDEF";
    for (const char* p = stationApiName; *p && k < sizeof(station) - 4; p++) {
      uint8_t c = (uint8_t)*p;
      if (c == ' ' || c >= 0x80) {
        station[k++] = '%';
        station[k++] = HEX_DIGITS[(c >> 4) & 0x0F];
        station[k++] = HEX_DIGITS[c & 0x0F];
      } else {
        station[k++] = (char)c;
      }
    }
    station[k] = '\0';

    // 2) Lookback temporel et limite adaptatifs selon la densité de la gare :
    //    - 15 min à Lausanne (nœud le plus chargé, couvre Lausanne->Puidoux ~15 min avec limit<=24).
    //    - 18 min sur les grands hubs intermédiaires (Renens, Morges, Vevey, Nyon).
    //    - 25 min à Fribourg (couvre Fribourg->Romont ~22 min pour S40/S41).
    //    - 45 min à Palézieux / Payerne (couvre Palézieux<->Payerne ~39 min pour R8/R9).
    //    - 65 min à Le Brassus / Vallorbe (couvre tout le trajet Le Brassus->Renens ~57 min).
    //    - 20 min à Gümmenen (trains entrants S5/S52 Berne->Kerzers ~5-10 min).
    //    - 35 min ailleurs (y compris Neuchâtel et Le Day).
    //    Sur les petits terminus/branches à faible cadence (Grandson, Bex, Allaman, Le Brassus,
    //    Vallorbe, Le Day, Gümmenen, Avenches, Morat, Ins), on plafonne `limit` à 10 afin d'éviter
    //    de charger 6 à 9 heures de trains futurs (divise par ~2,5 le pic RAM JSON sur ESP32-S3).
    uint8_t limit = g_settings.apiLimit ? g_settings.apiLimit : 22;
    if (limit < 16) limit = 16;
    if (limit > 24) limit = 24;

    bool isLowFreq = (strcasestr(stationApiName, "Grandson") != nullptr) ||
                     (strcasestr(stationApiName, "Brassus") != nullptr) ||
                     (strcasestr(stationApiName, "Vallorbe") != nullptr) ||
                     (strcasestr(stationApiName, "Le Day") != nullptr) ||
                     (strcasestr(stationApiName, "Bex") != nullptr) ||
                     (strcasestr(stationApiName, "Allaman") != nullptr) ||
                     (strcasestr(stationApiName, "Avenches") != nullptr) ||
                     (strcasestr(stationApiName, "Morat") != nullptr) ||
                     (strcasecmp(stationApiName, "Ins") == 0) ||
                     (strcasestr(stationApiName, "mmenen") != nullptr) ||
                     (strcasestr(stationApiName, "Estavayer") != nullptr);
    if (isLowFreq && limit > 10) limit = 10;

    int lookbackMin = 35;
    if (strcasestr(stationApiName, "Lausanne") != nullptr) {
      lookbackMin = 15;
    } else if (strcasestr(stationApiName, "Renens") != nullptr ||
               strcasestr(stationApiName, "Morges") != nullptr ||
               strcasestr(stationApiName, "Vevey") != nullptr ||
               strcasestr(stationApiName, "Nyon") != nullptr) {
      lookbackMin = 18;
    } else if (strcasestr(stationApiName, "Fribourg") != nullptr) {
      lookbackMin = 25;
    } else if (strcasestr(stationApiName, "mmenen") != nullptr) {
      lookbackMin = 20;
    } else if (strcasestr(stationApiName, "zieux") != nullptr ||
               strcasestr(stationApiName, "Payerne") != nullptr) {
      lookbackMin = 45;
    } else if (strcasestr(stationApiName, "Brassus") != nullptr ||
               strcasestr(stationApiName, "Vallorbe") != nullptr) {
      lookbackMin = 65;
    }
    time_t lookback = time(nullptr) - lookbackMin * 60;
    struct tm tmLb;
    localtime_r(&lookback, &tmLb);
    char dateStr[16], timeStr[12];
    snprintf(dateStr, sizeof(dateStr), "%04d-%02d-%02d",
             tmLb.tm_year + 1900, tmLb.tm_mon + 1, tmLb.tm_mday);
    snprintf(timeStr, sizeof(timeStr), "%02d%%3A%02d",
             tmLb.tm_hour, tmLb.tm_min);

    // 3) Construction de l'URL complète search.ch (trains uniquement, avec retards et arrêts suivants)
    char url[512];
    snprintf(url, sizeof(url),
             "http://search.ch/timetable/api/stationboard.json?stop=%s&limit=%u"
             "&date=%s&time=%s"
             "&show_delays=1&show_subsequent_stops=1&transportation_types=train",
             station, (unsigned)limit, dateStr, timeStr);

    // Version raccourcie conservée pour l'affichage diagnostic dans l'onglet Avancé du portail Web
    char shortUrl[180];
    snprintf(shortUrl, sizeof(shortUrl),
             "http://search.ch/timetable/api/stationboard.json?stop=%s&limit=%u&date=%s&time=%s",
             station, (unsigned)limit, dateStr, timeStr);

    // HTTP/1.0 sans keep-alive : force une réponse brute (non-chunked) directement lisible par ArduinoJson
    http.setReuse(false);
    http.useHTTP10(true);
    http.setConnectTimeout(5000);
    http.setTimeout(8000);
    if (!http.begin(tcpClient, url)) {
      tcpClient.stop();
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
      tcpClient.stop();
      return false;
    }

    // 4) Désérialisation JSON filtrée en streaming via le lecteur tamponné 1 Ko
    JsonDocument filter = buildStationboardFilter();
    JsonDocument doc;
    BufferedClientReader reader(http.getStream());
    DeserializationError err = deserializeJson(doc, reader,
                                               DeserializationOption::Filter(filter));
    http.end();
    tcpClient.stop();
    if (err) {
      uint16_t dt = (uint16_t)(millis() - tStart);
      SysLog::setLastApiCall(stationApiName, shortUrl, code, dt, 0, false);
      SysLog::logf(SysLog::Level::ERR, "API %s: JSON %s heap=%u (%ums)",
                   stationApiName, err.c_str(), (unsigned)ESP.getFreeHeap(), (unsigned)dt);
      return false;
    }

    // 5) Extraction des courses RER Vaud depuis `doc["connections"]`
    int polledGareIdx = matchPassStationToGareIdx(stationApiName, true);
    uint8_t n = 0;
    for (JsonObject e : doc["connections"].as<JsonArray>()) {
      if (n >= maxOut) break;

      const char* cat  = e["*G"] | "";
      const char* num  = e["*L"] | "";
      const char* zNum = e["*Z"] | "";
      const char* line = e["line"] | "";
      const char* to   = e["terminal"]["name"] | "";

      // Résolution stricte de la ligne : priorité à (*G + *L), puis secours sur `line`
      uint8_t lg = resolveLine(cat, num);
      if (lg == 0xFF && line[0]) lg = ligneFromCode(line);
      // Secours ciblé R13 : sur search.ch certains régionaux Yverdon <-> Neuchâtel arrivent
      // avec *G="R" et *L="" ; on ne les classe en R13 que si le trajet relie bien YVER(27) et NEUC(25).
      if (lg == 0xFF && strcasecmp(cat, "R") == 0 && !num[0] &&
          (polledGareIdx == 25 || polledGareIdx == 27)) {
        int otherIdx = (polledGareIdx == 25) ? 27 : 25;
        JsonArray probeStops = e["subsequent_stops"].as<JsonArray>();
        if (!probeStops.isNull()) {
          for (JsonObject ps : probeStops) {
            if (matchPassStationToGareIdx(ps["name"] | "") == otherIdx) {
              lg = (uint8_t)LigneId::R13;
              break;
            }
          }
        }
      }
      if (lg == 0xFF) continue; // Ignore IC, IR, TGV ou lignes hors RER Vaud

      // Double sécurité topologique : la gare interrogée doit exister sur le tracé PCB de la ligne
      if (polledGareIdx >= 0 && !isGareOnLine(lg, (uint8_t)polledGareIdx)) continue;

      LiveTrip& tr = out[n];
      memset(&tr, 0, sizeof(tr));
      tr.ligne = lg;
      tr.cancelled = false;
      // Utilise le n° de course unique (*Z) pour permettre la fusion multi-gares dans mergeTrip()
      if (zNum[0]) {
        strlcpy(tr.tripName, zNum, sizeof(tr.tripName));
      } else {
        snprintf(tr.tripName, sizeof(tr.tripName), "%s%s", cat, num);
      }
      strlcpy(tr.destination, to, sizeof(tr.destination));

      // Premier arrêt : la gare actuellement interrogée (horaire réel = théorique + retard).
      // Si `dep_delay` est fourni (même "+0"), on l'utilise directement sans retomber sur `arr_delay`
      // (un train arrivé à +2 mais reparti à +0 est à l'heure au départ).
      bool rootCancelled = false;
      const char* depDelayStr0 = e["dep_delay"] | (const char*)nullptr;
      const char* arrDelayStr0 = e["arr_delay"] | (const char*)nullptr;
      bool hasDepDelay0 = isRealtimeDelayStr(depDelayStr0);
      bool hasArrDelay0 = isRealtimeDelayStr(arrDelayStr0);
      bool hasRt0       = hasDepDelay0 || hasArrDelay0;
      int16_t depD0 = parseDelayStr(depDelayStr0, &rootCancelled);
      int16_t arrD0 = parseDelayStr(arrDelayStr0, &rootCancelled);
      int16_t rawBaseDelay = hasDepDelay0 ? depD0 : arrD0;
      int16_t baseDelay = (rawBaseDelay > 0) ? rawBaseDelay : 0;
      if (rootCancelled) tr.cancelled = true;

      uint32_t rawDep0 = parseIso(e["time"] | (const char*)nullptr);
      if (polledGareIdx >= 0 && rawDep0 > 0) {
        TripStop& st0 = tr.stops[tr.nbStops++];
        st0.gareIdx     = (uint8_t)polledGareIdx;
        st0.delayMin    = baseDelay;
        st0.hasRealtime = hasRt0;
        st0.cancelled   = rootCancelled;
        st0.arrival     = 0; // Inconnu à la racine : sera préservé lors de mergeTrip() si déjà connu
        st0.departure   = (uint32_t)((int64_t)rawDep0 + (int64_t)rawBaseDelay * 60);
      }

      // 6) Parcours de tous les arrêts suivants (`subsequent_stops`) :
      //    conserve uniquement les gares du PCB avec leur retard réel propre et statut temps réel.
      JsonArray subStops = e["subsequent_stops"].as<JsonArray>();
      if (!subStops.isNull() && subStops.size() > 0) {
        for (JsonObject p : subStops) {
          if (tr.nbStops >= MAX_TRIP_STOPS) break;

          bool stopCanc = false;
          const char* pArrDelayStr = p["arr_delay"] | (const char*)nullptr;
          const char* pDepDelayStr = p["dep_delay"] | (const char*)nullptr;
          bool hasPArrDelay = isRealtimeDelayStr(pArrDelayStr);
          bool hasPDepDelay = isRealtimeDelayStr(pDepDelayStr);
          bool hasPRt       = hasPArrDelay || hasPDepDelay;
          int16_t arrD = parseDelayStr(pArrDelayStr, &stopCanc);
          int16_t depD = parseDelayStr(pDepDelayStr, &stopCanc);
          uint32_t rawArrEp = parseIso(p["arr"] | (const char*)nullptr);
          uint32_t rawDepEp = parseIso(p["dep"] | (const char*)nullptr);

          // Pour un arrêt intermédiaire avec départ, on retient le retard au départ s'il est fourni
          // (un retard d'arrivée rattrapé pendant l'arrêt à quai ne doit pas marquer le train en retard).
          int16_t effDepD = hasPDepDelay ? depD : arrD;
          int16_t d = (rawDepEp > 0) ? effDepD : arrD;
          if (d < 0) d = 0;

          const char* stName = p["name"] | "";
          int gIdx = matchPassStationToGareIdx(stName, false);
          if (gIdx < 0 || !isGareOnLine(lg, (uint8_t)gIdx)) {
            continue;
          }

          // Horaires réels estimés = horaires théoriques + retard (en secondes)
          uint32_t arr = (rawArrEp > 0) ? (uint32_t)((int64_t)rawArrEp + (int64_t)arrD * 60) : 0;
          uint32_t dep = (rawDepEp > 0) ? (uint32_t)((int64_t)rawDepEp + (int64_t)effDepD * 60) : 0;
          // Écarte un horaire d'arrivée incohérent (stationnement > 15 min ou arrivée après départ > 2 min)
          if (arr > 0 && dep > 0 && (dep > arr + 900 || arr > dep + 120)) arr = 0;
          if (arr == 0 && dep == 0) continue;

          // Évite les doublons consécutifs sur la même gare (ex. arrêt racine répété ou Le Day + Vallorbe sur R3)
          if (tr.nbStops > 0 && tr.stops[tr.nbStops - 1].gareIdx == (uint8_t)gIdx) {
            TripStop& prev = tr.stops[tr.nbStops - 1];
            if (d > prev.delayMin) prev.delayMin = d;
            if (hasPRt) prev.hasRealtime = true;
            if (stopCanc) prev.cancelled = true;
            // Si Vallorbe (terminus) suit Le Day sur un même nœud VALL(1), conserve son arrivée finale
            if (strcasecmp(stName, "Vallorbe") == 0 && arr > 0 && dep == 0) {
              prev.arrival = arr;
              prev.departure = 0;
            }
            continue;
          }

          TripStop& st = tr.stops[tr.nbStops++];
          st.gareIdx     = (uint8_t)gIdx;
          st.delayMin    = d;
          st.hasRealtime = hasPRt;
          st.cancelled   = stopCanc;
          st.arrival     = arr;
          st.departure   = dep;
        }
      }

      if (tr.nbStops == 0) continue;

      // 7) Passe de cohérence temporelle : garantit des horaires strictement croissants le long de la course.
      //    Lorsqu'un retard important vient d'apparaître à la gare `s-1` mais n'a pas encore été propagé
      //    par l'API sur la gare `s`, on reporte le différentiel de retard sur `s` (sinon `tArrB <= tDepA`
      //    ferait disparaître temporairement le train pendant son trajet entre les deux gares).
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
          if (cur.arrival <= prevT) cur.arrival = prevT + 60; // Minimum 1 min de trajet entre deux gares
        }
        if (cur.departure > 0 && cur.arrival > 0 && cur.departure < cur.arrival) {
          cur.departure = cur.arrival;
        }
        if (cur.departure > 0 && cur.departure <= prevT) {
          cur.departure = prevT + 60;
        }
      }

      // Bornes temporelles globales de la course (accélèrent le pré-filtrage dans ModeLive et purgeExpiredTrips)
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
