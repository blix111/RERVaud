// mode_explore.cpp — Navigation ligne/gare et carrousel automatique sur la carte LED
//
// Comportement :
//   Niveau 1 (sélection LIGNE) : encodeur scrolle parmi les lignes (R1..S52) + mode AUTO (carrousel)
//     -> le nom de la ligne s'affiche sur le 14 segments
//     -> toutes les LEDs de cette ligne s'allument dans sa couleur officielle
//     -> les autres lignes sont éteintes
//   Niveau 2 (sélection GARE) : clic court depuis une ligne entre en mode gare
//     -> encodeur scrolle parmi les gares appartenant à la ligne sélectionnée
//     -> le nom court de la gare (4 car.) s'affiche sur le 14 segments
//     -> la LED de la gare clignote en blanc, les tronçons restent allumés
//   Mode CARROUSEL ("AUTO") : accessible en tournant l'encodeur après S52 (ou 1 cran à gauche de R1)
//     -> alterne automatiquement toutes les lignes (R1..S52) toutes les X secondes
//     -> clic court sur l'encodeur : réglage du temps d'alternance ("T 3S" .. "T60S")
//        via l'encodeur, puis clic court (ou 6s d'inactivité) pour valider & sauvegarder en NVS
//     -> tourner l'encodeur en mode AUTO revient directement à la sélection manuelle de ligne

#include "mode_explore.h"
#include "led_driver.h"
#include "display_driver.h"
#include "stations.h"
#include "colors.h"
#include <Arduino.h>
#include <Preferences.h>
#include <stdio.h>
#include <atomic>

