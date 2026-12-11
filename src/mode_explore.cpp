/**
 * @file mode_explore.cpp
 * @brief Mode Exploration / Mode Ligne : navigation lignes/gares, carrousel `AUTO`, moteur Serpentin et menu Settings 3 pages (Core 1).
 *
 * Architecture & fonctionnalités :
 * - **Niveau 1 (`LIGNE`)** : l'encodeur fait défiler circulairement les 14 lignes RER Vaud (`R1..S52`)
 *   ainsi que le mode Carrousel (`AUTO`). Chaque ligne s'allume dans sa couleur officielle (les gares
 *   à 50 % d'intensité pour rester lisibles) tandis que son nom apparaît sur l'afficheur 14 segments.
 * - **Niveau 2 (`GARE`)** : un clic court depuis une ligne entre dans la liste de ses gares physiques ;
 *   la gare choisie clignote en blanc (période 400 ms) et son code court s'affiche.
 * - **Mode Carrousel (`CAROUSEL` / `CAROUSEL_TIMER`)** : alterne automatiquement toutes les lignes
 *   toutes les `g_carouselIntervalSec` secondes (1..60 s, sauvegardé en NVS). Si le Serpentin est actif,
 *   la temporisation du carrousel n'est décomptée qu'une fois le tracé progressif terminé.
 * - **Moteur Serpentin** : reconstruit via `LINE_CHAINS[]` et `getOrderedSegmentLeds()` (`stations.cpp`)
 *   la séquence ordonnée des LEDs (gares + tronçons physiques) de bout en bout, puis allume la ligne
 *   LED par LED avec une tête blanche vive et une traînée colorée (vitesse 15..300 ms/LED, coup unique ou boucle).
 * - **Menu Settings embarqué (`SETTINGS`, 3 pages)** : ouvert par maintien Nav2 + rotation :
 *   Page 0 = vitesse Serpentin (`SOFF`, `S 15`..`S300`), Page 1 = boucle (`LOFF`/`L ON`),
 *   Page 2 = durée du carrousel (`T 1S`..`T60S`). Validation par clic court ou timeout 6 s -> NVS.
 * - **Synchronisation inter-cœurs** : un instantané `g_webSnap` protégé par spinlock (`g_exploreMux`)
 *   permet à Core 0 (`/api/mode_ctrl`) de lire l'état sans course de données ni accès NVS concurrent.
 */

#include "mode_explore.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include "colors.h"
#include "shared_state.h"
#include <Arduino.h>
#include <Preferences.h>
#include <stdio.h>
#include <atomic>

namespace {

  // ---------------------------------------------------------------------------
  // Machine d'états de navigation du Mode Ligne
  // ---------------------------------------------------------------------------
  enum class NavLevel : uint8_t {
    LIGNE,          ///< Sélection manuelle d'une ligne (R1..S52)
    GARE,           ///< Inspection des gares appartenant à la ligne sélectionnée
    CAROUSEL,       ///< Défilement automatique ("AUTO") de toutes les lignes
    CAROUSEL_TIMER, ///< Édition rapide de la durée d'alternance du carrousel ("T 3S".."T60S")
    SETTINGS        ///< Menu réglages 3 pages (0=Serpentin ms, 1=Boucle, 2=Carrousel s)
  };

  NavLevel  g_level               = NavLevel::LIGNE;
  NavLevel  g_levelBeforeSettings = NavLevel::LIGNE;
  uint8_t   g_settingsPage        = 0;
  uint32_t  g_settingsLastActMs   = 0;
  uint8_t   g_ligneIdx            = 0;
  uint8_t   g_gareListIdx         = 0;

  // Cache de l'afficheur 14 segments (évite de réinitialiser le défilement à chaque frame)
  uint8_t   g_lastDisplayedLigne    = 0xFF;
  uint8_t   g_lastDisplayedGare     = 0xFF;
  uint8_t   g_lastDisplayedTimerSec = 0xFF;
  NavLevel  g_lastDisplayedLevel    = NavLevel::GARE;

  // Bannière d'entrée "MODE LIGNE" (5 s ou jusqu'à action physique/Web)
  bool      g_introBannerActive  = false;
  uint32_t  g_introBannerStartMs = 0;
  constexpr uint32_t INTRO_BANNER_DURATION_MS = 5000;

  // Carrousel automatique de toutes les lignes
  constexpr uint8_t  DEFAULT_CAROUSEL_SEC  = 3;
  constexpr uint8_t  MIN_CAROUSEL_SEC      = 1;
  constexpr uint8_t  MAX_CAROUSEL_SEC      = 60;
  constexpr uint32_t CAROUSEL_INTRO_MS     = 900;
  constexpr uint32_t TIMER_EDIT_TIMEOUT_MS = 6000;

  uint8_t   g_carouselLigneIdx        = 0;
  uint8_t   g_carouselIntervalSec     = DEFAULT_CAROUSEL_SEC;
  uint32_t  g_carouselStepStartMs     = 0;
  bool      g_carouselIntroActive     = false;
  uint32_t  g_carouselIntroStartMs    = 0;
  uint32_t  g_timerEditLastActivityMs = 0;

  // Liste des gares appartenant à la ligne sélectionnée
  static const uint8_t MAX_GARES_PAR_LIGNE = 20;
  uint8_t g_garesOfLigne[MAX_GARES_PAR_LIGNE];
  uint8_t g_nbGaresOfLigne = 0;

  // Clignotement gare (niveau GARE)
  uint32_t g_blinkLast  = 0;
  bool     g_blinkState = true;
  constexpr uint32_t BLINK_PERIOD_MS = 400;

