#include "mode_live.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include "colors.h"
#include "shared_state.h"
#include "wifi_manager.h"
#include "ntp_time.h"
#include <Arduino.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <atomic>

namespace {
  // --- Trains actifs positionnés en temps réel sur leur LED correspondante ---
  struct ActiveTrainLed {
    LedRef led;
    uint8_t ligne;
    int16_t delayMin;
    bool cancelled;
    uint8_t gareAmont;
    uint8_t gareAval;
    char destination[24];
  };
  constexpr uint8_t MAX_ACTIVE_TRAIN_LEDS = 64;
  ActiveTrainLed g_trainLeds[MAX_ACTIVE_TRAIN_LEDS];
  uint8_t g_nbTrainLeds = 0;

  // Snapshot thread-safe pour l'interface Web (Core 0)
  portMUX_TYPE g_liveMux = portMUX_INITIALIZER_UNLOCKED;
  ModeLive::LiveTrainInfo g_webSnap[MAX_ACTIVE_TRAIN_LEDS];
  uint8_t g_webSnapCount = 0;

  // Sélection d'un train via l'encodeur ou le Web (-1 = aucune sélection, vue globale)
  int8_t g_selectedTrainIdx = -1;
  uint32_t g_lastEncoderMs = 0;
  constexpr uint32_t SELECTION_TIMEOUT_MS = 10000;

  std::atomic<int8_t> g_webReqTrain{-2};  // -2 = aucun, -1 = vue globale, >=0 = train idx
  std::atomic<int8_t> g_webReqFilter{-1}; // -1 = aucun, 0..17 = g_filterIdx
  std::atomic<bool>   g_webReqSync{false};

  // Copie locale thread-safe des courses réelles (passList)
  LiveTrip g_localTrips[MAX_LIVE_TRIPS];
  uint8_t g_localNbTrips = 0;

  uint32_t lastRefresh = 0;
  uint32_t lastClockMin = 0xFFFFFFFF;

  // Bannière défilante "VUE LIVE" à l'entrée du mode puis affichage de l'heure
  bool bannerActive = true;
  uint32_t bannerUntil = 0;
  constexpr uint32_t BANNER_DURATION_MS = 3400;

  // Filtrage par famille / ligne (maintien Nav2 + rotation encodeur) :
  //   0 = TOUS, 1 = ALLR, 2 = ALRE, 3 = ALLS, 4..17 = R1..S52
  constexpr uint8_t NB_FILTER_MODES = 4 + (uint8_t)LigneId::COUNT;
  uint8_t g_filterIdx = 0;
  bool g_filterBannerActive = false;
  uint32_t g_filterBannerUntil = 0;
  constexpr uint32_t FILTER_BANNER_DURATION_MS = 2000;

  bool matchesFilter(uint8_t ligne) {
    if (g_filterIdx == 0) return true; // TOUS
    if (g_filterIdx == 1) return ligne <= (uint8_t)LigneId::R13; // ALLR (R1..R13)
    if (g_filterIdx == 2) return ligne == (uint8_t)LigneId::RE33; // ALRE (RE33)
    if (g_filterIdx == 3) return ligne >= (uint8_t)LigneId::S5 && ligne < (uint8_t)LigneId::COUNT; // ALLS (S5..S52)
    return ligne == (uint8_t)(g_filterIdx - 4);
  }

  const char* filterLabel(uint8_t idx) {
    switch (idx) {
      case 0: return "TOUS";
      case 1: return "ALLR";
      case 2: return "ALRE";
      case 3: return "ALLS";
      default: {
        uint8_t li = idx - 4;
        return (li < (uint8_t)LigneId::COUNT) ? LIGNE_NOMS[li] : "TOUS";
      }
    }
  }

  // Chaînes de gares par ligne (utilisées uniquement si un train direct saute des gares intermédiaires)
  struct LineChain {
    uint8_t ligne;
    uint8_t gares[14];
    uint8_t len;
  };