namespace {

// ---------------------------------------------------------------------------
// Niveau de navigation
// ---------------------------------------------------------------------------
enum class NavLevel : uint8_t { LIGNE, GARE, CAROUSEL, CAROUSEL_TIMER, SETTINGS };

NavLevel  g_level               = NavLevel::LIGNE;
NavLevel  g_levelBeforeSettings = NavLevel::LIGNE;
uint8_t   g_settingsPage        = 0;   // 0 = vitesse serpentin, 1 = boucle (L ON/LOFF), 2 = durée carrousel
uint32_t  g_settingsLastActMs   = 0;
uint8_t   g_ligneIdx            = 0;   // index dans LigneId (0..COUNT-1)
uint8_t   g_gareListIdx         = 0;   // index dans g_garesOfLigne[]

// Suivi de la dernière sélection affichée — évite de rappeler showScrolling/showText
// à chaque frame (ce qui remettrait le scroll à 0 toutes les 20 ms).
uint8_t   g_lastDisplayedLigne    = 0xFF;
uint8_t   g_lastDisplayedGare     = 0xFF;
uint8_t   g_lastDisplayedTimerSec = 0xFF;
NavLevel  g_lastDisplayedLevel    = NavLevel::GARE;

// Bannière d'entrée "MODE LIGNE" pendant 5 secondes ou jusqu'à rotation d'un cran
bool      g_introBannerActive   = false;
uint32_t  g_introBannerStartMs  = 0;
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
// (collectées dynamiquement depuis TRONCONS)
static const uint8_t MAX_GARES_PAR_LIGNE = 20;
uint8_t g_garesOfLigne[MAX_GARES_PAR_LIGNE];
uint8_t g_nbGaresOfLigne = 0;

// Clignotement gare (niveau GARE)
uint32_t g_blinkLast  = 0;
bool     g_blinkState = true;
constexpr uint32_t BLINK_PERIOD_MS = 400;

// Nombre total de lignes
constexpr uint8_t NB_LIGNES = (uint8_t)LigneId::COUNT;

// ---------------------------------------------------------------------------
// Effet Serpentin (affichage progressif LED par LED en laissant la traînée)
// ---------------------------------------------------------------------------
constexpr uint16_t DEFAULT_SERP_MS   = 45;
constexpr uint16_t MIN_SERP_MS       = 15;
constexpr uint16_t MAX_SERP_MS       = 300;
constexpr uint32_t SERP_BANNER_MS    = 1800;
constexpr uint32_t SERP_LOOP_HOLD_MS = 800;
constexpr uint8_t  MAX_TRACE_STEPS   = 112;

bool      g_serpEnabled       = false;
bool      g_serpLoop          = false;
uint16_t  g_serpSpeedMs       = DEFAULT_SERP_MS;
bool      g_serpLoaded        = false;
bool      g_serpBannerActive  = false;
uint32_t  g_serpBannerUntil   = 0;

struct TraceStep {
    LedRef led;
    bool   isGare;
};

struct ExploreChain {
    uint8_t ligne;
    uint8_t gares[14];
    uint8_t len;
};

// Chaînes ordonnées de bout en bout (identiques au tracé physique PCB)
const ExploreChain EXPLORE_CHAINS[] = {
    { (uint8_t)LigneId::R1,   {26, 27, 11, 12, 13, 14, 15, 16, 17, 18}, 10 },
    { (uint8_t)LigneId::R2,   {26, 27, 11, 12, 13, 14, 15, 16, 17},      9 },
    { (uint8_t)LigneId::R3,   {1, 11, 12, 13},                           4 },
    { (uint8_t)LigneId::R4,   {0, 1, 11, 12, 13},                        5 },
    { (uint8_t)LigneId::R7,   {3, 2, 13},                                3 },
    { (uint8_t)LigneId::R8,   {9, 10, 11, 12, 2, 3, 21},                 7 },
    { (uint8_t)LigneId::R9,   {9, 10, 11, 12, 2, 3, 21, 20, 19},         9 },
    { (uint8_t)LigneId::R13,  {27, 26, 25},                              3 },
    { (uint8_t)LigneId::RE33, {6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}, 13 },
    { (uint8_t)LigneId::S5,   {25, 24, 23, 28},                          4 },
    { (uint8_t)LigneId::S5,   {20, 19, 23, 28},                          4 },
    { (uint8_t)LigneId::S30,  {27, 22, 21},                              3 },
    { (uint8_t)LigneId::S30,  {27, 5},                                   2 },
    { (uint8_t)LigneId::S40,  {12, 2, 3, 4, 5},                          5 },
    { (uint8_t)LigneId::S41,  {12, 2, 3, 4, 5},                          5 },
    { (uint8_t)LigneId::S52,  {21, 20, 19, 23, 28},                      5 },
    { (uint8_t)LigneId::S52,  {24, 23, 28},                              3 },
};
constexpr uint8_t NB_EXPLORE_CHAINS = sizeof(EXPLORE_CHAINS) / sizeof(EXPLORE_CHAINS[0]);

TraceStep g_traceSteps[MAX_TRACE_STEPS];
uint8_t   g_traceCount      = 0;
uint8_t   g_traceLigne      = 0xFF;
uint8_t   g_traceCurIdx     = 0;
bool      g_traceFinished   = true;
uint32_t  g_traceLastStepMs = 0;
uint32_t  g_traceFinishedMs = 0;

// Cache LED pour éviter de bloquer Core 1 (~30 ms) dans LedDriver::showAll()
// à chaque frame de 20 ms quand rien n'a changé sur les LEDs.
bool      g_forceLedRepaint          = true;
uint8_t   g_lastPaintedLigne         = 0xFF;
int       g_lastPaintedGareHighlight = -2;
bool      g_lastPaintedBlinkOn       = false;
LineColor g_lastPaintedColor         = {0, 0, 0};

// ---------------------------------------------------------------------------
// Persistance NVS (Carrousel + Serpentin)
// ---------------------------------------------------------------------------
bool g_carouselIntervalLoaded = false;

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
}

