#include <Arduino.h>
#include "wifi_manager.h"
#include "ntp_time.h"
#include "shared_state.h"
#include "api_client.h"
#include "stations.h"
#include "sys_log.h"
#include <string.h>
#include <strings.h>

namespace {
  // Gares pivots stratégiques à poller selon le filtre LIVE actif.
  // Grâce à passList, il suffit d'interroger les terminus et grands nœuds d'une ligne
  // pour obtenir l'itinéraire complet (horaires réels d'arrivée/départ + retards) sur tous les tronçons.
  uint8_t getPollStationsForFilter(uint8_t filterIdx, uint8_t out[], uint8_t maxOut) {
    auto copyList = [&](const uint8_t* src, uint8_t len) -> uint8_t {
      uint8_t n = (len < maxOut) ? len : maxOut;
      memcpy(out, src, n);
      return n;
    };

    switch (filterIdx) {
      case 0: { // TOUS : 13 gares stratégiques couvrant les 14 lignes dans les 2 sens
        static const uint8_t list[] = { 12, 11, 6, 13, 18, 27, 1, 3, 21, 23, 25, 5, 10 };
        return copyList(list, sizeof(list));
      }
      case 1: { // ALLR (R1..R13)
        static const uint8_t list[] = { 12, 11, 27, 26, 1, 0, 9, 13, 18, 3, 19, 25 };
        return copyList(list, sizeof(list));
      }
      case 2: { // ALRE (RE33)
        static const uint8_t list[] = { 6, 10, 12, 13, 16, 18 };
        return copyList(list, sizeof(list));
      }
      case 3: { // ALLS (S5, S30, S40, S41, S52)
        static const uint8_t list[] = { 25, 23, 21, 27, 2, 5 };
        return copyList(list, sizeof(list));
      }
      default: break;
    }

    uint8_t lg = filterIdx - 4;
    switch ((LigneId)lg) {
      case LigneId::R1:   { static const uint8_t l[] = { 26, 27, 12, 13, 16, 18 }; return copyList(l, sizeof(l)); }
      case LigneId::R2:   { static const uint8_t l[] = { 27, 12, 13, 16, 17 };     return copyList(l, sizeof(l)); }
      case LigneId::R3:   { static const uint8_t l[] = { 1, 11, 12, 13 };          return copyList(l, sizeof(l)); }
      case LigneId::R4:   { static const uint8_t l[] = { 0, 1, 11, 12, 13 };       return copyList(l, sizeof(l)); }
      case LigneId::R7:   { static const uint8_t l[] = { 2, 13 };                  return copyList(l, sizeof(l)); }
      case LigneId::R8:   { static const uint8_t l[] = { 9, 12, 3, 21, 20 };       return copyList(l, sizeof(l)); }
      case LigneId::R9:   { static const uint8_t l[] = { 9, 12, 3, 21, 19 };       return copyList(l, sizeof(l)); }
      case LigneId::R13:  { static const uint8_t l[] = { 27, 25 };                 return copyList(l, sizeof(l)); }
      case LigneId::RE33: { static const uint8_t l[] = { 6, 10, 12, 13, 16, 18 };  return copyList(l, sizeof(l)); }
      case LigneId::S5:   { static const uint8_t l[] = { 25, 20, 23 };             return copyList(l, sizeof(l)); }
      case LigneId::S30:  { static const uint8_t l[] = { 27, 21, 5 };              return copyList(l, sizeof(l)); }
      case LigneId::S40:
      case LigneId::S41:  { static const uint8_t l[] = { 2, 3, 5 };                return copyList(l, sizeof(l)); }
      case LigneId::S52:  { static const uint8_t l[] = { 21, 24, 23 };             return copyList(l, sizeof(l)); }
      default: {
        static const uint8_t l[] = { 12, 11, 6, 13, 18, 27 };
        return copyList(l, sizeof(l));
      }
    }
  }