  const LineChain LINE_CHAINS[] = {
    { (uint8_t)LigneId::R1,   {26, 27, 11, 12, 13, 14, 15, 16, 17, 18}, 10 },
    { (uint8_t)LigneId::R2,   {26, 27, 11, 12, 13, 14, 15, 16, 17, 18}, 10 },
    { (uint8_t)LigneId::R3,   {1, 11, 12, 13}, 4 },
    { (uint8_t)LigneId::R4,   {0, 1, 11, 12, 13}, 5 },
    { (uint8_t)LigneId::R7,   {3, 2, 13}, 3 },
    { (uint8_t)LigneId::R8,   {9, 10, 11, 12, 2, 3, 21}, 7 },
    { (uint8_t)LigneId::R9,   {9, 10, 11, 12, 2, 3, 21, 20, 19}, 9 },
    { (uint8_t)LigneId::R13,  {27, 26, 25}, 3 },
    { (uint8_t)LigneId::RE33, {6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}, 13 },
    { (uint8_t)LigneId::S5,   {25, 24, 23, 28}, 4 },
    { (uint8_t)LigneId::S5,   {20, 19, 23, 28}, 4 },
    { (uint8_t)LigneId::S30,  {27, 22, 21}, 3 },
    { (uint8_t)LigneId::S30,  {27, 5}, 2 },
    { (uint8_t)LigneId::S40,  {12, 2, 3, 4, 5}, 5 },
    { (uint8_t)LigneId::S41,  {12, 2, 3, 4, 5}, 5 },
    { (uint8_t)LigneId::S52,  {21, 20, 19, 23, 28}, 5 },
    { (uint8_t)LigneId::S52,  {24, 23, 28}, 3 },
  };
  constexpr uint8_t NB_CHAINS = sizeof(LINE_CHAINS) / sizeof(LINE_CHAINS[0]);