void saveCarouselInterval() {
    Preferences prefs;
    if (prefs.begin("trainboard", false)) {
        prefs.putUChar("car_sec", g_carouselIntervalSec);
        prefs.end();
    }
}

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
// Construction de la séquence ordonnée des LEDs d'une ligne pour le serpentin
// ---------------------------------------------------------------------------
uint8_t getOrderedSegLedsForLine(LigneId id, uint8_t gareA, uint8_t gareB,
                                 LedRef out[], uint8_t maxLeds) {
    uint8_t n = 0;

    auto matchLineSeg = [&](const Troncon& tr, uint8_t u, uint8_t v) -> bool {
        for (uint8_t l = 0; l < tr.nbLignes; l++) {
            if (tr.lignes[l].ligne != id) continue;
            uint8_t a = tr.lignes[l].idxGareAmont;
            uint8_t b = tr.lignes[l].idxGareAval;
            if ((a == u && b == v) || (a == v && b == u)) return true;
        }
        return false;
    };

    // Cas particulier 1 : PALE(3) <-> PAYE(21)
    if ((gareA == 3 && gareB == 21) || (gareA == 21 && gareB == 3)) {
        for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
            if (TRONCONS[t].led.bus == 0 && TRONCONS[t].led.index == 46 && matchLineSeg(TRONCONS[t], 3, 21)) {
                out[n++] = TRONCONS[t].led;
            }
        }
        for (int t = (int)NB_TRONCONS - 1; t >= 0 && n < maxLeds; t--) {
            if (TRONCONS[t].led.bus == 0 && TRONCONS[t].led.index != 46 && matchLineSeg(TRONCONS[t], 3, 21)) {
                out[n++] = TRONCONS[t].led;
            }
        }
        for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
            if (TRONCONS[t].led.bus == 2 && matchLineSeg(TRONCONS[t], 3, 21)) {
                out[n++] = TRONCONS[t].led;
            }
        }
        if (gareA == 21) {
            for (uint8_t i = 0; i < n / 2; i++) {
                LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
            }
        }
        return n;
    }

    // Cas particulier 2 : YVER(27) <-> RENE(11)
    if ((gareA == 27 && gareB == 11) || (gareA == 11 && gareB == 27)) {
        const uint8_t busOrder[3] = {3, 0, 1};
        for (uint8_t b = 0; b < 3; b++) {
            for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
                if (TRONCONS[t].led.bus == busOrder[b] && matchLineSeg(TRONCONS[t], 27, 11)) {
                    out[n++] = TRONCONS[t].led;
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

    // Cas particulier 3 : KERZ(23) ({3,10}) <-> HORS(28) ({3,249}) -> {3,9}..{3,0}
    if ((gareA == 23 && gareB == 28) || (gareA == 28 && gareB == 23)) {
        for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
            if (matchLineSeg(TRONCONS[t], 23, 28)) {
                out[n++] = TRONCONS[t].led;
            }
        }
        if (gareA == 23) {
            for (uint8_t i = 0; i < n / 2; i++) {
                LedRef tmp = out[i]; out[i] = out[n - 1 - i]; out[n - 1 - i] = tmp;
            }
        }
        return n;
    }

    for (uint8_t t = 0; t < NB_TRONCONS && n < maxLeds; t++) {
        if (matchLineSeg(TRONCONS[t], gareA, gareB)) {
            out[n++] = TRONCONS[t].led;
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

void pushTraceStep(LedRef led, bool isGare) {
    if (g_traceCount >= MAX_TRACE_STEPS) return;
    // Évite les doublons consécutifs (gare commune entre 2 tronçons)
    if (g_traceCount > 0 &&
        g_traceSteps[g_traceCount - 1].led.bus == led.bus &&
        g_traceSteps[g_traceCount - 1].led.index == led.index) {
        return;
    }
    g_traceSteps[g_traceCount++] = { led, isGare };
}

void buildTraceStepsForLigne(LigneId id) {
    g_traceCount = 0;
    g_traceLigne = (uint8_t)id;

    LedRef segBuf[40];
    for (uint8_t c = 0; c < NB_EXPLORE_CHAINS; c++) {
        const ExploreChain& ch = EXPLORE_CHAINS[c];
        if (ch.ligne != (uint8_t)id) continue;
        for (uint8_t s = 0; s + 1 < ch.len; s++) {
            uint8_t a = ch.gares[s];
            uint8_t b = ch.gares[s + 1];
            uint8_t sn = getOrderedSegLedsForLine(id, a, b, segBuf, 40);
            if (sn == 0) continue;
            if (a < NB_GARES && GARES[a].pivotAPI) pushTraceStep(GARES[a].led, true);
            for (uint8_t i = 0; i < sn; i++) pushTraceStep(segBuf[i], false);
            if (b < NB_GARES && GARES[b].pivotAPI) pushTraceStep(GARES[b].led, true);
        }
    }
}

void startSerpentin(LigneId id, uint32_t nowMs) {
    if (g_traceLigne != (uint8_t)id || g_traceCount == 0) {
        buildTraceStepsForLigne(id);
    }
    g_traceCurIdx     = 0;
    g_traceFinished   = (!g_serpEnabled || g_traceCount == 0);
    g_traceLastStepMs = nowMs;
    g_forceLedRepaint = true;
}

void invalidateDisplayCache() {
    g_lastDisplayedLigne    = 0xFF;
    g_lastDisplayedGare     = 0xFF;
    g_lastDisplayedTimerSec = 0xFF;
    g_lastDisplayedLevel    = (g_level == NavLevel::LIGNE) ? NavLevel::GARE : NavLevel::LIGNE;
}

void enterCarousel(uint32_t nowMs) {
    g_level                = NavLevel::CAROUSEL;
    g_carouselLigneIdx     = 0;
    g_carouselIntroActive  = true;
    g_carouselIntroStartMs = nowMs;
    g_carouselStepStartMs  = nowMs;
    startSerpentin((LigneId)g_carouselLigneIdx, nowMs);
    invalidateDisplayCache();
    DisplayDriver::showText("AUTO");
}

void updateCarouselTick(uint32_t nowMs) {
    if (g_carouselIntroActive) {
        if (nowMs - g_carouselIntroStartMs >= CAROUSEL_INTRO_MS) {
            g_carouselIntroActive = false;
            g_carouselStepStartMs = nowMs; // laisse à la 1re ligne toute sa durée
            g_lastDisplayedLigne  = 0xFF;
        }
        return;
    }
    // En mode serpentin, on laisse la ligne finir de se dessiner avant de décompter
    // le temps d'affichage complet (carouselSec).
    if (g_serpEnabled && !g_traceFinished) {
        g_carouselStepStartMs = nowMs;
        return;
    }
    uint32_t periodMs = (uint32_t)g_carouselIntervalSec * 1000UL;
    if (nowMs - g_carouselStepStartMs >= periodMs) {
        g_carouselStepStartMs = nowMs;
        g_carouselLigneIdx = (uint8_t)((g_carouselLigneIdx + 1) % NB_LIGNES);
        startSerpentin((LigneId)g_carouselLigneIdx, nowMs);
    }
}

// ---------------------------------------------------------------------------
// Helpers : LED de la ligne
// ---------------------------------------------------------------------------

// Allume toutes les LEDs appartenant à la ligne id (avec animation serpentin + traînée si active).
// gareHighlightIdx : si >= 0, fait clignoter cette gare en blanc (niveau GARE).
void paintLigne(LigneId id, int gareHighlightIdx, bool blinkOn, uint32_t nowMs) {
    LineColor c = colorForLigne(id, nowMs);

    // Si le serpentin est actif (en vue ligne ou carrousel) et en cours de tracé :
    if (g_serpEnabled && gareHighlightIdx < 0) {
        if (g_traceLigne != (uint8_t)id) {
            startSerpentin(id, nowMs);
        }
        // En mode boucle (vue ligne manuelle ou aperçu dans Settings), relance le serpentin après courte pause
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
                        // Tête du serpentin en blanc vif
                        LedDriver::setPixel(st.led.bus, st.led.index, 255, 255, 255);
                    } else if (st.isGare) {
                        // Gare traversée dans la traînée
                        LedDriver::setPixel(st.led.bus, st.led.index, c.r >> 1, c.g >> 1, c.b >> 1);
                    } else {
                        // Rail allumé dans la traînée
                        LedDriver::setPixel(st.led.bus, st.led.index, c.r, c.g, c.b);
                    }
                }
                LedDriver::showAll();
                return;
            }
            // Vient de terminer : force un repaint propre de la ligne complète (tête -> couleur ligne)
            g_forceLedRepaint = true;
        }
    }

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

    // Tronçons
    for (uint8_t t = 0; t < NB_TRONCONS; t++) {
        const Troncon& tr = TRONCONS[t];
        for (uint8_t l = 0; l < tr.nbLignes; l++) {
            if (tr.lignes[l].ligne == id) {
                LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
                break;
            }
        }
    }

    // Gares : allume dans la couleur de la ligne (ou blanc si blink actif)
    for (uint8_t g = 0; g < NB_GARES; g++) {
        const Gare& ga = GARES[g];
        if (!ga.pivotAPI) continue; // skip gare virtuelle HORS

        // Vérifie si cette gare est reliée à la ligne (via un tronçon adjacent)
        bool appartient = false;
        for (uint8_t t = 0; t < NB_TRONCONS && !appartient; t++) {
            const Troncon& tr = TRONCONS[t];
            for (uint8_t l = 0; l < tr.nbLignes; l++) {
                if (tr.lignes[l].ligne == id) {
                    if (tr.lignes[l].idxGareAmont == g ||
                        tr.lignes[l].idxGareAval  == g) {
                        appartient = true;
                        break;
                    }
                }
            }
        }

        if (!appartient) continue;

        if (gareHighlightIdx >= 0 && (uint8_t)gareHighlightIdx == g) {
            // Clignotement blanc pour la gare sélectionnée
            if (blinkOn) {
                LedDriver::setPixel(ga.led.bus, ga.led.index, 255, 255, 255);
            } else {
                LedDriver::setPixel(ga.led.bus, ga.led.index, 0, 0, 0);
            }
        } else {
            // Allume la gare dans la couleur de la ligne (atténuée 50 %)
            LedDriver::setPixel(ga.led.bus, ga.led.index,
                                c.r >> 1, c.g >> 1, c.b >> 1);
        }
    }

    LedDriver::showAll();
}

