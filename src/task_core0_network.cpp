/**
 * @file task_core0_network.cpp
 * @brief Tâche FreeRTOS réseau (Core 0) : supervision Wi-Fi/NTP, polling `search.ch` et fusion des courses.
 *
 * Architecture dual-core de l'ESP32-S3 :
 * - Core 0 exécute cette tâche réseau (`taskCore0Network`) ainsi que le serveur Web (`WifiManager::handleWeb()`).
 * - Core 1 exécute l'affichage temps réel (LEDs WS2812B, afficheur 14 segments, encodeur/boutons)
 *   sans jamais être bloqué par les latences TCP/HTTP.
 *
 * Fonctionnement du moteur de polling :
 * 1. Sélectionne dynamiquement les gares pivots pertinentes selon le filtre LIVE actif (`g_liveFilterIdx`)
 *    afin de maximiser la fraîcheur des données tout en respectant le quota journalier de `search.ch`
 *    (10 080 requêtes/jour => ~2,2 s entre requêtes en régime de croisière).
 * 2. Effectue un premier balayage rapide (`pollFastMs`, 60 ms) au démarrage, après un changement de filtre
 *    ou après une demande `SYNC` (`g_forcePollGare == 99`), puis bascule en cadence normale (`pollNormalMs`).
 * 3. Effectue les E/S HTTP HORS mutex, puis prend brièvement `g_dataMutex` pour purger les courses
 *    terminées (`purgeExpiredTrips`) et fusionner les arrêts frais (`mergeTrip`) dans `g_sharedData.trips[]`.
 */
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
  // Sentinelles de polling pour les 2 gares de jonction hors-PCB indispensables :
  // - POLL_LE_DAY (29)   : jonction R4 (Le Brassus <-> Le Day <-> Renens/Vevey) mappée sur VALL(1)
  // - POLL_GUMMENEN (30) : jonction S5/S52 côté Berne mappée sur HORS(28) (rend {3,0..9} bidirectionnel)
  constexpr uint8_t POLL_LE_DAY   = 29;
  constexpr uint8_t POLL_GUMMENEN = 30;
  constexpr uint8_t MAX_POLL_LIST = 32;

  /// Retourne le nom API `search.ch` correspondant à un identifiant de polling (gare PCB ou sentinelle).
  const char* pollStationApiName(uint8_t pollId) {
    if (pollId == POLL_LE_DAY)   return "Le Day";
    if (pollId == POLL_GUMMENEN) return "G\xC3\xBCmmenen";
    if (pollId < NB_GARES && GARES[pollId].pivotAPI) return GARES[pollId].nomAPI;
    return nullptr;
  }

  /**
   * @brief Retourne la liste ordonnée des gares pivots (`GARES[]` + sentinelles) à interroger pour un filtre LIVE donné.
   *
   * Grâce au paramètre `show_subsequent_stops=1` de `search.ch`, interroger les terminus et grands
   * nœuds suffit à récupérer l'itinéraire complet (horaires d'arrivée/départ + retards arrêt par arrêt)
   * sur l'ensemble des tronçons. L'ordre privilégie d'abord les grands hubs (Lausanne, Renens, Vevey,
   * Morges…) pour obtenir une carte quasi complète en ~3 s dès le démarrage.
   *
   * @param filterIdx Indice du filtre LIVE (`0`=TOUS, `1`=ALLR, `2`=ALRE, `3`=ALLS, `4..17`=R1..S52).
   * @param out       Tableau de destination des identifiants de gares.
   * @param maxOut    Capacité maximale de `out`.
   * @return Nombre de gares copiées dans `out`.
   */
  uint8_t getPollStationsForFilter(uint8_t filterIdx, uint8_t out[], uint8_t maxOut) {
    auto copyList = [&](const uint8_t* src, uint8_t len) -> uint8_t {
      uint8_t n = (len < maxOut) ? len : maxOut;
      memcpy(out, src, n);
      return n;
    };

    switch (filterIdx) {
      case 0: { // TOUS : 26 gares (24 PCB + Le Day pour R4 + Gümmenen pour S5/S52 entrants de Berne)
        // D'abord les grands nœuds centraux (affichage quasi complet en ~3s au démarrage),
        // puis les terminus, branches et jonctions.
        static const uint8_t list[] = {
          12, 11, 13, 10, 6, 27, 3, 21, 5, 25, 23, 18,
          17, 16, 14, 9, 2, 4, 1, POLL_LE_DAY, 0, 26, 19, 20, 24, POLL_GUMMENEN
        };
        return copyList(list, sizeof(list));
      }
      case 1: { // ALLR : famille des lignes régionales R1..R13 (+ Le Day pour R4)
        static const uint8_t list[] = { 12, 11, 27, 26, 1, POLL_LE_DAY, 0, 9, 13, 14, 16, 17, 18, 2, 3, 21, 19, 25 };
        return copyList(list, sizeof(list));
      }
      case 2: { // ALRE : RegioExpress RE33 (arc lémanique + Chablais)
        static const uint8_t list[] = { 6, 10, 12, 13, 14, 16, 18 };
        return copyList(list, sizeof(list));
      }
      case 3: { // ALLS : lignes S-Bahn périphériques (S5, S30, S40, S41, S52) + Lausanne + Gümmenen
        static const uint8_t list[] = { 12, 25, 24, 23, POLL_GUMMENEN, 21, 27, 2, 3, 4, 5, 19, 20 };
        return copyList(list, sizeof(list));
      }
      default: break;
    }

    // Filtre ciblé sur une ligne unique (indices 4..17 correspondant à LigneId::R1..S52)
    uint8_t lg = filterIdx - 4;
    switch ((LigneId)lg) {
      case LigneId::R1:   { static const uint8_t l[] = { 26, 27, 12, 13, 14, 16, 17, 18 }; return copyList(l, sizeof(l)); }
      case LigneId::R2:   { static const uint8_t l[] = { 26, 27, 12, 13, 14, 16, 17, 18 }; return copyList(l, sizeof(l)); }
      case LigneId::R3:   { static const uint8_t l[] = { 1, 11, 12, 13 };                  return copyList(l, sizeof(l)); }
      case LigneId::R4:   { static const uint8_t l[] = { 0, POLL_LE_DAY, 1, 11, 12, 13 };  return copyList(l, sizeof(l)); }
      case LigneId::R7:   { static const uint8_t l[] = { 3, 2, 13 };                       return copyList(l, sizeof(l)); }
      case LigneId::R8:   { static const uint8_t l[] = { 9, 10, 12, 2, 3, 21 };            return copyList(l, sizeof(l)); }
      case LigneId::R9:   { static const uint8_t l[] = { 9, 10, 12, 2, 3, 21, 20, 19 };    return copyList(l, sizeof(l)); }
      case LigneId::R13:  { static const uint8_t l[] = { 27, 25 };                         return copyList(l, sizeof(l)); }
      case LigneId::RE33: { static const uint8_t l[] = { 6, 10, 12, 13, 14, 16, 18 };      return copyList(l, sizeof(l)); }
      case LigneId::S5:   { static const uint8_t l[] = { 25, 24, 20, 19, 23, POLL_GUMMENEN }; return copyList(l, sizeof(l)); }
      case LigneId::S30:  { static const uint8_t l[] = { 27, 22, 21, 5 };                  return copyList(l, sizeof(l)); }
      case LigneId::S40:
      case LigneId::S41:  { static const uint8_t l[] = { 12, 2, 3, 4, 5 };                 return copyList(l, sizeof(l)); }
      case LigneId::S52:  { static const uint8_t l[] = { 21, 20, 19, 24, 23, POLL_GUMMENEN }; return copyList(l, sizeof(l)); }
      default: {
        static const uint8_t l[] = { 12, 11, 6, 13, 18, 27 };
        return copyList(l, sizeof(l));
      }
    }
  }

  /**
   * @brief Fusionne une course fraîchement reçue dans `g_sharedData.trips[]` (sous `g_dataMutex`).
   *
   * Pourquoi une fusion est nécessaire ?
   * L'API `search.ch` ne retourne que les arrêts *à partir* de la gare interrogée (`subsequent_stops`).
   * Un même train (identifié par `ligne` + `tripName` dans une fenêtre de ±90 min / 5400 s) peut
   * donc être vu d'abord à son terminus (ex. Lausanne), puis plus tard dans une gare intermédiaire
   * (ex. Vevey).
   * - S'il s'agit d'une nouvelle course : rejetée si elle part dans plus de 45 min (`> now + 2700`) ;
   *   si la table `MAX_LIVE_TRIPS` est pleine, éviction de la course future non active la plus lointaine.
   * - Si la course existe déjà : on conserve ses arrêts antérieurs (historique déjà parcouru) afin de
   *   ne pas perdre l'interpolation sur le tronçon précédent, puis on ajoute/actualise les arrêts
   *   communs et suivants avec les retards frais tout en préservant une heure d'arrivée connue si
   *   le nouvel enregistrement démarre sur cette gare (`arrival == 0`).
   *
   * @param in  Course nouvellement parsée par `ApiClient::fetchStationTrips()`.
   * @param now Horodatage Unix courant (NTP).
   */
  void mergeTrip(const LiveTrip& in, uint32_t now) {
    if (in.nbStops == 0) return;
    if (in.lastTime + 180 < now) return; // Course déjà terminée depuis plus de 3 min : ignorée

    // 1) Recherche d'une course existante correspondante :
    //    - Fenêtre élargie à 4 h (14400 s) si n° de course *Z numérique présent (couvre R1/R2/R9 ~108 min).
    //    - Si *Z absent (repli sur nom de ligne), exige en plus la même destination pour éviter les collisions.
    bool hasNumericId = (in.tripName[0] >= '0' && in.tripName[0] <= '9');
    long maxDiffSec = hasNumericId ? 14400L : 5400L;
    int matchIdx = -1;
    for (uint8_t i = 0; i < g_sharedData.nbTrips; i++) {
      const LiveTrip& cur = g_sharedData.trips[i];
      if (cur.ligne == in.ligne &&
          strcasecmp(cur.tripName, in.tripName) == 0 &&
          labs((long)cur.firstTime - (long)in.firstTime) < maxDiffSec) {
        if (!hasNumericId && strcasecmp(cur.destination, in.destination) != 0) continue;
        matchIdx = i;
        break;
      }
    }

    // 2) Cas d'une nouvelle course : insertion ou éviction intelligente si la table est pleine
    if (matchIdx < 0) {
      // N'encombre pas la table avec des courses qui ne partent que dans > 45 min
      // (fréquent sur les petites gares comme Vallorbe ou Payerne).
      if (in.firstTime > now + 2700) return;

      if (g_sharedData.nbTrips < MAX_LIVE_TRIPS) {
        g_sharedData.trips[g_sharedData.nbTrips++] = in;
      } else {
        // Table pleine : évince la course non-active la plus lointaine dans le futur
        // (on ne touche jamais aux trains déjà en route ou sur le point de partir dans < 3 min)
        int victim = -1;
        uint32_t maxFirst = in.firstTime;
        for (uint8_t i = 0; i < g_sharedData.nbTrips; i++) {
          if (g_sharedData.trips[i].firstTime > now + 180 &&
              g_sharedData.trips[i].firstTime > maxFirst) {
            maxFirst = g_sharedData.trips[i].firstTime;
            victim = i;
          }
        }
        if (victim >= 0) g_sharedData.trips[victim] = in;
      }
      return;
    }

    // 3) Cas d'une course déjà connue : reconstruction fusionnée [préfixe historique] + [suffixe frais]
    LiveTrip& cur = g_sharedData.trips[matchIdx];
    LiveTrip merged;
    memset(&merged, 0, sizeof(merged));
    merged.ligne = in.ligne;
    merged.cancelled = cur.cancelled || in.cancelled;
    strlcpy(merged.tripName, in.tripName, sizeof(merged.tripName));
    strlcpy(merged.destination, in.destination[0] ? in.destination : cur.destination, sizeof(merged.destination));

    // 3a) Conserve les arrêts de `cur` strictement antérieurs au premier arrêt de `in`
    uint8_t firstNewGare = in.stops[0].gareIdx;
    for (uint8_t i = 0; i < cur.nbStops && merged.nbStops < MAX_TRIP_STOPS; i++) {
      if (cur.stops[i].gareIdx == firstNewGare) break;
      // Ne garde que les arrêts antérieurs dans le temps (tolérance 3 min si retard rattrapé)
      uint32_t tCur = cur.stops[i].departure ? cur.stops[i].departure : cur.stops[i].arrival;
      if (tCur <= in.firstTime + 180) {
        merged.stops[merged.nbStops++] = cur.stops[i];
      }
    }

    // 3b) Ajoute/met à jour tous les arrêts de `in` avec leurs horaires et retards les plus récents
    for (uint8_t j = 0; j < in.nbStops && merged.nbStops < MAX_TRIP_STOPS; j++) {
      TripStop st = in.stops[j];
      // Préserve l'heure d'arrivée ou de départ déjà connue si le 1er arrêt de `in` n'a que `departure`
      for (uint8_t k = 0; k < cur.nbStops; k++) {
        if (cur.stops[k].gareIdx == st.gareIdx) {
          if (st.arrival == 0) st.arrival = cur.stops[k].arrival;
          if (st.departure == 0) st.departure = cur.stops[k].departure;
          if (!st.hasRealtime && cur.stops[k].hasRealtime) {
            st.hasRealtime = true;
            st.delayMin    = cur.stops[k].delayMin;
          }
          if (cur.stops[k].cancelled) st.cancelled = true;
          break;
        }
      }
      // Évite toute inversion `arrival > departure` après rattrapage de retard
      if (st.arrival > 0 && st.departure > 0 && st.arrival > st.departure) {
        st.arrival = st.departure;
      }
      // Déduplication si la dernière gare copiée du préfixe coïncide avec la nouvelle
      if (merged.nbStops > 0 && merged.stops[merged.nbStops - 1].gareIdx == st.gareIdx) {
        merged.stops[merged.nbStops - 1] = st;
      } else {
        merged.stops[merged.nbStops++] = st;
      }
    }

    // 3c) Lissage monotone post-fusion (garantit `stops[s]` >= `stops[s-1]` à la jonction)
    for (uint8_t s = 1; s < merged.nbStops; s++) {
      uint32_t prevT = merged.stops[s - 1].departure ? merged.stops[s - 1].departure : merged.stops[s - 1].arrival;
      TripStop& ms = merged.stops[s];
      if (ms.arrival > 0 && ms.arrival <= prevT) ms.arrival = prevT + 60;
      if (ms.departure > 0 && ms.arrival > 0 && ms.departure < ms.arrival) ms.departure = ms.arrival;
      if (ms.departure > 0 && ms.departure <= prevT) ms.departure = prevT + 60;
    }

    // 3d) Recalcule les bornes temporelles [firstTime, lastTime] de la course fusionnée
    if (merged.nbStops > 0) {
      const TripStop& f = merged.stops[0];
      const TripStop& l = merged.stops[merged.nbStops - 1];
      merged.firstTime = (f.arrival > 0) ? f.arrival : f.departure;
      merged.lastTime  = (l.departure > 0) ? l.departure : l.arrival;
      cur = merged;
    }
  }

  /**
   * @brief Compacte `g_sharedData.trips[]` en supprimant les courses terminées depuis plus de 3 minutes.
   * @param now Horodatage Unix courant (NTP).
   */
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
  // (évite un débordement de stack avec MAX_FETCH_TRIPS structures LiveTrip)
  LiveTrip s_fetchTmp[MAX_FETCH_TRIPS];
}