  // Récupère la séquence ordonnée des LEDs physiques reliant directement gareA -> gareB
  uint8_t getOrderedSegmentLeds(uint8_t gareA, uint8_t gareB, LedRef out[], uint8_t maxLeds) {
    uint8_t n = 0;

    // Cas particulier : PALE(3) <-> PAYE(21) :
    // Bus 0 idx 46 (jonction juste après PALE), puis Bus 0 idx 90..78 (décroissant), puis Bus 2 idx 10 (avant PAYE)
    if ((gareA == 3 && gareB == 21) || (gareA == 21 && gareB == 3)) {
      // 1) Jonction Bus 0 idx 46 juste après PALE
      for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
        if (TRONCONS[t].led.bus != 0 || TRONCONS[t].led.index != 46) continue;
        for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
          uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
          uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
          if ((a == 3 && v == 21) || (a == 21 && v == 3)) {
            out[n++] = TRONCONS[t].led;
            break;
          }
        }
      }
      // 2) Bus 0 en ordre décroissant (90 -> 78)
      for (int t = (int)NB_TRONCONS - 1; t >= 0 && n < maxLeds; t--) {
        if (TRONCONS[t].led.bus != 0 || TRONCONS[t].led.index == 46) continue;
        for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
          uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
          uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
          if ((a == 3 && v == 21) || (a == 21 && v == 3)) {
            out[n++] = TRONCONS[t].led;
            break;
          }
        }
      }
      // 3) Bus 2 (index 10, juste avant PAYE)
      for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
        if (TRONCONS[t].led.bus != 2) continue;
        for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
          uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
          uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
          if ((a == 3 && v == 21) || (a == 21 && v == 3)) {
            out[n++] = TRONCONS[t].led;
            break;
          }
        }
      }
      if (gareA == 21) {
        for (uint8_t i = 0; i < n / 2; i++) {
          LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
        }
      }
      return n;
    }

    // Cas particulier : YVER(27) <-> RENE(11) s'étend sur Bus 3 (40..52), Bus 0 (22..30), Bus 1 (18)
    if ((gareA == 27 && gareB == 11) || (gareA == 11 && gareB == 27)) {
      const uint8_t busOrder[3] = {3, 0, 1};
      for (uint8_t b = 0; b < 3; b++) {
        for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
          if (TRONCONS[t].led.bus != busOrder[b]) continue;
          for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
            uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
            uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
            if ((a == 27 && v == 11) || (a == 11 && v == 27)) {
              out[n++] = TRONCONS[t].led;
              break;
            }
          }
        }
      }
      if (gareA == 11) {
        for (uint8_t i = 0; i < n / 2; i++) {
          LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
        }
      }
      return n;
    }

    // Cas particulier : KERZ(23) ({3,10}) <-> HORS(28) ({3,249} virtuel côté Berne) :
    // LEDs physiques {3,9} (juste après Kerzers) -> {3,0} (bord PCB vers Berne)
    if ((gareA == 23 && gareB == 28) || (gareA == 28 && gareB == 23)) {
      for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
        for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
          uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
          uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
          if ((a == 23 && v == 28) || (a == 28 && v == 23)) {
            out[n++] = TRONCONS[t].led;
            break;
          }
        }
      }
      // Dans TRONCONS[], les index sont 0..9 : 0 est côté HORS/Berne, 9 est juste après KERZ(10)
      if (gareA == 23) {
        for (uint8_t i = 0; i < n / 2; i++) {
          LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
        }
      }
      return n;
    }

    for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
      for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
        uint8_t a = TRONCONS[t].lignes[l].idxGareAmont;
        uint8_t v = TRONCONS[t].lignes[l].idxGareAval;
        if ((a == gareA && v == gareB) || (a == gareB && v == gareA)) {
          out[n++] = TRONCONS[t].led;
          break;
        }
      }
    }
    if (n <= 1) return n;

    bool reverse = false;
    LedRef ledA = GARES[gareA].led;
    LedRef ledB = GARES[gareB].led;
    if (out[0].bus == ledA.bus && out[n - 1].bus == ledA.bus) {
      int d0 = abs((int)out[0].index - (int)ledA.index);
      int d1 = abs((int)out[n - 1].index - (int)ledA.index);
      if (d0 > d1) reverse = true;
    } else if (out[n - 1].bus == ledA.bus && abs((int)out[n - 1].index - (int)ledA.index) <= 4) {
      reverse = true;
    } else if (out[0].bus == ledB.bus && abs((int)out[0].index - (int)ledB.index) <= 4) {
      reverse = true;
    } else if (gareA == 13 && gareB == 2) {
      reverse = true;
    }

    if (reverse) {
      for (uint8_t i = 0; i < n / 2; i++) {
        LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
      }
    }
    return n;
  }

  // Récupère les LEDs entre gareA et gareB, y compris si le train saute une ou plusieurs
  // gares intermédiaires du PCB (ex. RE33 direct Nyon -> Morges).
  uint8_t getPathLeds(uint8_t ligne, uint8_t gareA, uint8_t gareB, LedRef out[], uint8_t maxLeds) {
    uint8_t n = getOrderedSegmentLeds(gareA, gareB, out, maxLeds);
    if (n > 0) return n;

    for (uint8_t c = 0; c < NB_CHAINS; c++) {
      const LineChain& ch = LINE_CHAINS[c];
      if (ch.ligne != ligne) continue;
      int posA = -1, posB = -1;
      for (uint8_t k = 0; k < ch.len; k++) {
        if (ch.gares[k] == gareA) posA = k;
        if (ch.gares[k] == gareB) posB = k;
      }
      if (posA < 0 || posB < 0 || posA == posB) continue;

      int step = (posB > posA) ? 1 : -1;
      for (int p = posA; p != posB && n < maxLeds; p += step) {
        uint8_t u = ch.gares[p];
        uint8_t v = ch.gares[p + step];
        LedRef sub[32];
        uint8_t sn = getOrderedSegmentLeds(u, v, sub, 32);
        for (uint8_t i = 0; i < sn && n < maxLeds; i++) {
          out[n++] = sub[i];
        }
        // Ajoute aussi la LED de la gare intermédiaire traversée sans arrêt
        if (p + step != posB && GARES[v].pivotAPI && n < maxLeds) {
          out[n++] = GARES[v].led;
        }
      }
      return n;
    }
    return 0;
  }

  void addActiveTrainLed(LedRef led, uint8_t ligne, int16_t delayMin, bool cancelled,
                         uint8_t gareAmont, uint8_t gareAval, const char* destination) {
    if (!matchesFilter(ligne)) return;
    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      if (g_trainLeds[i].led.bus == led.bus &&
          g_trainLeds[i].led.index == led.index &&
          g_trainLeds[i].ligne == ligne) {
        if (delayMin > g_trainLeds[i].delayMin) g_trainLeds[i].delayMin = delayMin;
        return;
      }
    }
    if (g_nbTrainLeds < MAX_ACTIVE_TRAIN_LEDS) {
      ActiveTrainLed& dst = g_trainLeds[g_nbTrainLeds++];
      dst.led = led;
      dst.ligne = ligne;
      dst.delayMin = delayMin;
      dst.cancelled = cancelled;
      dst.gareAmont = gareAmont;
      dst.gareAval = gareAval;
      strlcpy(dst.destination, destination ? destination : "", sizeof(dst.destination));
    }
  }

  void computeTrainPositions(uint32_t now) {
    g_nbTrainLeds = 0;
    if (now == 0) return;

    uint32_t winSec = g_settings.stationWindowSec ? g_settings.stationWindowSec : 35;
    LedRef pathLeds[64];

    for (uint8_t t = 0; t < g_localNbTrips; t++) {
      const LiveTrip& tr = g_localTrips[t];
      if (!matchesFilter(tr.ligne) || tr.nbStops == 0) continue;
      if (now + winSec < tr.firstTime || now > tr.lastTime + winSec) continue;

      for (uint8_t s = 0; s < tr.nbStops; s++) {
        const TripStop& stA = tr.stops[s];
        uint32_t tArrA = (stA.arrival > 0) ? stA.arrival : stA.departure;
        uint32_t tDepA = (stA.departure > 0) ? stA.departure : stA.arrival;

        // 1) Train à quai dans la gare stA (de arrival - winSec jusqu'à departure + winSec)
        uint32_t tIn  = (tArrA > winSec) ? (tArrA - winSec) : 0;
        uint32_t tOut = tDepA + winSec;
        if (now >= tIn && now <= tOut) {
          if (stA.gareIdx < NB_GARES && GARES[stA.gareIdx].pivotAPI) {
            addActiveTrainLed(GARES[stA.gareIdx].led, tr.ligne, stA.delayMin, tr.cancelled,
                              stA.gareIdx, stA.gareIdx, tr.destination);
          }
          break;
        }

        // 2) Train en circulation entre stA (départ réel) et stB (arrivée réelle)
        if (s + 1 < tr.nbStops) {
          const TripStop& stB = tr.stops[s + 1];
          uint32_t tArrB = (stB.arrival > 0) ? stB.arrival : stB.departure;
          if (tDepA > 0 && tArrB > tDepA && now > tOut && now + winSec < tArrB) {
            uint8_t nbLeds = getPathLeds(tr.ligne, stA.gareIdx, stB.gareIdx, pathLeds, 64);
            if (nbLeds > 0) {
              uint32_t startT = tOut;
              uint32_t endT   = (tArrB > winSec) ? (tArrB - winSec) : tArrB;
              if (endT <= startT) {
                startT = tDepA;
                endT   = tArrB;
              }
              uint32_t totalDur = endT - startT;
              uint32_t elapsed  = (now > startT) ? (now - startT) : 0;
              uint8_t ledIdx = (totalDur > 0) ? (uint8_t)((elapsed * nbLeds) / totalDur) : 0;
              if (ledIdx >= nbLeds) ledIdx = nbLeds - 1;
              int16_t segDelay = (stA.delayMin > stB.delayMin) ? stA.delayMin : stB.delayMin;
              addActiveTrainLed(pathLeds[ledIdx], tr.ligne, segDelay, tr.cancelled,
                                stA.gareIdx, stB.gareIdx, tr.destination);
            }
            break;
          }
        }
      }
    }

    if (g_selectedTrainIdx >= (int8_t)g_nbTrainLeds) {
      g_selectedTrainIdx = (g_nbTrainLeds > 0) ? (int8_t)(g_nbTrainLeds - 1) : -1;
    }

    portENTER_CRITICAL(&g_liveMux);
    g_webSnapCount = g_nbTrainLeds;
    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      g_webSnap[i].ligne     = g_trainLeds[i].ligne;
      g_webSnap[i].gareAmont = g_trainLeds[i].gareAmont;
      g_webSnap[i].gareAval  = g_trainLeds[i].gareAval;
      g_webSnap[i].delayMin  = g_trainLeds[i].delayMin;
      g_webSnap[i].cancelled = g_trainLeds[i].cancelled;
      strlcpy(g_webSnap[i].destination, g_trainLeds[i].destination, sizeof(g_webSnap[i].destination));
    }
    portEXIT_CRITICAL(&g_liveMux);
  }

  void refreshData() {
    uint32_t now = NtpTime::isSynced() ? (uint32_t)NtpTime::now() : 0;

    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      g_localNbTrips = g_sharedData.nbTrips;
      if (g_localNbTrips > MAX_LIVE_TRIPS) g_localNbTrips = MAX_LIVE_TRIPS;
      if (g_localNbTrips > 0) {
        memcpy(g_localTrips, g_sharedData.trips, g_localNbTrips * sizeof(LiveTrip));
      }
      xSemaphoreGive(g_dataMutex);
    }

    computeTrainPositions(now);
  }

  // Couleur fixe selon le retard du train :
  //   - <= 0 min (à l'heure) : Vert (0, 230, 0)
  //   - 1 à 2 min de retard  : Jaune/Ambre (255, 180, 0)
  //   - 3 à 4 min de retard  : Orange vif (255, 65, 0)
  //   - >= 5 min ou supprimé : Rouge (255, 0, 0)
  LineColor colorForDelay(int16_t delayMin, bool cancelled) {
    if (cancelled || delayMin >= 5) return LineColor{255, 0, 0};
    if (delayMin >= 3)              return LineColor{255, 65, 0};
    if (delayMin >= 1)              return LineColor{255, 180, 0};
    return LineColor{0, 230, 0};
  }

  void normalizeAscii14Seg(const char* in, char* out, size_t maxOut) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < maxOut; i++) {
      uint8_t c = (uint8_t)in[i];
      if (c == 0xC3 && in[i + 1]) {
        uint8_t n = (uint8_t)in[++i];
        if (n >= 0x80 && n <= 0x86) out[o++] = 'A';
        else if (n == 0x87)         out[o++] = 'C';
        else if (n >= 0x88 && n <= 0x8B) out[o++] = 'E';
        else if (n >= 0x8C && n <= 0x8F) out[o++] = 'I';
        else if (n >= 0x92 && n <= 0x96) out[o++] = 'O';
        else if (n >= 0x99 && n <= 0x9C) out[o++] = 'U';
        else if (n >= 0xA0 && n <= 0xA6) out[o++] = 'A';
        else if (n == 0xA7)         out[o++] = 'C';
        else if (n >= 0xA8 && n <= 0xAB) out[o++] = 'E';
        else if (n >= 0xAC && n <= 0xAF) out[o++] = 'I';
        else if (n >= 0xB2 && n <= 0xB6) out[o++] = 'O';
        else if (n >= 0xB9 && n <= 0xBC) out[o++] = 'U';
      } else if (c < 0x80) {
        out[o++] = (char)toupper(c);
      }
    }
    out[o] = '\0';
  }

  void showClock() {
    if (!NtpTime::isSynced()) return;
    time_t t = NtpTime::now();
    struct tm tmS;
    localtime_r(&t, &tmS);
    char buf[5];
    snprintf(buf, sizeof(buf), "%02d%02d", tmS.tm_hour, tmS.tm_min);
    DisplayDriver::showText(buf);
    lastClockMin = tmS.tm_hour * 60 + tmS.tm_min;
  }

  void showSelectedTrainBanner() {
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;
    if (g_nbTrainLeds == 0 || g_selectedTrainIdx < 0) {
      DisplayDriver::showScrolling("AUCUN TRAIN", speed);
      return;
    }
    const ActiveTrainLed& tr = g_trainLeds[g_selectedTrainIdx];
    const char* nom = LIGNE_NOMS[tr.ligne];
    char termAscii[24];
    normalizeAscii14Seg(tr.destination[0] ? tr.destination : GARES[tr.gareAval].nomCourt,
                        termAscii, sizeof(termAscii));

    char buf[56];
    if (tr.cancelled) {
      snprintf(buf, sizeof(buf), "%s %s SUPPR", nom, termAscii);
    } else if (tr.delayMin > 0) {
      snprintf(buf, sizeof(buf), "%s %s +%dMIN", nom, termAscii, (int)tr.delayMin);
    } else {
      snprintf(buf, sizeof(buf), "%s %s +0MIN", nom, termAscii);
    }
    DisplayDriver::showScrolling(buf, speed);
  }

  void paintRealtimeTrains(uint32_t nowMs) {
    LedDriver::clearAll();

    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      const ActiveTrainLed& tr = g_trainLeds[i];
      LineColor c = colorForDelay(tr.delayMin, tr.cancelled);

      if (g_selectedTrainIdx >= 0 && (uint8_t)g_selectedTrainIdx == i) {
        bool whitePhase = ((nowMs / 200) % 2) == 0;
        if (whitePhase) {
          LedDriver::setPixel(tr.led.bus, tr.led.index, 255, 255, 255);
        } else {
          LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
        }
      } else {
        LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
      }
    }

    LedDriver::showAll();
  }
}