  constexpr uint8_t NB_LIGNES = (uint8_t)LigneId::COUNT;

  // ---------------------------------------------------------------------------
  // Moteur Serpentin (tracé progressif LED par LED en laissant la traînée)
  // ---------------------------------------------------------------------------
  constexpr uint16_t DEFAULT_SERP_MS   = 45;
  constexpr uint16_t MIN_SERP_MS       = 15;
  constexpr uint16_t MAX_SERP_MS       = 300;
  constexpr uint32_t SERP_BANNER_MS    = 1800;
  constexpr uint32_t SERP_LOOP_HOLD_MS = 800;
  constexpr uint8_t  MAX_TRACE_STEPS   = 112;

  bool      g_serpEnabled      = false;
  bool      g_serpLoop         = false;
  uint16_t  g_serpSpeedMs      = DEFAULT_SERP_MS;
  bool      g_serpLoaded       = false;
  bool      g_serpBannerActive = false;
  uint32_t  g_serpBannerUntil  = 0;

  struct TraceStep {
    LedRef led;
    bool   isGare;
  };

  TraceStep g_traceSteps[MAX_TRACE_STEPS];
  uint8_t   g_traceCount      = 0;
  uint8_t   g_traceLigne      = 0xFF;
  uint8_t   g_traceCurIdx     = 0;
  bool      g_traceFinished   = true;
  uint32_t  g_traceLastStepMs = 0;
  uint32_t  g_traceFinishedMs = 0;

  // Cache LED : court-circuite LedDriver::showAll() (~30 ms) quand aucun pixel n'a changé
  bool      g_forceLedRepaint          = true;
  uint8_t   g_lastPaintedLigne         = 0xFF;
  int       g_lastPaintedGareHighlight = -2;
  bool      g_lastPaintedBlinkOn       = false;
  LineColor g_lastPaintedColor         = {0, 0, 0};

  // Snapshot thread-safe Core 1 -> Core 0 pour `getWebState()`
  portMUX_TYPE g_exploreMux = portMUX_INITIALIZER_UNLOCKED;
  ModeExplore::WebState g_webSnap = { false, 0, -1, DEFAULT_CAROUSEL_SEC, false, false, DEFAULT_SERP_MS };

  // Boîtes aux lettres atomiques Core 0 (Web) -> Core 1 (`applyWebRequests`)
  std::atomic<int8_t>  g_webReqLigne{-1};
  std::atomic<bool>    g_webReqCarousel{false};
  std::atomic<int8_t>  g_webReqGare{-2};
  std::atomic<int8_t>  g_webReqSerpEn{-1};
  std::atomic<int8_t>  g_webReqSerpLoop{-1};
  std::atomic<int16_t> g_webReqSerpMs{-1};
  std::atomic<bool>    g_webReqSerpReplay{false};
  std::atomic<int8_t>  g_webReqCarouselSec{-1};

  // ---------------------------------------------------------------------------
  // Persistance NVS (Carrousel + Serpentin dans le namespace "trainboard")
  // ---------------------------------------------------------------------------
  bool g_carouselIntervalLoaded = false;

  /// Publie l'état courant du Mode Exploration vers le snapshot protégé par spinlock.
  void publishWebSnap() {
    ModeExplore::WebState snap;
    NavLevel lvl = (g_level == NavLevel::SETTINGS) ? g_levelBeforeSettings : g_level;
    snap.isCarousel = (lvl == NavLevel::CAROUSEL || lvl == NavLevel::CAROUSEL_TIMER);
    snap.activeLigneIdx = snap.isCarousel ? g_carouselLigneIdx : g_ligneIdx;
    if (lvl == NavLevel::GARE && g_nbGaresOfLigne > 0 && g_gareListIdx < g_nbGaresOfLigne) {
      snap.selectedGareIdx = (int8_t)g_garesOfLigne[g_gareListIdx];
    } else {
      snap.selectedGareIdx = -1;
    }
    snap.carouselSec      = g_carouselIntervalSec;
    snap.serpentinEnabled = g_serpEnabled;
    snap.serpentinLoop    = g_serpLoop;
    snap.serpentinMs      = g_serpSpeedMs;

    portENTER_CRITICAL(&g_exploreMux);
    g_webSnap = snap;
    portEXIT_CRITICAL(&g_exploreMux);
  }

  /// Charge depuis la mémoire flash NVS les réglages Carrousel (`car_sec`) et Serpentin (`serp_*`).
  void loadExplorePrefs() {
    Preferences prefs;
    if (prefs.begin("trainboard", true)) {
      uint8_t sec = prefs.getUChar("car_sec", DEFAULT_CAROUSEL_SEC);
      if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
      if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
      g_carouselIntervalSec = sec;

      g_serpEnabled = prefs.getBool("serp_en", false);
      g_serpLoop    = prefs.getBool("serp_lp", false);
      uint16_t ms = prefs.getUShort("serp_ms", DEFAULT_SERP_MS);
      if (ms < MIN_SERP_MS) ms = MIN_SERP_MS;
      if (ms > MAX_SERP_MS) ms = MAX_SERP_MS;
      g_serpSpeedMs = ms;
      prefs.end();
    } else {
      g_carouselIntervalSec = DEFAULT_CAROUSEL_SEC;
      g_serpEnabled         = false;
      g_serpLoop            = false;
      g_serpSpeedMs         = DEFAULT_SERP_MS;
    }
    g_carouselIntervalLoaded = true;
    g_serpLoaded             = true;
    publishWebSnap();
  }