  // Fusionne une course fraîchement reçue dans g_sharedData.trips[] :
  // - si la même course (ligne + tripName) existe déjà, conserve ses arrêts antérieurs déjà passés
  //   et met à jour les horaires/retards des arrêts communs et suivants.
  void mergeTrip(const LiveTrip& in, uint32_t now) {
    if (in.nbStops == 0) return;

    int matchIdx = -1;
    for (uint8_t i = 0; i < g_sharedData.nbTrips; i++) {
      const LiveTrip& cur = g_sharedData.trips[i];
      if (cur.ligne == in.ligne &&
          strcasecmp(cur.tripName, in.tripName) == 0 &&
          labs((long)cur.firstTime - (long)in.firstTime) < 5400) {
        matchIdx = i;
        break;
      }
    }

    if (matchIdx < 0) {
      if (g_sharedData.nbTrips < MAX_LIVE_TRIPS) {
        g_sharedData.trips[g_sharedData.nbTrips++] = in;
      } else {
        // Table pleine : remplace la course dont le dernier horaire est le plus lointain dans le futur
        int victim = -1;
        uint32_t maxLast = in.lastTime;
        for (uint8_t i = 0; i < g_sharedData.nbTrips; i++) {
          if (g_sharedData.trips[i].lastTime > maxLast && g_sharedData.trips[i].firstTime > now + 600) {
            maxLast = g_sharedData.trips[i].lastTime;
            victim = i;
          }
        }
        if (victim >= 0) g_sharedData.trips[victim] = in;
      }
      return;
    }

    // Fusion des arrêts : garde les arrêts de `cur` qui précèdent `in.stops[0]`,
    // puis ajoute/met à jour tous les arrêts de `in`.
    LiveTrip& cur = g_sharedData.trips[matchIdx];
    LiveTrip merged;
    memset(&merged, 0, sizeof(merged));
    merged.ligne = in.ligne;
    merged.cancelled = in.cancelled;
    strlcpy(merged.tripName, in.tripName, sizeof(merged.tripName));
    strlcpy(merged.destination, in.destination[0] ? in.destination : cur.destination, sizeof(merged.destination));

    uint8_t firstNewGare = in.stops[0].gareIdx;
    for (uint8_t i = 0; i < cur.nbStops && merged.nbStops < MAX_TRIP_STOPS; i++) {
      if (cur.stops[i].gareIdx == firstNewGare) break;
      // Ne garde que les arrêts antérieurs dans le temps
      uint32_t tCur = cur.stops[i].departure ? cur.stops[i].departure : cur.stops[i].arrival;
      if (tCur < in.firstTime) {
        merged.stops[merged.nbStops++] = cur.stops[i];
      }
    }

    for (uint8_t j = 0; j < in.nbStops && merged.nbStops < MAX_TRIP_STOPS; j++) {
      TripStop st = in.stops[j];
      // Préserve l'heure d'arrivée ou de départ déjà connue si passList[0] a arrival=0
      for (uint8_t k = 0; k < cur.nbStops; k++) {
        if (cur.stops[k].gareIdx == st.gareIdx) {
          if (st.arrival == 0) st.arrival = cur.stops[k].arrival;
          if (st.departure == 0) st.departure = cur.stops[k].departure;
          break;
        }
      }
      if (merged.nbStops > 0 && merged.stops[merged.nbStops - 1].gareIdx == st.gareIdx) {
        merged.stops[merged.nbStops - 1] = st;
      } else {
        merged.stops[merged.nbStops++] = st;
      }
    }

    if (merged.nbStops > 0) {
      const TripStop& f = merged.stops[0];
      const TripStop& l = merged.stops[merged.nbStops - 1];
      merged.firstTime = (f.arrival > 0) ? f.arrival : f.departure;
      merged.lastTime  = (l.departure > 0) ? l.departure : l.arrival;
      cur = merged;
    }
  }

  void purgeExpiredTrips(uint32_t now) {
    uint8_t w = 0;
    for (uint8_t i = 0; i < g_sharedData.nbTrips; i++) {
      if (g_sharedData.trips[i].lastTime + 180 >= now) {
        if (w != i) g_sharedData.trips[w] = g_sharedData.trips[i];
        w++;
      }
    }
    g_sharedData.nbTrips = w;
  }