namespace ModeLive {
  void begin(bool trainMode) {
    (void)trainMode;
    lastRefresh = 0;
    lastClockMin = 0xFFFFFFFF;
    g_selectedTrainIdx = -1;
    g_lastEncoderMs = 0;
    g_filterIdx = 0;
    g_liveFilterIdx.store(0);
    g_filterBannerActive = false;
    g_filterBannerUntil = 0;

    bannerActive = true;
    bannerUntil = millis() + BANNER_DURATION_MS;
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;
    DisplayDriver::showScrolling("VUE LIVE", speed);

    refreshData();
    paintRealtimeTrains(millis());
  }

  void render() {
    uint32_t now = millis();

    if (now - lastRefresh >= 400) {
      lastRefresh = now;
      refreshData();
    }

    // Demandes thread-safe depuis l'interface Web (appliquées sur Core 1)
    if (g_webReqSync.exchange(false)) {
      handleEncoderButton();
    }
    int8_t reqF = g_webReqFilter.exchange(-1);
    if (reqF >= 0 && reqF < (int8_t)NB_FILTER_MODES) {
      g_filterIdx = (uint8_t)reqF;
      g_liveFilterIdx.store(g_filterIdx);
      g_selectedTrainIdx = -1;
      bannerActive = false;
      g_filterBannerActive = true;
      g_filterBannerUntil = now + FILTER_BANNER_DURATION_MS;
      DisplayDriver::showText(filterLabel(g_filterIdx));
      uint32_t tNow = NtpTime::isSynced() ? (uint32_t)NtpTime::now() : 0;
      computeTrainPositions(tNow);
      paintRealtimeTrains(now);
    }
    int8_t reqT = g_webReqTrain.exchange(-2);
    if (reqT != -2) {
      bannerActive = false;
      g_filterBannerActive = false;
      if (reqT < 0) {
        g_selectedTrainIdx = -1;
        lastClockMin = 0xFFFFFFFF;
        if (NtpTime::isSynced()) showClock();
      } else if (reqT < (int8_t)g_nbTrainLeds) {
        g_selectedTrainIdx = reqT;
        g_lastEncoderMs = now + 15000; // reste sélectionné ~25s depuis le Web
        showSelectedTrainBanner();
      }
      paintRealtimeTrains(now);
    }

    // Désélection automatique après 10s sans tourner l'encodeur -> retour à l'heure
    if (g_selectedTrainIdx >= 0 && (int32_t)(now - g_lastEncoderMs) >= (int32_t)SELECTION_TIMEOUT_MS) {
      g_selectedTrainIdx = -1;
      lastClockMin = 0xFFFFFFFF;
      if (NtpTime::isSynced()) {
        showClock();
      } else {
        DisplayDriver::showScrolling("VUE LIVE", g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220);
      }
    }

    if (g_selectedTrainIdx < 0) {
      if (g_filterBannerActive) {
        if (now >= g_filterBannerUntil) {
          g_filterBannerActive = false;
          lastClockMin = 0xFFFFFFFF;
          if (NtpTime::isSynced()) {
            showClock();
          } else {
            DisplayDriver::showScrolling("VUE LIVE", g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220);
          }
        }
      } else if (bannerActive) {
        if (now >= bannerUntil && NtpTime::isSynced()) {
          bannerActive = false;
          showClock();
        }
      } else if (NtpTime::isSynced()) {
        time_t t = NtpTime::now();
        struct tm tmS;
        localtime_r(&t, &tmS);
        if ((uint32_t)(tmS.tm_hour * 60 + tmS.tm_min) != lastClockMin) {
          showClock();
        }
      }
    }

    static uint32_t lastPaint = 0;
    if (now - lastPaint >= 50) {
      lastPaint = now;
      paintRealtimeTrains(now);
    }

    DisplayDriver::update();
  }