  /// Sauvegarde la durée d'alternance du carrousel (`car_sec`) en NVS.
  void saveCarouselInterval() {
    Preferences prefs;
    if (prefs.begin("trainboard", false)) {
      prefs.putUChar("car_sec", g_carouselIntervalSec);
      prefs.end();
    }
  }

  /// Sauvegarde les réglages du Serpentin (`serp_en`, `serp_lp`, `serp_ms`) en NVS.
  void saveSerpentinPrefs() {
    Preferences prefs;
    if (prefs.begin("trainboard", false)) {
      prefs.putBool("serp_en", g_serpEnabled);
      prefs.putBool("serp_lp", g_serpLoop);
      prefs.putUShort("serp_ms", g_serpSpeedMs);
      prefs.end();
    }
  }

  // ---------------------------------------------------------------------------
  // Construction de la séquence ordonnée des LEDs d'une ligne pour le Serpentin
  // ---------------------------------------------------------------------------
  void pushTraceStep(LedRef led, bool isGare) {
    if (g_traceCount >= MAX_TRACE_STEPS) return;
    if (g_traceCount > 0 &&
        g_traceSteps[g_traceCount - 1].led.bus == led.bus &&
        g_traceSteps[g_traceCount - 1].led.index == led.index) {
      return;
    }
    g_traceSteps[g_traceCount++] = { led, isGare };
  }

  /// Construit la séquence complète `g_traceSteps[]` (gares + rails) pour la ligne `id`
  /// en s'appuyant sur `LINE_CHAINS[]` et `getOrderedSegmentLeds()` (`stations.cpp`).
  void buildTraceStepsForLigne(LigneId id) {
    g_traceCount = 0;
    g_traceLigne = (uint8_t)id;

    LedRef segBuf[40];
    for (uint8_t c = 0; c < NB_LINE_CHAINS; c++) {
      const LineChain& ch = LINE_CHAINS[c];
      if (ch.ligne != (uint8_t)id) continue;
      for (uint8_t s = 0; s + 1 < ch.len; s++) {
        uint8_t a = ch.gares[s];
        uint8_t b = ch.gares[s + 1];
        uint8_t sn = getOrderedSegmentLeds(a, b, segBuf, 40, (int8_t)id);
        if (sn == 0) continue;
        if (a < NB_GARES && GARES[a].pivotAPI) pushTraceStep(GARES[a].led, true);
        for (uint8_t i = 0; i < sn; i++) pushTraceStep(segBuf[i], false);
        if (b < NB_GARES && GARES[b].pivotAPI) pushTraceStep(GARES[b].led, true);
      }
    }
  }

  /// Démarre (ou relance) l'animation Serpentin depuis la première LED de la ligne `id`.
  void startSerpentin(LigneId id, uint32_t nowMs) {
    if (g_traceLigne != (uint8_t)id || g_traceCount == 0) {
      buildTraceStepsForLigne(id);
    }
    g_traceCurIdx     = 0;
    g_traceFinished   = (!g_serpEnabled || g_traceCount == 0);
    g_traceLastStepMs = nowMs;
    g_forceLedRepaint = true;
  }

  /// Invalide le cache de l'afficheur 14 segments pour forcer une mise à jour.
  void invalidateDisplayCache() {
    g_lastDisplayedLigne    = 0xFF;
    g_lastDisplayedGare     = 0xFF;
    g_lastDisplayedTimerSec = 0xFF;
    g_lastDisplayedLevel    = (g_level == NavLevel::LIGNE) ? NavLevel::GARE : NavLevel::LIGNE;
  }

  /// Bascule dans le mode Carrousel automatique (`AUTO`) à partir de la première ligne (R1).
  void enterCarousel(uint32_t nowMs) {
    g_level                = NavLevel::CAROUSEL;
    g_carouselLigneIdx     = 0;
    g_carouselIntroActive  = true;
    g_carouselIntroStartMs = nowMs;
    g_carouselStepStartMs  = nowMs;
    startSerpentin((LigneId)g_carouselLigneIdx, nowMs);
    invalidateDisplayCache();
    DisplayDriver::showText("AUTO");
    publishWebSnap();
  }

  /// Fait avancer la minuterie du Carrousel et passe à la ligne suivante à échéance.
  void updateCarouselTick(uint32_t nowMs) {
    if (g_carouselIntroActive) {
      if (nowMs - g_carouselIntroStartMs >= CAROUSEL_INTRO_MS) {
        g_carouselIntroActive = false;
        g_carouselStepStartMs = nowMs;
        g_lastDisplayedLigne  = 0xFF;
      }
      return;
    }
    if (g_serpEnabled && !g_traceFinished) {
      g_carouselStepStartMs = nowMs;
      return;
    }
    uint32_t periodMs = (uint32_t)g_carouselIntervalSec * 1000UL;
    if (nowMs - g_carouselStepStartMs >= periodMs) {
      g_carouselStepStartMs = nowMs;
      g_carouselLigneIdx = (uint8_t)((g_carouselLigneIdx + 1) % NB_LIGNES);
      startSerpentin((LigneId)g_carouselLigneIdx, nowMs);
      publishWebSnap();
    }
  }