// Collecte tous les indices de gares référencés dans les tronçons de la ligne id.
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

// Reconstruit g_garesOfLigne[] pour la ligne id.
void buildGareList(LigneId id) {
    g_nbGaresOfLigne = collectGaresForLigne(id, g_garesOfLigne, MAX_GARES_PAR_LIGNE);
}

// Demandes thread-safe depuis l'interface Web (appliquées sur Core 1 dans doRender)
std::atomic<int8_t>  g_webReqLigne{-1};     // 0..NB_LIGNES-1 = ligne manuelle
std::atomic<bool>    g_webReqCarousel{false};
std::atomic<int8_t>  g_webReqGare{-2};      // -2 = aucun, -1 = toute la ligne, >=0 = index GARES[]
std::atomic<int8_t>  g_webReqSerpEn{-1};    // -1 = inchangé, 0 = OFF, 1 = ON
std::atomic<int8_t>  g_webReqSerpLoop{-1};  // -1 = inchangé, 0 = OFF, 1 = ON
std::atomic<int16_t> g_webReqSerpMs{-1};    // <=0 = inchangé, sinon 15..300 ms/LED
std::atomic<bool>    g_webReqSerpReplay{false};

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

void applyWebRequests(uint32_t nowMs) {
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
    }
}

// ---------------------------------------------------------------------------
// Rendu selon le niveau courant
// ---------------------------------------------------------------------------
void doRender() {
    uint32_t now = millis();
    applyWebRequests(now);

    if (g_introBannerActive) {
        if (now - g_introBannerStartMs >= INTRO_BANNER_DURATION_MS) {
            g_introBannerActive = false;
            invalidateDisplayCache(); // force l'affichage du nom de la ligne
        }
    }

    if (g_serpBannerActive && (int32_t)(now - g_serpBannerUntil) >= 0) {
        g_serpBannerActive = false;
        invalidateDisplayCache();
    }

    // Validation automatique du réglage de durée ou du menu Settings après 6s d'inactivité
    if (g_level == NavLevel::CAROUSEL_TIMER &&
        (now - g_timerEditLastActivityMs >= TIMER_EDIT_TIMEOUT_MS)) {
        saveCarouselInterval();
        g_level = NavLevel::CAROUSEL;
        g_carouselIntroActive = false;
        invalidateDisplayCache();
    } else if (g_level == NavLevel::SETTINGS &&
               (now - g_settingsLastActMs >= TIMER_EDIT_TIMEOUT_MS)) {
        saveSerpentinPrefs();
        saveCarouselInterval();
        g_level = g_levelBeforeSettings;
        g_carouselIntroActive = false;
        invalidateDisplayCache();
    }

    if (g_level == NavLevel::LIGNE) {
        LigneId id = (LigneId)g_ligneIdx;
        if (!g_introBannerActive && !g_serpBannerActive) {
            // Affichage du nom de la ligne une fois la bannière terminée ou annulée
            if (g_lastDisplayedLevel != NavLevel::LIGNE ||
                g_lastDisplayedLigne != g_ligneIdx) {
                DisplayDriver::showText(nomForLigne(id));
                g_lastDisplayedLevel = NavLevel::LIGNE;
                g_lastDisplayedLigne = g_ligneIdx;
            }
        }

        paintLigne(id, -1, true, now);

    } else if (g_level == NavLevel::GARE) {
        LigneId id = (LigneId)g_ligneIdx;
        // Clignotement
        if (now - g_blinkLast >= BLINK_PERIOD_MS) {
            g_blinkLast = now;
            g_blinkState = !g_blinkState;
        }

        uint8_t gareListVal = (g_nbGaresOfLigne > 0) ? g_gareListIdx : 0xFF;
        int gareIdx = (g_nbGaresOfLigne > 0)
                      ? (int)g_garesOfLigne[g_gareListIdx]
                      : -1;

        // Met à jour l'afficheur UNIQUEMENT si la gare sélectionnée a changé
        if (!g_serpBannerActive &&
            (g_lastDisplayedLevel != NavLevel::GARE ||
             g_lastDisplayedGare  != gareListVal)) {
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
            if (g_lastDisplayedLevel != NavLevel::CAROUSEL ||
                g_lastDisplayedLigne != g_carouselLigneIdx) {
                DisplayDriver::showText(nomForLigne(id));
                g_lastDisplayedLevel = NavLevel::CAROUSEL;
                g_lastDisplayedLigne = g_carouselLigneIdx;
            }
        }

        paintLigne(id, -1, true, now);

    } else if (g_level == NavLevel::CAROUSEL_TIMER) {
        // Le carrousel continue en arrière-plan pour visualiser directement la nouvelle vitesse
        updateCarouselTick(now);
        LigneId id = (LigneId)g_carouselLigneIdx;

        if (!g_serpBannerActive &&
            (g_lastDisplayedLevel    != NavLevel::CAROUSEL_TIMER ||
             g_lastDisplayedTimerSec != g_carouselIntervalSec)) {
            char buf[8];
            snprintf(buf, sizeof(buf), "T%2uS", (unsigned)g_carouselIntervalSec);
            DisplayDriver::showText(buf);
            g_lastDisplayedLevel    = NavLevel::CAROUSEL_TIMER;
            g_lastDisplayedTimerSec = g_carouselIntervalSec;
        }

        paintLigne(id, -1, true, now);

    } else { // NavLevel::SETTINGS (Page 0: Vitesse serpentin, Page 1: Boucle, Page 2: Durée carrousel)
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

} // namespace anon

// ===========================================================================
// Interface publique
// ===========================================================================
namespace ModeExplore {

void begin() {
    loadExplorePrefs();
    g_level                = NavLevel::LIGNE;
    g_ligneIdx             = 0;
    g_gareListIdx          = 0;
    g_carouselLigneIdx     = 0;
    g_carouselIntroActive  = false;
    g_serpBannerActive     = false;
    g_blinkLast            = millis();
    g_blinkState           = true;
    g_introBannerActive    = true;
    g_introBannerStartMs   = millis();
    startSerpentin((LigneId)g_ligneIdx, millis());
    invalidateDisplayCache();
    DisplayDriver::showScrolling("MODE LIGNE", 220);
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
    if (!g_carouselIntervalLoaded) loadExplorePrefs();
    return g_carouselIntervalSec;
}

void setCarouselIntervalSec(uint8_t sec, bool saveNvs) {
    if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
    if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
    g_carouselIntervalSec    = sec;
    g_carouselIntervalLoaded = true;
    if (saveNvs) saveCarouselInterval();
}

bool isSerpentinEnabled() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpEnabled;
}

bool isSerpentinLoop() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpLoop;
}