  void handleEncoderDelta(int delta) {
    g_lastEncoderMs = millis();
    bannerActive = false;
    g_filterBannerActive = false;

    if (g_nbTrainLeds == 0) {
      g_selectedTrainIdx = -1;
      showSelectedTrainBanner();
      return;
    }

    int next;
    if (g_selectedTrainIdx < 0) {
      next = (delta >= 0) ? 0 : ((int)g_nbTrainLeds - 1);
    } else {
      next = (int)g_selectedTrainIdx + delta;
    }
    next = ((next % (int)g_nbTrainLeds) + (int)g_nbTrainLeds) % (int)g_nbTrainLeds;
    g_selectedTrainIdx = (int8_t)next;

    showSelectedTrainBanner();
    paintRealtimeTrains(millis());
  }

  void handleFilterDelta(int delta) {
    if (delta == 0) return;
    int next = ((int)g_filterIdx + delta) % (int)NB_FILTER_MODES;
    if (next < 0) next += (int)NB_FILTER_MODES;
    g_filterIdx = (uint8_t)next;
    // Informe immédiatement Core 0 pour cibler le polling continu sur les gares de ce filtre
    g_liveFilterIdx.store(g_filterIdx);

    g_selectedTrainIdx = -1;
    bannerActive = false;
    g_filterBannerActive = true;
    g_filterBannerUntil = millis() + FILTER_BANNER_DURATION_MS;
    DisplayDriver::showText(filterLabel(g_filterIdx));

    uint32_t now = NtpTime::isSynced() ? (uint32_t)NtpTime::now() : 0;
    computeTrainPositions(now);
    paintRealtimeTrains(millis());
  }