  // ---------------------------------------------------------------------------
  // Rendu LED de la ligne (statique complet ou animation Serpentin + cache)
  // ---------------------------------------------------------------------------
  void paintLigne(LigneId id, int gareHighlightIdx, bool blinkOn, uint32_t nowMs) {
    LineColor c = colorForLigne(id, nowMs);

    // 1) Branche animation Serpentin (vue ligne, carrousel ou aperçu Settings)
    if (g_serpEnabled && gareHighlightIdx < 0) {
      if (g_traceLigne != (uint8_t)id) {
        startSerpentin(id, nowMs);
      }
      bool loopContext = (g_level == NavLevel::LIGNE) ||
                         (g_level == NavLevel::SETTINGS && g_levelBeforeSettings != NavLevel::CAROUSEL);
      if (g_traceFinished && g_serpLoop && loopContext && g_traceCount > 0 &&
          (nowMs - g_traceFinishedMs >= SERP_LOOP_HOLD_MS)) {
        startSerpentin(id, nowMs);
      }
      if (!g_traceFinished && g_traceCount > 0) {
        uint32_t elapsed = nowMs - g_traceLastStepMs;
        if (elapsed >= g_serpSpeedMs) {
          uint32_t inc = elapsed / g_serpSpeedMs;
          g_traceLastStepMs += inc * g_serpSpeedMs;
          if ((uint32_t)g_traceCurIdx + inc >= (uint32_t)(g_traceCount - 1)) {
            g_traceCurIdx     = g_traceCount - 1;
            g_traceFinished   = true;
            g_traceFinishedMs = nowMs;
          } else {
            g_traceCurIdx += (uint8_t)inc;
          }
          g_forceLedRepaint = true;
        }
        if (!g_traceFinished) {
          if (!g_forceLedRepaint &&
              g_lastPaintedLigne == (uint8_t)id &&
              g_lastPaintedColor.r == c.r &&
              g_lastPaintedColor.g == c.g &&
              g_lastPaintedColor.b == c.b) {
            return;
          }
          g_forceLedRepaint          = false;
          g_lastPaintedLigne         = (uint8_t)id;
          g_lastPaintedGareHighlight = -2;
          g_lastPaintedColor         = c;

          LedDriver::clearAll();
          for (uint8_t i = 0; i <= g_traceCurIdx && i < g_traceCount; i++) {
            const TraceStep& st = g_traceSteps[i];
            if (i == g_traceCurIdx) {
              LedDriver::setPixel(st.led.bus, st.led.index, 255, 255, 255);
            } else if (st.isGare) {
              LedDriver::setPixel(st.led.bus, st.led.index, c.r >> 1, c.g >> 1, c.b >> 1);
            } else {
              LedDriver::setPixel(st.led.bus, st.led.index, c.r, c.g, c.b);
            }
          }
          LedDriver::showAll();
          return;
        }
        g_forceLedRepaint = true;
      }
    }

    // 2) Court-circuit cache LED en vue statique (évite ~30 ms de transfert RMT inutile)
    if (!g_forceLedRepaint &&
        g_lastPaintedLigne == (uint8_t)id &&
        g_lastPaintedGareHighlight == gareHighlightIdx &&
        g_lastPaintedBlinkOn == blinkOn &&
        g_lastPaintedColor.r == c.r &&
        g_lastPaintedColor.g == c.g &&
        g_lastPaintedColor.b == c.b) {
      return;
    }

    g_forceLedRepaint          = false;
    g_lastPaintedLigne         = (uint8_t)id;
    g_lastPaintedGareHighlight = gareHighlightIdx;
    g_lastPaintedBlinkOn       = blinkOn;
    g_lastPaintedColor         = c;

    LedDriver::clearAll();

    // 3) Peinture de tous les tronçons appartenant à la ligne `id`
    for (uint8_t t = 0; t < NB_TRONCONS; t++) {
      const Troncon& tr = TRONCONS[t];
      for (uint8_t l = 0; l < tr.nbLignes; l++) {
        if (tr.lignes[l].ligne == id) {
          LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
          break;
        }
      }
    }

    // 4) Peinture des gares desservies (couleur de ligne à 50 %, ou clignotement blanc si sélectionnée)
    for (uint8_t g = 0; g < NB_GARES; g++) {
      const Gare& ga = GARES[g];
      if (!ga.pivotAPI) continue;

      bool appartient = false;
      for (uint8_t t = 0; t < NB_TRONCONS && !appartient; t++) {
        const Troncon& tr = TRONCONS[t];
        for (uint8_t l = 0; l < tr.nbLignes; l++) {
          if (tr.lignes[l].ligne == id &&
              (tr.lignes[l].idxGareAmont == g || tr.lignes[l].idxGareAval == g)) {
            appartient = true;
            break;
          }
        }
      }
      if (!appartient) continue;

      if (gareHighlightIdx >= 0 && (uint8_t)gareHighlightIdx == g) {
        if (blinkOn) {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 255, 255, 255);
        } else {
          LedDriver::setPixel(ga.led.bus, ga.led.index, 0, 0, 0);
        }
      } else {
        LedDriver::setPixel(ga.led.bus, ga.led.index, c.r >> 1, c.g >> 1, c.b >> 1);
      }
    }