uint16_t getSerpentinSpeedMs() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpSpeedMs;
}

void getWebState(WebState& out) {
    NavLevel lvl = (g_level == NavLevel::SETTINGS) ? g_levelBeforeSettings : g_level;
    out.isCarousel       = (lvl == NavLevel::CAROUSEL || lvl == NavLevel::CAROUSEL_TIMER);
    out.activeLigneIdx   = out.isCarousel ? g_carouselLigneIdx : g_ligneIdx;
    if (lvl == NavLevel::GARE && g_nbGaresOfLigne > 0 && g_gareListIdx < g_nbGaresOfLigne) {
        out.selectedGareIdx = (int8_t)g_garesOfLigne[g_gareListIdx];
    } else {
        out.selectedGareIdx = -1;
    }
    out.carouselSec      = getCarouselIntervalSec();
    out.serpentinEnabled = isSerpentinEnabled();
    out.serpentinLoop    = isSerpentinLoop();
    out.serpentinMs      = getSerpentinSpeedMs();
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

static void displaySettingsPage() {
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

static void adjustCurrentSettingsPage(int delta) {
    if (delta == 0) return;
    if (!g_serpLoaded) loadExplorePrefs();
    uint32_t now = millis();
    g_settingsLastActMs = now;

    uint8_t activeL = (g_levelBeforeSettings == NavLevel::CAROUSEL)
                      ? g_carouselLigneIdx : g_ligneIdx;

    if (g_settingsPage == 0) {
        // Page 0 : Vitesse serpentin (SOFF, S 15 .. S300 ms/LED)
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
        // Page 1 : Serpentin en boucle (LOFF / L ON)
        g_serpLoop = (delta > 0) ? true : false;
        if (g_serpLoop && !g_serpEnabled) {
            g_serpEnabled = true;
        }
        saveSerpentinPrefs();
        if (g_serpEnabled) {
            startSerpentin((LigneId)activeL, now);
        } else {
            g_traceFinished   = true;
            g_forceLedRepaint = true;
        }
    } else {
        // Page 2 : Durée d'alternance Carrousel (T 1S .. T60S)
        int steps = (delta > 0) ? delta : -delta;
        int dir   = (delta > 0) ? 1 : -1;
        uint8_t val = g_carouselIntervalSec;
        for (int i = 0; i < steps; i++) {
            if (dir > 0) {
                if (val < 15) val++;
                else if (val < MAX_CAROUSEL_SEC) {
                    uint8_t nextVal = (uint8_t)(((val / 5) + 1) * 5);
                    val = (nextVal > MAX_CAROUSEL_SEC) ? MAX_CAROUSEL_SEC : nextVal;
                }
            } else {
                if (val > 15) {
                    uint8_t nextVal = (uint8_t)(((val - 1) / 5) * 5);
                    val = (nextVal < 15) ? 15 : nextVal;
                } else if (val > MIN_CAROUSEL_SEC) val--;
            }
        }
        g_carouselIntervalSec = val;
        saveCarouselInterval();
    }

    displaySettingsPage();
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
    }
}

void handleSerpentinDelta(int delta) {
    if (delta == 0) return;
    if (!g_serpLoaded) loadExplorePrefs();

    g_introBannerActive = false;
    g_serpBannerActive  = false;

    // Maintien Nav2 + rotation : ouvre le menu Settings du Mode Ligne (Page 0) si pas déjà ouvert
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
        // Scroll circulaire : R1..S52 (0..NB_LIGNES-1) + AUTO / Carrousel (NB_LIGNES)
        int total = (int)NB_LIGNES + 1;
        int next  = ((int)g_ligneIdx + delta) % total;
        if (next < 0) next += total;
        if (next == (int)NB_LIGNES) {
            enterCarousel(millis());
        } else {
            g_ligneIdx = (uint8_t)next;
            startSerpentin((LigneId)g_ligneIdx, millis());
        }

    } else if (g_level == NavLevel::CAROUSEL) {
        // Tourner l'encodeur quitte le carrousel et revient sur la ligne adjacente (R1 ou S52)
        int total = (int)NB_LIGNES + 1;
        int next  = ((int)NB_LIGNES + delta) % total;
        if (next < 0) next += total;
        if (next != (int)NB_LIGNES) {
            g_level               = NavLevel::LIGNE;
            g_ligneIdx            = (uint8_t)next;
            g_carouselIntroActive = false;
            startSerpentin((LigneId)g_ligneIdx, millis());
            invalidateDisplayCache();
        }

    } else if (g_level == NavLevel::CAROUSEL_TIMER) {
        // Réglage du temps d'alternance : pas de 1s de 1..15s, puis pas de 5s de 15..60s
        int steps = (delta > 0) ? delta : -delta;
        int dir   = (delta > 0) ? 1 : -1;
        uint8_t val = g_carouselIntervalSec;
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
        g_carouselIntervalSec     = val;
        g_timerEditLastActivityMs = millis();

    } else { // NavLevel::GARE
        // Scroll circulaire parmi les gares de la ligne
        if (g_nbGaresOfLigne == 0) return;
        int next = (int)g_gareListIdx + delta;
        next = ((next % (int)g_nbGaresOfLigne) + (int)g_nbGaresOfLigne) % (int)g_nbGaresOfLigne;
        g_gareListIdx = (uint8_t)next;
    }
}

