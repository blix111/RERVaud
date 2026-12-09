/**
 * @file mode_live.cpp
 * @brief Implémentation du mode temps réel (VUE LIVE) : interpolation et rendu des trains RER Vaud (Core 1).
 *
 * Architecture & pipeline de données :
 * 1. **Synchronisation inter-cœurs** : toutes les 400 ms (`refreshData()`), Core 1 copie la table
 *    `g_sharedData.trips[]` produite sur Core 0 (`taskCore0Network` / `search.ch`) dans un tampon
 *    local `g_localTrips[]` sous `g_dataMutex`, limitant la section critique à quelques microsecondes.
 * 2. **Interpolation temps réel** (`computeTrainPositions()`) : pour chaque course filtrée active à
 *    l'instant NTP `now`, détermine si le train est à quai (fenêtre `[arr - winSec, dep + winSec]`)
 *    ou en circulation entre deux gares consécutives `stA -> stB`. Dans ce cas, reconstruit la
 *    séquence physique ordonnée des LEDs via `getPathLeds()` (en s'appuyant sur `LINE_CHAINS[]`
 *    lorsqu'un train direct saute des gares intermédiaires du PCB) et projette linéairement le temps
 *    écoulé sur l'indice de LED correspondant.
 * 3. **Rendu & interactions** : chaque train actif est peint selon son retard (`colorForDelay`),
 *    le train sélectionné clignote en blanc toutes les 200 ms et fait défiler son récapitulatif
 *    normalisé ASCII sur l'afficheur 14 segments. Un instantané protégé par spinlock (`g_liveMux`)
 *    et des requêtes atomiques permettent le pilotage bidirectionnel depuis le portail Web.
 */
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
  /**
   * @brief Représentation d'un train actuellement visible sur la carte LED à l'instant `now`.
   */
  struct ActiveTrainLed {
    LedRef led;           ///< LED physique cible (gare si à quai, rail si en circulation)
    LedRef trailLed;      ///< LED de traîne (utilisée pour différencier visuellement les RE33 en mouvement)
    bool hasTrail;        ///< `true` si `trailLed` est valide (RE33 en circulation)
    uint8_t ligne;        ///< Indice `LigneId`
    int16_t delayMin;     ///< Retard effectif en minutes retenu pour le codage couleur
    bool cancelled;       ///< `true` si la course ou l'arrêt est supprimé (rouge clignotant)
    bool hasRealtime;     ///< `true` si une donnée temps réel API est disponible (sinon bleu)
    uint8_t gareAmont;    ///< Gare de départ du tronçon courant (ou gare actuelle si à quai)
    uint8_t gareAval;     ///< Gare d'arrivée du tronçon courant (égale à `gareAmont` si à quai)
    char destination[24]; ///< Terminus de la course
  };
  constexpr uint8_t MAX_ACTIVE_TRAIN_LEDS = 64;
  ActiveTrainLed g_trainLeds[MAX_ACTIVE_TRAIN_LEDS];
  uint8_t g_nbTrainLeds = 0;

  // Snapshot thread-safe lu par le serveur Web sur Core 0 (`getActiveTrains()`)
  portMUX_TYPE g_liveMux = portMUX_INITIALIZER_UNLOCKED;
  ModeLive::LiveTrainInfo g_webSnap[MAX_ACTIVE_TRAIN_LEDS];
  uint8_t g_webSnapCount = 0;
  int8_t  g_webSnapSelected = -1;
  uint8_t g_webSnapFilter = 0;

  // Santé API capturée lors de `refreshData()` sous `g_dataMutex`
  bool   g_apiHealthySnap = false;
  time_t g_lastPollEpochSnap = 0;

  // Sélection d'un train via l'encodeur ou le Web (-1 = aucune sélection, vue globale)
  int8_t g_selectedTrainIdx = -1;
  uint32_t g_lastEncoderMs = 0;
  constexpr uint32_t SELECTION_TIMEOUT_MS = 10000; // Retour automatique à l'horloge après 10 s

  // Boîtes aux lettres atomiques Core 0 (Web) -> Core 1 (`render()`)
  std::atomic<int8_t> g_webReqTrain{-2};  // -2 = aucun, -1 = vue globale, >=0 = train idx
  std::atomic<int8_t> g_webReqFilter{-1}; // -1 = aucun, 0..17 = g_filterIdx
  std::atomic<bool>   g_webReqSync{false};

  // Copie locale thread-safe des courses réelles alimentées par `search.ch` sur Core 0
  LiveTrip g_localTrips[MAX_LIVE_TRIPS];
  uint8_t g_localNbTrips = 0;

  uint32_t lastRefresh = 0;
  uint32_t lastClockMin = 0xFFFFFFFF; // Minute affichée (HH*60+MM) pour ne rafraîchir l'horloge qu'au changement de minute

  // Bannière défilante "VUE LIVE" à l'entrée du mode puis bascule sur l'affichage de l'heure
  bool bannerActive = true;
  uint32_t bannerUntil = 0;
  constexpr uint32_t BANNER_DURATION_MS = 3400;

  // Filtrage par famille / ligne (geste maintien Nav2 + rotation encodeur, ou via le Web) :
  //   0 = TOUS, 1 = ALLR, 2 = ALRE, 3 = ALLS, 4..17 = R1..S52
  constexpr uint8_t NB_FILTER_MODES = 4 + (uint8_t)LigneId::COUNT;
  uint8_t g_filterIdx = 0;
  bool g_filterBannerActive = false;
  uint32_t g_filterBannerUntil = 0;
  constexpr uint32_t FILTER_BANNER_DURATION_MS = 2000;

  /**
   * @brief Indique si une ligne `LigneId` passe le filtre actif (`g_filterIdx`).
   */
  bool matchesFilter(uint8_t ligne) {
    if (g_filterIdx == 0) return true; // TOUS
    if (g_filterIdx == 1) return ligne <= (uint8_t)LigneId::R13; // ALLR (R1..R13)
    if (g_filterIdx == 2) return ligne == (uint8_t)LigneId::RE33; // ALRE (RE33)
    if (g_filterIdx == 3) return ligne >= (uint8_t)LigneId::S5 && ligne < (uint8_t)LigneId::COUNT; // ALLS (S5..S52)
    return ligne == (uint8_t)(g_filterIdx - 4);
  }

  /**
   * @brief Retourne le libellé court (4 car. max) affiché sur le 14 segments pour un filtre donné.
   */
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

  /**
   * @brief Chaîne ordonnée des indices `GARES[]` formant une branche d'une ligne RER Vaud.
   *
   * Utilisée par `getPathLeds()` lorsqu'un train direct (ex. RE33 Nyon -> Morges sans arrêt à
   * Gland/Rolle/Allaman) relie deux gares non adjacentes dans `TRONCONS[]` : on concatène alors
   * les tronçons intermédiaires et les LEDs des gares traversées sans arrêt.
   */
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
    { (uint8_t)LigneId::S30,  {27, 22, 21, 5}, 4 },
    { (uint8_t)LigneId::S40,  {12, 2, 3, 4, 5}, 5 },
    { (uint8_t)LigneId::S41,  {12, 2, 3, 4, 5}, 5 },
    { (uint8_t)LigneId::S52,  {21, 20, 19, 23, 28}, 5 },
    { (uint8_t)LigneId::S52,  {24, 23, 28}, 3 },
  };
  constexpr uint8_t NB_CHAINS = sizeof(LINE_CHAINS) / sizeof(LINE_CHAINS[0]);

  /**
   * @brief Récupère la séquence ordonnée des LEDs physiques reliant directement `gareA -> gareB`.
   *
   * Dans le cas général, les LEDs d'un tronçon suivent l'ordre de câblage du PCB dans `TRONCONS[]`
   * et sont inversées si la dernière LED est plus proche de `gareA` que la première.
   * Trois liaisons multi-bus ou à câblage non-monotone sur le PCB sont traitées explicitement :
   * 1. `PALE(3) <-> PAYE(21)` : jonction Bus 0 idx 46, puis Bus 0 décroissant (90..78), puis Bus 2 idx 10.
   * 2. `YVER(27) <-> RENE(11)` : traverse successivement les bus `{3, 0, 1}`.
   * 3. `KERZ(23) <-> HORS(28)` : gare virtuelle côté Berne (`{3,249}`), LEDs physiques `{3,9} -> {3,0}`.
   *
   * @return Nombre de LEDs placées dans `out` (0 si `gareA` et `gareB` ne sont pas directement adjacentes).
   */
  uint8_t getOrderedSegmentLeds(uint8_t gareA, uint8_t gareB, LedRef out[], uint8_t maxLeds) {
    uint8_t n = 0;

    // Cas particulier 1 : PALE(3) <-> PAYE(21) :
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

    // Cas particulier 2 : YVER(27) <-> RENE(11) s'étend sur Bus 3 (40..52), Bus 0 (22..30), Bus 1 (18)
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

    // Cas particulier 3 : KERZ(23) ({3,10}) <-> HORS(28) ({3,249} virtuel côté Berne) :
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

    // Cas général : collecte des LEDs appartenant au couple (gareA, gareB) dans TRONCONS[]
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

    // Heuristique d'orientation du segment selon la proximité de `out[0]` et `out[n-1]` avec `ledA`/`ledB`
    bool reverse = false;
    LedRef ledA = GARES[gareA].led;
    LedRef ledB = GARES[gareB].led;
    if (out[0].bus == ledA.bus && out[n - 1].bus == ledA.bus) {
      int d0 = abs((int)out[0].index - (int)ledA.index);
      int d1 = abs((int)out[n - 1].index - (int)ledA.index);
      if (d0 > d1) reverse = true;
    } else if (out[0].bus == ledB.bus && out[n - 1].bus == ledB.bus) {
      int d0 = abs((int)out[0].index - (int)ledB.index);
      int d1 = abs((int)out[n - 1].index - (int)ledB.index);
      if (d0 < d1) reverse = true; // out[0] plus proche de l'arrivée B que out[n-1] -> inverser
    } else if (out[n - 1].bus == ledA.bus && abs((int)out[n - 1].index - (int)ledA.index) <= 4) {
      reverse = true;
    } else if (out[0].bus == ledB.bus && abs((int)out[0].index - (int)ledB.index) <= 4) {
      reverse = true;
    } else if (gareA == 13 && gareB == 2) {
      // Orientation spécifique Vevey(13) -> Puidoux(2) à cheval sur deux bus
      reverse = true;
    }

    if (reverse) {
      for (uint8_t i = 0; i < n / 2; i++) {
        LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
      }
    }
    return n;
  }

  /**
   * @brief Construit le chemin complet de LEDs entre `gareA` et `gareB` pour une ligne donnée.
   *
   * Essaie d'abord une liaison directe (`getOrderedSegmentLeds`). Si les deux gares ne sont pas
   * adjacentes (train direct sautant une ou plusieurs gares du PCB, ex. RE33 Nyon -> Morges),
   * recherche la chaîne correspondante dans `LINE_CHAINS[]` et concatène les sous-segments ainsi
   * que les LEDs des gares intermédiaires traversées sans arrêt.
   */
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
        // Ajoute aussi la LED de la gare intermédiaire traversée sans arrêt pour une progression continue
        if (p + step != posB && GARES[v].pivotAPI && n < maxLeds) {
          out[n++] = GARES[v].led;
        }
      }
      return n;
    }
    return 0;
  }

  /**
   * @brief Enregistre un train actif dans `g_trainLeds[]` en dédupliquant sur `(led, ligne)`.
   *
   * Si deux trains de la même ligne se superposent sur la même LED, on conserve le retard
   * le plus défavorable (`delayMin` maximal).
   */
  void addActiveTrainLed(LedRef led, uint8_t ligne, int16_t delayMin, bool cancelled, bool hasRealtime,
                         uint8_t gareAmont, uint8_t gareAval, const char* destination,
                         bool hasTrail = false, LedRef trailLed = {0, 0}) {
    if (!matchesFilter(ligne)) return;
    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      if (g_trainLeds[i].led.bus == led.bus &&
          g_trainLeds[i].led.index == led.index &&
          g_trainLeds[i].ligne == ligne) {
        if (delayMin > g_trainLeds[i].delayMin) g_trainLeds[i].delayMin = delayMin;
        if (cancelled) g_trainLeds[i].cancelled = true;
        if (hasRealtime) g_trainLeds[i].hasRealtime = true;
        if (hasTrail && !g_trainLeds[i].hasTrail) {
          g_trainLeds[i].hasTrail = true;
          g_trainLeds[i].trailLed = trailLed;
        }
        return;
      }
    }
    if (g_nbTrainLeds < MAX_ACTIVE_TRAIN_LEDS) {
      ActiveTrainLed& dst = g_trainLeds[g_nbTrainLeds++];
      dst.led = led;
      dst.trailLed = trailLed;
      dst.hasTrail = hasTrail;
      dst.ligne = ligne;
      dst.delayMin = delayMin;
      dst.cancelled = cancelled;
      dst.hasRealtime = hasRealtime;
      dst.gareAmont = gareAmont;
      dst.gareAval = gareAval;
      strlcpy(dst.destination, destination ? destination : "", sizeof(dst.destination));
    }
  }

  /**
   * @brief Calcule la position temps réel de tous les trains actifs à l'instant Unix `now`.
   *
   * Pour chaque course dans `g_localTrips[]` :
   * 1. Teste si `now` tombe dans la fenêtre d'arrêt en gare `[tArrA - winSec, tDepA + winSec]` ->
   *    positionne le train sur la LED de la gare `stA`.
   * 2. Sinon, teste si `now` est strictement compris entre le départ réel de `stA` (+ `winSec`) et
   *    l'arrivée réelle à `stB` (- `winSec`) -> interpole linéairement l'indice dans `pathLeds[]` :
   *    `ledIdx = (elapsed * nbLeds) / totalDur`, avec bascule du retard à mi-parcours (`stA` puis `stB`).
   * 3. Publie enfin l'instantané `g_webSnap[]` sous spinlock `g_liveMux` pour le serveur Web (Core 0).
   *
   * @param now Horodatage Unix NTP courant en secondes (`0` si NTP pas encore synchronisé).
   */
  void computeTrainPositions(uint32_t now) {
    g_nbTrainLeds = 0;
    if (now == 0) {
      portENTER_CRITICAL(&g_liveMux);
      g_webSnapCount = 0;
      g_webSnapSelected = -1;
      g_webSnapFilter = g_filterIdx;
      portEXIT_CRITICAL(&g_liveMux);
      return;
    }

    bool feedHealthy = WifiManager::isConnected() && g_apiHealthySnap &&
                       (g_lastPollEpochSnap > 0) &&
                       (now <= (uint32_t)g_lastPollEpochSnap + 180);

    uint32_t winSec = g_settings.stationWindowSec ? g_settings.stationWindowSec : 35;
    LedRef pathLeds[64];

    for (uint8_t t = 0; t < g_localNbTrips; t++) {
      const LiveTrip& tr = g_localTrips[t];
      if (!matchesFilter(tr.ligne) || tr.nbStops == 0) continue;
      // Pré-filtrage rapide : ignore les courses qui n'ont pas encore débuté ou sont déjà achevées
      if (now + winSec < tr.firstTime || now > tr.lastTime + winSec) continue;

      for (uint8_t s = 0; s < tr.nbStops; s++) {
        const TripStop& stA = tr.stops[s];
        uint32_t tArrA = (stA.arrival > 0) ? stA.arrival : stA.departure;
        uint32_t tDepA = (stA.departure > 0) ? stA.departure : stA.arrival;
        if (tArrA > tDepA) tArrA = tDepA;

        // 1) Train à quai dans la gare stA (de arrival - winSec jusqu'à departure + winSec)
        uint32_t tIn  = (tArrA > winSec) ? (tArrA - winSec) : 0;
        uint32_t tOut = tDepA + winSec;
        if (now >= tIn && now <= tOut) {
          if (stA.gareIdx < NB_GARES && GARES[stA.gareIdx].pivotAPI) {
            bool isCanc = tr.cancelled || stA.cancelled;
            bool hasRt  = feedHealthy && stA.hasRealtime;
            addActiveTrainLed(GARES[stA.gareIdx].led, tr.ligne, stA.delayMin, isCanc, hasRt,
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
              // Repli sur [tDepA, tArrB] si le trajet est plus court que 2 * winSec
              if (endT <= startT) {
                startT = tDepA;
                endT   = tArrB;
              }
              uint32_t totalDur = endT - startT;
              uint32_t elapsed  = (now > startT) ? (now - startT) : 0;
              uint8_t ledIdx = (totalDur > 0) ? (uint8_t)((elapsed * nbLeds) / totalDur) : 0;
              if (ledIdx >= nbLeds) ledIdx = nbLeds - 1;
              bool firstHalf = (elapsed < totalDur / 2);
              int16_t segDelay = firstHalf ? stA.delayMin : stB.delayMin;
              bool isCanc      = tr.cancelled || stA.cancelled || stB.cancelled;
              bool hasRt       = feedHealthy && (firstHalf ? stA.hasRealtime : stB.hasRealtime);
              // Différenciation visuelle RE33 : affiche une LED de traîne atténuée derrière la tête
              bool hasTrail = (tr.ligne == (uint8_t)LigneId::RE33 && ledIdx > 0);
              LedRef trailLed = hasTrail ? pathLeds[ledIdx - 1] : LedRef{0, 0};
              addActiveTrainLed(pathLeds[ledIdx], tr.ligne, segDelay, isCanc, hasRt,
                                stA.gareIdx, stB.gareIdx, tr.destination, hasTrail, trailLed);
            }
            break;
          }
        }
      }
    }

    // Recale la sélection encodeur si le nombre de trains actifs vient de diminuer
    if (g_selectedTrainIdx >= (int8_t)g_nbTrainLeds) {
      g_selectedTrainIdx = (g_nbTrainLeds > 0) ? (int8_t)(g_nbTrainLeds - 1) : -1;
    }

    // Publication atomique (spinlock très court) vers le serveur Web sur Core 0
    portENTER_CRITICAL(&g_liveMux);
    g_webSnapCount    = g_nbTrainLeds;
    g_webSnapSelected = g_selectedTrainIdx;
    g_webSnapFilter   = g_filterIdx;
    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      g_webSnap[i].ligne       = g_trainLeds[i].ligne;
      g_webSnap[i].gareAmont   = g_trainLeds[i].gareAmont;
      g_webSnap[i].gareAval    = g_trainLeds[i].gareAval;
      g_webSnap[i].delayMin    = g_trainLeds[i].delayMin;
      g_webSnap[i].cancelled   = g_trainLeds[i].cancelled;
      g_webSnap[i].hasRealtime = g_trainLeds[i].hasRealtime;
      strlcpy(g_webSnap[i].destination, g_trainLeds[i].destination, sizeof(g_webSnap[i].destination));
    }
    portEXIT_CRITICAL(&g_liveMux);
  }

  /**
   * @brief Copie les courses partagées sous `g_dataMutex` puis recalcule toutes les positions LED.
   */
  void refreshData() {
    uint32_t now = NtpTime::isSynced() ? (uint32_t)NtpTime::now() : 0;

    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      g_localNbTrips = g_sharedData.nbTrips;
      if (g_localNbTrips > MAX_LIVE_TRIPS) g_localNbTrips = MAX_LIVE_TRIPS;
      if (g_localNbTrips > 0) {
        memcpy(g_localTrips, g_sharedData.trips, g_localNbTrips * sizeof(LiveTrip));
      }
      g_apiHealthySnap    = g_sharedData.apiHealthy;
      g_lastPollEpochSnap = g_sharedData.lastGoodPollEpoch;
      xSemaphoreGive(g_dataMutex);
    }

    computeTrainPositions(now);
  }

  /**
   * @brief Retourne la couleur RGB réglementaire traduisant la ponctualité d'un train (cahier des charges).
   *
   * Barème officiel (`Directives_merged (5).pdf`, p. 1) :
   * - Supprimé           : Rouge `(255, 0, 0)` (clignotant dans `paintRealtimeTrains`)
   * - Aucune donnée RT   : Bleu `(0, 102, 255)`
   * - Retard > 5 min     : Rouge `(255, 0, 0)`
   * - Retard 3 à 5 min   : Orange `(255, 65, 0)`
   * - Retard 0 à 2 min   : Vert `(0, 230, 0)` (entre 0 et 3 minutes)
   */
  LineColor colorForDelay(int16_t delayMin, bool cancelled, bool hasRealtime) {
    if (cancelled)      return LineColor{255, 0, 0};
    if (!hasRealtime)   return LineColor{0, 102, 255};
    if (delayMin > 5)   return LineColor{255, 0, 0};
    if (delayMin >= 3)  return LineColor{255, 65, 0};
    return LineColor{0, 230, 0};
  }

  /// Priorité visuelle en cas de superposition de plusieurs trains sur une même LED (le plus critique prime).
  uint8_t severityRank(const ActiveTrainLed& tr) {
    if (tr.cancelled)     return 5;
    if (!tr.hasRealtime)  return 1;
    if (tr.delayMin > 5)  return 4;
    if (tr.delayMin >= 3) return 3;
    return 2;
  }

  /**
   * @brief Translitère une chaîne UTF-8 (accents français/allemands) en ASCII majuscule pour le 14 segments.
   *
   * L'afficheur 14 segments ne dispose que des glyphes ASCII standard ; cette fonction convertit
   * les séquences UTF-8 2 octets Latin-1 (`0xC3 xx` : É, È, Ê, À, Â, Ç, Ô, Ü…) vers leur lettre
   * majuscule non accentuée correspondante.
   */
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

  /**
   * @brief Affiche l'heure locale NTP courante au format `"HHMM"` sur les 4 digits 14 segments.
   */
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

  /**
   * @brief Lance le défilement détaillé du train sélectionné (`"<LIGNE> <DEST> +<N>MIN"` ou `"SUPPR"`).
   */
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
    } else if (!tr.hasRealtime) {
      snprintf(buf, sizeof(buf), "%s %s NO RT", nom, termAscii);
    } else if (tr.delayMin > 0) {
      snprintf(buf, sizeof(buf), "%s %s +%dMIN", nom, termAscii, (int)tr.delayMin);
    } else {
      snprintf(buf, sizeof(buf), "%s %s +0MIN", nom, termAscii);
    }
    DisplayDriver::showScrolling(buf, speed);
  }

  /**
   * @brief Peint les LEDs de tous les trains actifs (`g_trainLeds[]`).
   *
   * Respecte intégralement le cahier des charges :
   * - Ponctualité : Vert (0..2 min), Orange (3..5 min), Rouge (>5 min),
   *   Rouge clignotant (train supprimé), Bleu (aucune donnée temps réel / hors-ligne).
   * - Différenciation R / RE / S :
   *   - R  (R1..R13)  : 1 LED fixe dans la couleur de retard.
   *   - RE (RE33)     : 2 LEDs (tête 100 % + traîne 30 % en mouvement).
   *   - S  (S5..S52)  : légère respiration douce (55 % <-> 100 % sur 1,6 s) dans la couleur de retard.
   * - Superpositions : les trains sont peints par sévérité croissante (un train supprimé ou en retard
   *   n'est jamais masqué par un train à l'heure), et le train sélectionné est peint en dernier.
   */
  void paintRealtimeTrains(uint32_t nowMs) {
    LedDriver::clearAll();

    bool noLiveFeed = !WifiManager::isConnected() || !NtpTime::isSynced() || !g_apiHealthySnap;
    if (g_nbTrainLeds == 0 && noLiveFeed) {
      // Aucune donnée temps réel disponible -> allume les gares en bleu doux (cahier des charges)
      for (uint8_t g = 0; g < NB_GARES; g++) {
        if (!GARES[g].pivotAPI) continue;
        LedDriver::setPixel(GARES[g].led.bus, GARES[g].led.index, 0, 70, 200);
      }
      LedDriver::showAll();
      return;
    }

    // Respiration douce des trains S (triangle 55 %..100 % sur période 1600 ms)
    uint32_t sPhase = nowMs % 1600;
    uint32_t sDist  = (sPhase < 800) ? sPhase : (1600 - sPhase); // 0..800
    uint16_t sScale = (uint16_t)(55 + (sDist * 45) / 800);       // 55..100 %

    bool cancelOn = ((nowMs / 250) % 2) == 0;

    // Passe 1 : traînes des RegioExpress (RE33) en mouvement à 30 % d'intensité
    for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
      const ActiveTrainLed& tr = g_trainLeds[i];
      if (!tr.hasTrail) continue;
      if (tr.cancelled && !cancelOn) continue;
      LineColor c = colorForDelay(tr.delayMin, tr.cancelled, tr.hasRealtime);
      LedDriver::setPixel(tr.trailLed.bus, tr.trailLed.index,
                          (uint8_t)((c.r * 30) / 100),
                          (uint8_t)((c.g * 30) / 100),
                          (uint8_t)((c.b * 30) / 100));
    }

    // Passe 2 : trains principaux peints par ordre croissant de sévérité (1..5)
    for (uint8_t rank = 1; rank <= 5; rank++) {
      for (uint8_t i = 0; i < g_nbTrainLeds; i++) {
        const ActiveTrainLed& tr = g_trainLeds[i];
        if (severityRank(tr) != rank) continue;

        if (tr.cancelled) {
          if (cancelOn) {
            LedDriver::setPixel(tr.led.bus, tr.led.index, 255, 0, 0);
          } else {
            LedDriver::setPixel(tr.led.bus, tr.led.index, 0, 0, 0);
          }
          continue;
        }

        LineColor c = colorForDelay(tr.delayMin, false, tr.hasRealtime);
        bool isSBahn = (tr.ligne >= (uint8_t)LigneId::S5 && tr.ligne < (uint8_t)LigneId::COUNT);
        if (isSBahn) {
          LedDriver::setPixel(tr.led.bus, tr.led.index,
                              (uint8_t)((c.r * sScale) / 100),
                              (uint8_t)((c.g * sScale) / 100),
                              (uint8_t)((c.b * sScale) / 100));
        } else {
          LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
        }
      }
    }

    // Passe 3 : train sélectionné par l'encodeur/Web toujours peint en dernier (clignotement blanc 200 ms)
    if (g_selectedTrainIdx >= 0 && (uint8_t)g_selectedTrainIdx < g_nbTrainLeds) {
      const ActiveTrainLed& tr = g_trainLeds[g_selectedTrainIdx];
      LineColor c = colorForDelay(tr.delayMin, tr.cancelled, tr.hasRealtime);
      bool whitePhase = ((nowMs / 200) % 2) == 0;
      if (whitePhase) {
        LedDriver::setPixel(tr.led.bus, tr.led.index, 255, 255, 255);
      } else if (tr.cancelled && !cancelOn) {
        LedDriver::setPixel(tr.led.bus, tr.led.index, 0, 0, 0);
      } else {
        LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
      }
    }

    LedDriver::showAll();
  }
}