    LedDriver::showAll();
  }

  /// Collecte sans doublon les indices `GARES[]` de toutes les gares physiques desservies par la ligne `id`.
  uint8_t collectGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut) {
    uint8_t count = 0;
    bool seen[64] = {};
    for (uint8_t t = 0; t < NB_TRONCONS; t++) {
      const Troncon& tr = TRONCONS[t];
      for (uint8_t l = 0; l < tr.nbLignes; l++) {
        if (tr.lignes[l].ligne == id) {
          uint8_t a = tr.lignes[l].idxGareAmont;
          uint8_t v = tr.lignes[l].idxGareAval;
          if (a < NB_GARES && !seen[a] && GARES[a].pivotAPI) {
            seen[a] = true;
            if (count < maxOut) out[count++] = a;
          }
          if (v < NB_GARES && !seen[v] && GARES[v].pivotAPI) {
            seen[v] = true;
            if (count < maxOut) out[count++] = v;
          }
          break;
        }
      }
    }
    return count;
  }

  void buildGareList(LigneId id) {
    g_nbGaresOfLigne = collectGaresForLigne(id, g_garesOfLigne, MAX_GARES_PAR_LIGNE);
  }

  /// Affiche brièvement (1,8 s) le retour visuel Serpentin (`"SOFF"` ou `"S 45"` / `"S160"`).
  void showSerpentinBanner(uint32_t nowMs) {
    char buf[8];
    if (!g_serpEnabled) {
      snprintf(buf, sizeof(buf), "SOFF");
    } else if (g_serpSpeedMs < 100) {
      snprintf(buf, sizeof(buf), "S %2u", (unsigned)g_serpSpeedMs);
    } else {
      snprintf(buf, sizeof(buf), "S%3u", (unsigned)g_serpSpeedMs);
    }
    DisplayDriver::showText(buf);
    g_serpBannerActive = true;
    g_serpBannerUntil  = nowMs + SERP_BANNER_MS;
    invalidateDisplayCache();
  }

  /// Consomme et applique sur Core 1 toutes les commandes atomiques postées depuis l'interface Web.
  void applyWebRequests(uint32_t nowMs) {
    int8_t reqCarSec = g_webReqCarouselSec.exchange(-1);
    if (reqCarSec >= (int8_t)MIN_CAROUSEL_SEC && reqCarSec <= (int8_t)MAX_CAROUSEL_SEC) {
      g_carouselIntervalSec    = (uint8_t)reqCarSec;
      g_carouselIntervalLoaded = true;
      saveCarouselInterval();
      publishWebSnap();
    }

    int8_t reqSEn = g_webReqSerpEn.exchange(-1);
    int8_t reqSLp = g_webReqSerpLoop.exchange(-1);
    int16_t reqSMs = g_webReqSerpMs.exchange(-1);
    bool reqSRep = g_webReqSerpReplay.exchange(false);
    if (reqSEn >= 0 || reqSLp >= 0 || reqSMs > 0 || reqSRep) {
      bool changed = false;
      if (reqSEn >= 0) {
        g_serpEnabled = (reqSEn != 0);
        changed = true;
      }
      if (reqSLp >= 0) {
        g_serpLoop = (reqSLp != 0);
        changed = true;
      }
      if (reqSMs > 0) {
        uint16_t ms = (uint16_t)reqSMs;
        if (ms < MIN_SERP_MS) ms = MIN_SERP_MS;
        if (ms > MAX_SERP_MS) ms = MAX_SERP_MS;
        g_serpSpeedMs = ms;
        changed = true;
      }
      if (changed) {
        g_serpLoaded = true;
        saveSerpentinPrefs();
        g_introBannerActive = false;
        showSerpentinBanner(nowMs);
      }
      uint8_t activeL = (g_level == NavLevel::CAROUSEL || g_level == NavLevel::CAROUSEL_TIMER)
                        ? g_carouselLigneIdx : g_ligneIdx;
      if (g_serpEnabled && (reqSEn == 1 || reqSLp == 1 || reqSMs > 0 || reqSRep)) {
        if (g_level == NavLevel::GARE) g_level = NavLevel::LIGNE;
        startSerpentin((LigneId)activeL, nowMs);
      } else {
        g_traceFinished   = true;
        g_forceLedRepaint = true;
      }
      publishWebSnap();
    }

    if (g_webReqCarousel.exchange(false)) {
      g_introBannerActive = false;
      g_serpBannerActive  = false;
      enterCarousel(nowMs);
      g_forceLedRepaint = true;
    }

    int8_t reqL = g_webReqLigne.exchange(-1);
    if (reqL >= 0 && reqL < (int8_t)NB_LIGNES) {
      g_introBannerActive   = false;
      g_carouselIntroActive = false;
      g_serpBannerActive    = false;
      g_level               = NavLevel::LIGNE;
      g_ligneIdx            = (uint8_t)reqL;
      startSerpentin((LigneId)g_ligneIdx, nowMs);
      invalidateDisplayCache();
      publishWebSnap();
    }

    int8_t reqG = g_webReqGare.exchange(-2);
    if (reqG != -2) {
      g_introBannerActive   = false;
      g_carouselIntroActive = false;
      g_serpBannerActive    = false;
      if (reqG < 0) {
        if (g_level == NavLevel::GARE) {
          g_level = NavLevel::LIGNE;
          g_forceLedRepaint = true;
          invalidateDisplayCache();
        }
      } else if (reqG < (int8_t)NB_GARES && GARES[reqG].pivotAPI) {
        if (g_level == NavLevel::CAROUSEL || g_level == NavLevel::CAROUSEL_TIMER) {
          g_ligneIdx = g_carouselLigneIdx;
        }
        buildGareList((LigneId)g_ligneIdx);
        for (uint8_t i = 0; i < g_nbGaresOfLigne; i++) {
          if (g_garesOfLigne[i] == (uint8_t)reqG) {
            g_level           = NavLevel::GARE;
            g_gareListIdx     = i;
            g_blinkLast       = nowMs;
            g_blinkState      = true;
            g_traceFinished   = true;
            g_forceLedRepaint = true;
            invalidateDisplayCache();
            break;
          }
        }
      }
      publishWebSnap();
    }
  }

  /// Ajuste la durée du carrousel par pas de 1 s (1..15 s) puis de 5 s (15..60 s).
  uint8_t stepCarouselSec(uint8_t val, int delta) {
    int steps = (delta > 0) ? delta : -delta;
    int dir   = (delta > 0) ? 1 : -1;
    for (int i = 0; i < steps; i++) {
      if (dir > 0) {
        if (val < 15) {
          val++;
        } else if (val < MAX_CAROUSEL_SEC) {
          uint8_t nextVal = (uint8_t)(((val / 5) + 1) * 5);
          val = (nextVal > MAX_CAROUSEL_SEC) ? MAX_CAROUSEL_SEC : nextVal;
        }
      } else {
        if (val > 15) {
          uint8_t nextVal = (uint8_t)(((val - 1) / 5) * 5);
          val = (nextVal < 15) ? 15 : nextVal;
        } else if (val > MIN_CAROUSEL_SEC) {
          val--;
        }
      }
    }
    return val;
  }

  // ---------------------------------------------------------------------------
  // Boucle de rendu principale selon l'état `g_level` courant
  // ---------------------------------------------------------------------------
  void doRender() {
    uint32_t now = millis();
    applyWebRequests(now);

    if (g_introBannerActive && (now - g_introBannerStartMs >= INTRO_BANNER_DURATION_MS)) {
      g_introBannerActive = false;
      invalidateDisplayCache();
    }

    if (g_serpBannerActive && (int32_t)(now - g_serpBannerUntil) >= 0) {
      g_serpBannerActive = false;
      invalidateDisplayCache();
    }

    // Validation automatique après 6 s d'inactivité dans CAROUSEL_TIMER ou SETTINGS
    if (g_level == NavLevel::CAROUSEL_TIMER &&
        (now - g_timerEditLastActivityMs >= TIMER_EDIT_TIMEOUT_MS)) {
      saveCarouselInterval();
      g_level = NavLevel::CAROUSEL;
      g_carouselIntroActive = false;
      invalidateDisplayCache();
      publishWebSnap();
    } else if (g_level == NavLevel::SETTINGS &&
               (now - g_settingsLastActMs >= TIMER_EDIT_TIMEOUT_MS)) {
      saveSerpentinPrefs();
      saveCarouselInterval();
      g_level = g_levelBeforeSettings;
      g_carouselIntroActive = false;
      invalidateDisplayCache();
      publishWebSnap();
    }

    if (g_level == NavLevel::LIGNE) {
      LigneId id = (LigneId)g_ligneIdx;
      if (!g_introBannerActive && !g_serpBannerActive) {
        if (g_lastDisplayedLevel != NavLevel::LIGNE || g_lastDisplayedLigne != g_ligneIdx) {
          DisplayDriver::showText(nomForLigne(id));
          g_lastDisplayedLevel = NavLevel::LIGNE;
          g_lastDisplayedLigne = g_ligneIdx;
        }
      }
      paintLigne(id, -1, true, now);

    } else if (g_level == NavLevel::GARE) {
      LigneId id = (LigneId)g_ligneIdx;
      if (now - g_blinkLast >= BLINK_PERIOD_MS) {
        g_blinkLast = now;
        g_blinkState = !g_blinkState;
      }

      uint8_t gareListVal = (g_nbGaresOfLigne > 0) ? g_gareListIdx : 0xFF;
      int gareIdx = (g_nbGaresOfLigne > 0) ? (int)g_garesOfLigne[g_gareListIdx] : -1;

      if (!g_serpBannerActive &&
          (g_lastDisplayedLevel != NavLevel::GARE || g_lastDisplayedGare != gareListVal)) {
        if (gareIdx >= 0) {
          DisplayDriver::showText(GARES[gareIdx].nomCourt);
        }
        g_lastDisplayedLevel = NavLevel::GARE;
        g_lastDisplayedGare  = gareListVal;
      }
      paintLigne(id, gareIdx, g_blinkState, now);

    } else if (g_level == NavLevel::CAROUSEL) {
      updateCarouselTick(now);
      LigneId id = (LigneId)g_carouselLigneIdx;

      if (!g_carouselIntroActive && !g_serpBannerActive) {
        if (g_lastDisplayedLevel != NavLevel::CAROUSEL || g_lastDisplayedLigne != g_carouselLigneIdx) {
          DisplayDriver::showText(nomForLigne(id));
          g_lastDisplayedLevel = NavLevel::CAROUSEL;
          g_lastDisplayedLigne = g_carouselLigneIdx;
        }
      }
      paintLigne(id, -1, true, now);

    } else if (g_level == NavLevel::CAROUSEL_TIMER) {
      updateCarouselTick(now);
      LigneId id = (LigneId)g_carouselLigneIdx;

      if (!g_serpBannerActive &&
          (g_lastDisplayedLevel != NavLevel::CAROUSEL_TIMER ||
           g_lastDisplayedTimerSec != g_carouselIntervalSec)) {
        char buf[8];
        snprintf(buf, sizeof(buf), "T%2uS", (unsigned)g_carouselIntervalSec);
        DisplayDriver::showText(buf);
        g_lastDisplayedLevel    = NavLevel::CAROUSEL_TIMER;
        g_lastDisplayedTimerSec = g_carouselIntervalSec;
      }
      paintLigne(id, -1, true, now);

    } else { // NavLevel::SETTINGS
      if (g_levelBeforeSettings == NavLevel::CAROUSEL) {
        updateCarouselTick(now);
      }
      LigneId id = (g_levelBeforeSettings == NavLevel::CAROUSEL)
                   ? (LigneId)g_carouselLigneIdx
                   : (LigneId)g_ligneIdx;
      paintLigne(id, -1, true, now);
    }

    DisplayDriver::update();
  }

  /// Affiche sur le 14 segments la valeur de la page active du menu Settings.
  void displaySettingsPage() {
    char buf[8];
    if (g_settingsPage == 0) {
      if (!g_serpEnabled) snprintf(buf, sizeof(buf), "SOFF");
      else if (g_serpSpeedMs < 100) snprintf(buf, sizeof(buf), "S %2u", (unsigned)g_serpSpeedMs);
      else snprintf(buf, sizeof(buf), "S%3u", (unsigned)g_serpSpeedMs);
    } else if (g_settingsPage == 1) {
      snprintf(buf, sizeof(buf), g_serpLoop ? "L ON" : "LOFF");
    } else {
      snprintf(buf, sizeof(buf), "T%2uS", (unsigned)g_carouselIntervalSec);
    }
    DisplayDriver::showText(buf);
  }

  /// Ajuste le paramètre de la page courante du menu Settings, sauvegarde en NVS et relance l'aperçu.
  void adjustCurrentSettingsPage(int delta) {
    if (delta == 0) return;
    if (!g_serpLoaded) loadExplorePrefs();
    uint32_t now = millis();
    g_settingsLastActMs = now;

    uint8_t activeL = (g_levelBeforeSettings == NavLevel::CAROUSEL)
                      ? g_carouselLigneIdx : g_ligneIdx;

    if (g_settingsPage == 0) {
      static const uint16_t PRESETS[] = { 0, 15, 25, 35, 45, 60, 80, 100, 130, 160, 200, 250, 300 };
      constexpr int NB_P = sizeof(PRESETS) / sizeof(PRESETS[0]);

      int curIdx = 0;
      if (g_serpEnabled) {
        curIdx = 1;
        uint16_t bestDiff = 0xFFFF;
        for (int i = 1; i < NB_P; i++) {
          uint16_t d = (PRESETS[i] > g_serpSpeedMs) ? (PRESETS[i] - g_serpSpeedMs) : (g_serpSpeedMs - PRESETS[i]);
          if (d < bestDiff) { bestDiff = d; curIdx = i; }
        }
      }
      int next = curIdx + delta;
      if (next < 0) next = 0;
      if (next >= NB_P) next = NB_P - 1;

      if (next == 0) {
        g_serpEnabled = false;
      } else {
        g_serpEnabled = true;
        g_serpSpeedMs = PRESETS[next];
      }
      saveSerpentinPrefs();

      if (g_serpEnabled) {
        startSerpentin((LigneId)activeL, now);
      } else {
        g_traceFinished   = true;
        g_forceLedRepaint = true;
      }
    } else if (g_settingsPage == 1) {
      g_serpLoop = (delta > 0);
      if (g_serpLoop && !g_serpEnabled) g_serpEnabled = true;
      saveSerpentinPrefs();
      if (g_serpEnabled) {
        startSerpentin((LigneId)activeL, now);
      } else {
        g_traceFinished   = true;
        g_forceLedRepaint = true;
      }
    } else {
      g_carouselIntervalSec = stepCarouselSec(g_carouselIntervalSec, delta);
      saveCarouselInterval();
    }

    publishWebSnap();
    displaySettingsPage();
  }
} // namespace