  void handleEncoderButton() {
    // Clic court sur l'encodeur :
    // - quitte la sélection d'un train si active
    // - force immédiatement un re-poll rapide (Core 0) de toutes les gares du filtre actif
    //   et recalcule aussitôt les positions temps réel.
    g_selectedTrainIdx = -1;
    bannerActive = false;
    g_forcePollGare.store(99);

    g_filterBannerActive = true;
    g_filterBannerUntil = millis() + 1200;
    DisplayDriver::showText("SYNC");

    refreshData();
    paintRealtimeTrains(millis());
  }

  uint8_t getActiveTrains(LiveTrainInfo out[], uint8_t maxOut,
                          int8_t* outSelectedIdx, uint8_t* outFilterIdx) {
    uint8_t cnt = 0;
    portENTER_CRITICAL(&g_liveMux);
    cnt = (g_webSnapCount < maxOut) ? g_webSnapCount : maxOut;
    for (uint8_t i = 0; i < cnt; i++) out[i] = g_webSnap[i];
    portEXIT_CRITICAL(&g_liveMux);
    if (outSelectedIdx) *outSelectedIdx = g_selectedTrainIdx;
    if (outFilterIdx)   *outFilterIdx   = g_filterIdx;
    return cnt;
  }

  void requestSelectTrain(int8_t idx) {
    g_webReqTrain.store(idx);
  }

  void requestSetFilterIdx(uint8_t idx) {
    if (idx < NB_FILTER_MODES) g_webReqFilter.store((int8_t)idx);
  }

  void requestSync() {
    g_webReqSync.store(true);
  }
}