namespace ModeLive {
  /**
   * @brief Initialise le mode LIVE lors de son activation par ModeManager.
   *
   * Réinitialise le filtre sur `TOUS` (0), informe Core 0 via `g_liveFilterIdx`,
   * affiche la bannière d'entrée `"VUE LIVE"` puis déclenche un premier calcul et rendu LED.
   */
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

  /**
   * @brief Boucle principale du mode LIVE exécutée sur Core 1.
   *
   * Orchestre dans l'ordre :
   * 1. Rafraîchissement des données et positions toutes les 400 ms (`refreshData()`).
   * 2. Traitement des commandes atomiques provenant du portail Web (`SYNC`, filtre, sélection train).
   * 3. Gestion des timeouts de sélection (10 s encodeur / ~25 s Web) et des bannières temporaires
   *    (`VUE LIVE`, libellé de filtre) avant retour à l'horloge NTP minute par minute.
   * 4. Peinture LED cadencée à 20 Hz (50 ms) pour un clignotement fluide du train sélectionné.
   */
  void render() {
    uint32_t now = millis();

    // 1) Synchronisation périodique avec g_sharedData et interpolation temps réel (2,5 Hz)
    if (now - lastRefresh >= 400) {
      lastRefresh = now;
      refreshData();
    }

    // 2) Demandes thread-safe depuis l'interface Web (appliquées sur Core 1)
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
        g_lastEncoderMs = now + 15000; // reste sélectionné ~25s depuis le Web (15 s + 10 s timeout)
        showSelectedTrainBanner();
      }
      paintRealtimeTrains(now);
    }

    // 3) Désélection automatique après 10s sans tourner l'encodeur -> retour à l'heure
    if (g_selectedTrainIdx >= 0 && (int32_t)(now - g_lastEncoderMs) >= (int32_t)SELECTION_TIMEOUT_MS) {
      g_selectedTrainIdx = -1;
      lastClockMin = 0xFFFFFFFF;
      if (NtpTime::isSynced()) {
        showClock();
      } else {
        DisplayDriver::showScrolling("VUE LIVE", g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220);
      }
    }

    // 4) Machine d'états de l'afficheur 14 segments en vue globale (bannière filtre -> bannière intro -> horloge)
    if (g_selectedTrainIdx < 0) {
      if (g_filterBannerActive) {
        if ((int32_t)(now - g_filterBannerUntil) >= 0) {
          g_filterBannerActive = false;
          lastClockMin = 0xFFFFFFFF;
          if (NtpTime::isSynced()) {
            showClock();
          } else {
            DisplayDriver::showText(WifiManager::isConnected() ? "NORT" : "WIFI");
          }
        }
      } else if (bannerActive) {
        if ((int32_t)(now - bannerUntil) >= 0) {
          bannerActive = false;
          if (NtpTime::isSynced()) {
            showClock();
          } else {
            DisplayDriver::showText(WifiManager::isConnected() ? "NORT" : "WIFI");
          }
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

    // 5) Rafraîchissement LED à 20 Hz (50 ms) pour animer le clignotement du train focalisé
    static uint32_t lastPaint = 0;
    if (now - lastPaint >= 50) {
      lastPaint = now;
      paintRealtimeTrains(now);
    }

    DisplayDriver::update();
  }

  /**
   * @brief Parcourt circulairement la liste des trains actifs via la rotation de l'encodeur.
   */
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

  /**
   * @brief Change le filtre famille/ligne actif (`TOUS`, `ALLR`, `ALRE`, `ALLS`, `R1..S52`)
   *        et notifie immédiatement Core 0 (`g_liveFilterIdx`) pour recentrer le polling API.
   */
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

  /**
   * @brief Clic court sur l'encodeur : réinitialise la sélection et déclenche un re-poll complet `SYNC`.
   */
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
    DisplayDriver::showText(WifiManager::isConnected() ? "SYNC" : "WIFI");

    refreshData();
    paintRealtimeTrains(millis());
  }

  /**
   * @brief Lit de façon thread-safe (spinlock `g_liveMux`) le dernier snapshot des trains actifs pour le Web.
   */
  uint8_t getActiveTrains(LiveTrainInfo out[], uint8_t maxOut,
                          int8_t* outSelectedIdx, uint8_t* outFilterIdx) {
    uint8_t cnt = 0;
    portENTER_CRITICAL(&g_liveMux);
    cnt = (g_webSnapCount < maxOut) ? g_webSnapCount : maxOut;
    for (uint8_t i = 0; i < cnt; i++) out[i] = g_webSnap[i];
    if (outSelectedIdx) *outSelectedIdx = g_webSnapSelected;
    if (outFilterIdx)   *outFilterIdx   = g_webSnapFilter;
    portEXIT_CRITICAL(&g_liveMux);
    return cnt;
  }

  /** @brief Poste une demande de sélection de train depuis le serveur Web (`-1` = vue globale). */
  void requestSelectTrain(int8_t idx) {
    g_webReqTrain.store(idx);
  }

  /** @brief Poste une demande de changement de filtre famille/ligne depuis le serveur Web. */
  void requestSetFilterIdx(uint8_t idx) {
    if (idx < NB_FILTER_MODES) g_webReqFilter.store((int8_t)idx);
  }

  /** @brief Poste une demande de resynchronisation complète (`SYNC`) depuis le serveur Web. */
  void requestSync() {
    g_webReqSync.store(true);
  }
}