// ===========================================================================
// Interface publique ModeExplore
// ===========================================================================
namespace ModeExplore {

  void initPrefs() {
    loadExplorePrefs();
  }

  void begin() {
    loadExplorePrefs();
    g_level               = NavLevel::LIGNE;
    g_ligneIdx            = 0;
    g_gareListIdx         = 0;
    g_carouselLigneIdx    = 0;
    g_carouselIntroActive = false;
    g_serpBannerActive    = false;
    g_blinkLast           = millis();
    g_blinkState          = true;
    g_introBannerActive   = true;
    g_introBannerStartMs  = millis();
    startSerpentin((LigneId)g_ligneIdx, millis());
    invalidateDisplayCache();
    publishWebSnap();
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;
    DisplayDriver::showScrolling("MODE LIGNE", speed);
    doRender();
  }

  void render() {
    doRender();
  }

  void refreshDisplay() {
    g_introBannerActive   = false;
    g_carouselIntroActive = false;
    g_serpBannerActive    = false;
    g_forceLedRepaint     = true;
    invalidateDisplayCache();
    doRender();
  }

  uint8_t getCarouselIntervalSec() {
    uint8_t v;
    portENTER_CRITICAL(&g_exploreMux);
    v = g_webSnap.carouselSec;
    portEXIT_CRITICAL(&g_exploreMux);
    return v;
  }