void handleEncoderButton(ButtonEventType type) {
    if (g_introBannerActive) {
        g_introBannerActive = false;
        invalidateDisplayCache();
    }

    if (type == ButtonEventType::SHORT_PRESS) {
        g_serpBannerActive = false;
        if (g_level == NavLevel::SETTINGS) {
            handleSettingsOk();
        } else if (g_level == NavLevel::LIGNE) {
            // Entrer dans la sélection de gare pour cette ligne
            g_level = NavLevel::GARE;
            g_gareListIdx = 0;
            g_traceFinished = true;
            buildGareList((LigneId)g_ligneIdx);
            invalidateDisplayCache();
        } else if (g_level == NavLevel::GARE) {
            // Deuxième clic : retour au niveau ligne
            g_level = NavLevel::LIGNE;
            invalidateDisplayCache();
        } else if (g_level == NavLevel::CAROUSEL) {
            // Clic en mode AUTO : entrer dans le réglage de la durée d'alternance
            g_level                   = NavLevel::CAROUSEL_TIMER;
            g_carouselIntroActive     = false;
            g_timerEditLastActivityMs = millis();
            invalidateDisplayCache();
        } else { // NavLevel::CAROUSEL_TIMER
            // Deuxième clic : sauvegarder en NVS et revenir au carrousel
            saveCarouselInterval();
            g_level               = NavLevel::CAROUSEL;
            g_carouselIntroActive = false;
            invalidateDisplayCache();
        }
    } else { // LONG_PRESS
        if (g_level == NavLevel::SETTINGS) {
            saveSerpentinPrefs();
            saveCarouselInterval();
            g_level               = g_levelBeforeSettings;
            g_carouselIntroActive = false;
            invalidateDisplayCache();
        } else if (g_level == NavLevel::CAROUSEL_TIMER) {
            saveCarouselInterval();
            g_level               = NavLevel::CAROUSEL;
            g_carouselIntroActive = false;
            invalidateDisplayCache();
        } else {
            g_level               = NavLevel::LIGNE;
            g_carouselIntroActive = false;
            invalidateDisplayCache();
        }
    }
}

} // namespace ModeExplore