  // Tampon statique pour ne pas charger la pile FreeRTOS de taskCore0Network
  LiveTrip s_fetchTmp[MAX_FETCH_TRIPS];
}

void taskCore0Network(void* param) {
  (void)param;
  WifiManager::begin();

  uint8_t pollList[NB_GARES_PIVOT];
  uint8_t pollListLen = 0;
  uint8_t pollIdx = 0;
  uint8_t lastFilterIdx = 0xFF;
  uint32_t lastPoll = 0;
  uint8_t failStreak = 0;
  bool initialSweepDone = false;
  bool ntpLogged = false;

  for (;;) {
    WifiManager::loop();
    if (WifiManager::isConnected() && !NtpTime::isSynced()) {
      NtpTime::begin();
    } else if (!ntpLogged && NtpTime::isSynced()) {
      ntpLogged = true;
      char hm[6];
      NtpTime::formatHM(hm);
      SysLog::logf(SysLog::Level::OK, "NTP synchronise (%s)", hm);
    }

    // Si le filtre LIVE a changé ou qu'un re-poll forcé a été demandé (clic encodeur ou Web),
    // relancer immédiatement un balayage rapide sur les gares ciblées du filtre actif.
    uint8_t curFilter = g_liveFilterIdx.load();
    int8_t forceReq = g_forcePollGare.exchange(-1);
    bool hasForcedSingle = false;
    uint8_t forcedGareIdx = 0;

    if (curFilter != lastFilterIdx || forceReq == 99) {
      lastFilterIdx = curFilter;
      pollListLen = getPollStationsForFilter(curFilter, pollList, NB_GARES_PIVOT);
      pollIdx = 0;
      initialSweepDone = false;
      lastPoll = 0; // déclenche le premier poll immédiatement
      if (forceReq == 99) {
        SysLog::logf(SysLog::Level::INFO, "Re-poll complet demande (filtre %u)", (unsigned)curFilter);
      }
    } else if (forceReq >= 0 && forceReq < (int8_t)NB_GARES && GARES[forceReq].pivotAPI) {
      hasForcedSingle = true;
      forcedGareIdx = (uint8_t)forceReq;
    }

    uint32_t fastMs = g_settings.pollFastMs ? g_settings.pollFastMs : 20;
    uint32_t normMs = g_settings.pollNormalMs ? g_settings.pollNormalMs : 150;
    uint32_t interval = initialSweepDone ? normMs : fastMs;
    if (WifiManager::isWebActive() && !hasForcedSingle && interval < 600) {
      interval = 600;
    }

    bool readyForPoll = WifiManager::isConnected() && NtpTime::isSynced() &&
                        (hasForcedSingle || (pollListLen > 0 && millis() - lastPoll >= interval));

    if (readyForPoll) {
      lastPoll = millis();

      uint8_t gareIdx = forcedGareIdx;
      if (!hasForcedSingle) {
        if (pollIdx >= pollListLen) {
          pollIdx = 0;
          initialSweepDone = true;
        }
        gareIdx = pollList[pollIdx++];
      }
      if (gareIdx >= NB_GARES || !GARES[gareIdx].pivotAPI) continue;

      uint8_t cnt = 0;
      // I/O HTTPS hors mutex
      bool ok = ApiClient::fetchStationTrips(GARES[gareIdx].nomAPI, s_fetchTmp, MAX_FETCH_TRIPS, &cnt);

      if (xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (ok) {
          uint32_t now = (uint32_t)NtpTime::now();
          purgeExpiredTrips(now);
          for (uint8_t i = 0; i < cnt; i++) {
            mergeTrip(s_fetchTmp[i], now);
          }
          g_sharedData.apiHealthy = true;
          g_sharedData.lastGoodPollEpoch = (time_t)now;
          g_sharedData.totalPollsOk++;
          failStreak = 0;
        } else {
          g_sharedData.totalPollsFail++;
          if (++failStreak >= 5) {
            g_sharedData.apiHealthy = false;
          }
        }
        xSemaphoreGive(g_dataMutex);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