  void setCarouselIntervalSec(uint8_t sec, bool saveNvs) {
    if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
    if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
    if (saveNvs) {
      g_webReqCarouselSec.store((int8_t)sec);
    }
    portENTER_CRITICAL(&g_exploreMux);
    g_webSnap.carouselSec = sec;
    portEXIT_CRITICAL(&g_exploreMux);
  }

  bool isSerpentinEnabled() {
    bool v;
    portENTER_CRITICAL(&g_exploreMux);
    v = g_webSnap.serpentinEnabled;
    portEXIT_CRITICAL(&g_exploreMux);
    return v;
  }

  bool isSerpentinLoop() {
    bool v;
    portENTER_CRITICAL(&g_exploreMux);
    v = g_webSnap.serpentinLoop;
    portEXIT_CRITICAL(&g_exploreMux);
    return v;
  }

  uint16_t getSerpentinSpeedMs() {
    uint16_t v;
    portENTER_CRITICAL(&g_exploreMux);
    v = g_webSnap.serpentinMs;
    portEXIT_CRITICAL(&g_exploreMux);
    return v;
  }

  /// Lit de façon thread-safe (spinlock `g_exploreMux`) le snapshot d'état pour `/api/mode_ctrl`.
  void getWebState(WebState& out) {
    portENTER_CRITICAL(&g_exploreMux);
    out = g_webSnap;
    portEXIT_CRITICAL(&g_exploreMux);
  }