/**
 * @brief Point d'entrée de la tâche FreeRTOS réseau épinglée sur le Core 0.
 *
 * Boucle infinie responsable de :
 * - piloter la machine d'états Wi-Fi (`WifiManager::loop()`),
 * - initialiser et journaliser la synchronisation horaire NTP (`NtpTime`),
 * - orchestrer le polling périodique/forcé des gares pivots sur `search.ch`,
 * - appliquer un backoff exponentiel plafonné en cas d'erreurs consécutives et
 *   ralentir le polling lorsque le portail Web est activement consulté (`isWebActive()`),
 * - mettre à jour `g_sharedData` de manière thread-safe sous `g_dataMutex`.
 *
 * @param param Paramètre FreeRTOS inutilisé.
 */
void taskCore0Network(void* param) {
  (void)param;
  WifiManager::begin();

  uint8_t pollList[MAX_POLL_LIST];
  uint8_t pollListLen = 0;
  uint8_t pollIdx = 0;
  uint8_t lastFilterIdx = 0xFF; // Valeur sentinelle forçant l'initialisation au 1er tour
  uint32_t lastPoll = 0;
  uint32_t lastMaint = 0;
  uint8_t failStreak = 0;       // Compteur d'échecs HTTP consécutifs (backoff + santé API)
  bool initialSweepDone = false; // Passe à true après un premier tour complet des gares du filtre
  bool ntpLogged = false;

  for (;;) {
    // 1) Maintenance de la connexion Wi-Fi STA et démarrage NTP dès qu'Internet est disponible
    WifiManager::loop();
    if (WifiManager::isConnected() && !NtpTime::isSynced()) {
      NtpTime::begin();
    } else if (!ntpLogged && NtpTime::isSynced()) {
      ntpLogged = true;
      char hm[6];
      NtpTime::formatHM(hm);
      SysLog::logf(SysLog::Level::OK, "NTP synchronise (%s)", hm);
    }

    // 1b) Maintenance périodique (5 s) même hors-ligne : signale apiHealthy=false sans Wi-Fi
    //     et purge les courses expirées pour éviter d'afficher des trains périmés.
    if (millis() - lastMaint >= 5000) {
      lastMaint = millis();
      if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (!WifiManager::isConnected()) {
          g_sharedData.apiHealthy = false;
        }
        if (NtpTime::isSynced()) {
          purgeExpiredTrips((uint32_t)NtpTime::now());
        }
        xSemaphoreGive(g_dataMutex);
      }
    }

    // 2) Détection d'un changement de filtre LIVE ou d'une requête de re-poll forcé (encodeur / Web)
    //    g_forcePollGare : -1 = rien, 99 = re-poll complet rapide, 0..NB_GARES-1 = 1 gare précise
    uint8_t curFilter = g_liveFilterIdx.load();
    int8_t forceReq = g_forcePollGare.exchange(-1);
    bool hasForcedSingle = false;
    uint8_t forcedGareIdx = 0;

    if (curFilter != lastFilterIdx || forceReq == 99) {
      lastFilterIdx = curFilter;
      pollListLen = getPollStationsForFilter(curFilter, pollList, MAX_POLL_LIST);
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

    // 3) Calcul de la cadence adaptative entre deux requêtes HTTP :
    //    - balayage initial rapide (`fastMs` >= 60 ms) pour peupler la carte dès le boot/filtre
    //    - régime permanent (`normMs` >= 1900 ms) : cycle complet ~55 s (< 1 min, conforme cahier des charges)
    //    - backoff progressif (1,5 s -> 8 s) en cas d'échecs réseau successifs
    //    - pause minimale de 600 ms si un utilisateur navigue sur le portail Web
    uint32_t fastMs = g_settings.pollFastMs ? g_settings.pollFastMs : 60;
    if (fastMs < 60) fastMs = 60;
    uint32_t normMs = g_settings.pollNormalMs ? g_settings.pollNormalMs : 1900;
    if (normMs < 1900) normMs = 1900;
    uint32_t interval = initialSweepDone ? normMs : fastMs;
    if (failStreak > 0) {
      uint32_t backoff = (uint32_t)failStreak * 1500;
      if (backoff > 8000) backoff = 8000;
      if (interval < backoff) interval = backoff;
    }
    if (WifiManager::isWebActive() && !hasForcedSingle && interval < 600) {
      interval = 600;
    }

    // 4) Exécution de la requête API uniquement si Wi-Fi + NTP sont opérationnels et l'échéance atteinte
    bool readyForPoll = WifiManager::isConnected() && NtpTime::isSynced() &&
                        (hasForcedSingle || (pollListLen > 0 && (lastPoll == 0 || millis() - lastPoll >= interval)));

    if (readyForPoll) {
      uint8_t pollId = forcedGareIdx;
      if (!hasForcedSingle) {
        if (pollIdx >= pollListLen) {
          pollIdx = 0;
          initialSweepDone = true; // Fin du balayage rapide : passage à la cadence de croisière
        }
        pollId = pollList[pollIdx++];
      }
      const char* apiName = pollStationApiName(pollId);
      if (!apiName) continue;

      uint8_t cnt = 0;
      // I/O HTTP effectuée HORS mutex pour ne jamais bloquer la lecture de g_sharedData sur Core 1
      bool ok = ApiClient::fetchStationTrips(apiName, s_fetchTmp, MAX_FETCH_TRIPS, &cnt);
      lastPoll = millis();

      // 5) Mise à jour atomique du cache partagé sous g_dataMutex (section critique très brève)
      if (xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (ok) {
          uint32_t now = (uint32_t)NtpTime::now();
          purgeExpiredTrips(now);
          for (uint8_t i = 0; i < cnt; i++) {
            mergeTrip(s_fetchTmp[i], now);
          }
          if (pollId < NB_GARES_PIVOT) {
            g_sharedData.stationPolled[pollId] = true;
          }
          g_sharedData.apiHealthy = true;
          g_sharedData.lastGoodPollEpoch = (time_t)now;
          g_sharedData.totalPollsOk++;
          failStreak = 0;
        } else {
          g_sharedData.totalPollsFail++;
          // Tolère jusqu'à 4 erreurs isolées avant de déclarer l'API en défaut
          if (++failStreak >= 5) {
            g_sharedData.apiHealthy = false;
          }
        }
        xSemaphoreGive(g_dataMutex);
      }
    }

    // Cède le CPU pendant 10 ms aux autres tâches Core 0 (stack TCP/IP, serveur Web, idle watchdog)
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