  uint8_t getGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut) {
    return collectGaresForLigne(id, out, maxOut);
  }

  void requestSelectLigne(uint8_t ligneIdx) {
    if (ligneIdx < NB_LIGNES) {
      g_webReqCarousel.store(false);
      g_webReqLigne.store((int8_t)ligneIdx);
    }
  }

  void requestStartCarousel() {
    g_webReqLigne.store(-1);
    g_webReqCarousel.store(true);
  }

  void requestSelectGare(int8_t gareIdx) {
    g_webReqGare.store(gareIdx);
  }

  void requestSetSerpentin(int8_t enabled, int16_t speedMs, bool replay, int8_t loop) {
    if (enabled >= 0) g_webReqSerpEn.store(enabled ? 1 : 0);
    if (loop >= 0)    g_webReqSerpLoop.store(loop ? 1 : 0);
    if (speedMs > 0)  g_webReqSerpMs.store(speedMs);
    if (replay)       g_webReqSerpReplay.store(true);
  }

  bool isInSettingsMenu() {
    return (g_level == NavLevel::SETTINGS);
  }

  void handleSettingsOk() {
    if (g_level != NavLevel::SETTINGS) return;
    g_settingsLastActMs = millis();
    if (g_settingsPage < 2) {
      g_settingsPage++;
      displaySettingsPage();
    } else {
      saveSerpentinPrefs();
      saveCarouselInterval();
      g_level               = g_levelBeforeSettings;
      g_carouselIntroActive = false;
      invalidateDisplayCache();
      publishWebSnap();
    }
  }

  void handleSerpentinDelta(int delta) {
    if (delta == 0) return;
    if (!g_serpLoaded) loadExplorePrefs();

    g_introBannerActive = false;
    g_serpBannerActive  = false;

    if (g_level != NavLevel::SETTINGS) {
      g_levelBeforeSettings = (g_level == NavLevel::CAROUSEL || g_level == NavLevel::CAROUSEL_TIMER)
                              ? NavLevel::CAROUSEL : NavLevel::LIGNE;
      g_level               = NavLevel::SETTINGS;
      g_settingsPage        = 0;
      g_carouselIntroActive = false;
      invalidateDisplayCache();
    }
    adjustCurrentSettingsPage(delta);
  }

  void handleEncoderDelta(int delta) {
    if (g_introBannerActive) {
      g_introBannerActive = false;
      invalidateDisplayCache();
    }
    if (g_serpBannerActive) {
      g_serpBannerActive = false;
      invalidateDisplayCache();
    }

    if (g_level == NavLevel::SETTINGS) {
      adjustCurrentSettingsPage(delta);
      return;
    }

    if (g_level == NavLevel::LIGNE) {
      int total = (int)NB_LIGNES + 1;
      int next  = ((int)g_ligneIdx + delta) % total;
      if (next < 0) next += total;
      if (next == (int)NB_LIGNES) {
        enterCarousel(millis());
      } else {
        g_ligneIdx = (uint8_t)next;
        startSerpentin((LigneId)g_ligneIdx, millis());
        publishWebSnap();
      }

    } else if (g_level == NavLevel::CAROUSEL) {
      int total = (int)NB_LIGNES + 1;
      int next  = ((int)NB_LIGNES + delta) % total;
      if (next < 0) next += total;
      if (next != (int)NB_LIGNES) {
        g_level               = NavLevel::LIGNE;
        g_ligneIdx            = (uint8_t)next;
        g_carouselIntroActive = false;
        startSerpentin((LigneId)g_ligneIdx, millis());
        invalidateDisplayCache();
        publishWebSnap();
      }

    } else if (g_level == NavLevel::CAROUSEL_TIMER) {
      g_carouselIntervalSec     = stepCarouselSec(g_carouselIntervalSec, delta);
      g_timerEditLastActivityMs = millis();
      publishWebSnap();

    } else { // NavLevel::GARE
      if (g_nbGaresOfLigne == 0) return;
      int next = (int)g_gareListIdx + delta;
      next = ((next % (int)g_nbGaresOfLigne) + (int)g_nbGaresOfLigne) % (int)g_nbGaresOfLigne;
      g_gareListIdx = (uint8_t)next;
      publishWebSnap();
    }
  }

  void handleEncoderButton() {
    if (g_introBannerActive) {
      g_introBannerActive = false;
      invalidateDisplayCache();
    }
    g_serpBannerActive = false;

    if (g_level == NavLevel::SETTINGS) {
      handleSettingsOk();
    } else if (g_level == NavLevel::LIGNE) {
      g_level = NavLevel::GARE;
      g_gareListIdx = 0;
      g_traceFinished = true;
      buildGareList((LigneId)g_ligneIdx);
      invalidateDisplayCache();
      publishWebSnap();
    } else if (g_level == NavLevel::GARE) {
      g_level = NavLevel::LIGNE;
      invalidateDisplayCache();
      publishWebSnap();
    } else if (g_level == NavLevel::CAROUSEL) {
      g_level                   = NavLevel::CAROUSEL_TIMER;
      g_carouselIntroActive     = false;
      g_timerEditLastActivityMs = millis();
      invalidateDisplayCache();
      publishWebSnap();
    } else { // NavLevel::CAROUSEL_TIMER
      saveCarouselInterval();
      g_level               = NavLevel::CAROUSEL;
      g_carouselIntroActive = false;
      invalidateDisplayCache();
      publishWebSnap();
    }
  }

} // namespace ModeExplore
