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
 * - **Moteur Serpentin** : reconstruit via `EXPLORE_CHAINS[]` la séquence ordonnée des LEDs (gares +
 *   tronçons physiques) de bout en bout, puis allume la ligne LED par LED avec une tête blanche vive
 *   et une traînée colorée (vitesse réglable 15..300 ms/LED, mode coup unique ou boucle `SERP_LOOP_HOLD_MS`).
 * - **Menu Settings embarqué (`SETTINGS`, 3 pages)** : ouvert par maintien Nav2 + rotation :
 *   Page 0 = vitesse Serpentin (`SOFF`, `S 15`..`S300`), Page 1 = boucle (`LOFF`/`L ON`),
 *   Page 2 = durée du carrousel (`T 1S`..`T60S`). Validation par clic court ou timeout 6 s -> NVS.
 * - **Optimisation Core 1** : un cache d'état LED (`g_lastPainted*`) évite d'appeler `LedDriver::showAll()`
 *   (~30 ms bloquants sur les 4 bus RMT/NeoPixel) lorsqu'aucun pixel n'a changé.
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
/**
 * @brief Sous-états possibles à l'intérieur du Mode Exploration.
 */
enum class NavLevel : uint8_t {
    LIGNE,          ///< Sélection manuelle d'une ligne (R1..S52)
    GARE,           ///< Inspection des gares appartenant à la ligne sélectionnée
    ALL_LINES,      ///< Vue réseau complet ("TOUS") : lignes communes alternées toutes les 30 s
    CAROUSEL,       ///< Défilement automatique ("AUTO") de toutes les lignes
    CAROUSEL_TIMER, ///< Édition rapide de la durée d'alternance du carrousel ("T 3S".."T60S")
    SETTINGS        ///< Menu réglages 3 pages (0=Serpentin ms, 1=Boucle, 2=Carrousel s)
};

NavLevel  g_level               = NavLevel::LIGNE;
NavLevel  g_levelBeforeSettings = NavLevel::LIGNE; // Niveau auquel revenir en quittant SETTINGS
uint8_t   g_settingsPage        = 0;   // 0 = vitesse serpentin, 1 = boucle (L ON/LOFF), 2 = durée carrousel
uint32_t  g_settingsLastActMs   = 0;   // Horodatage de la dernière action dans SETTINGS (timeout 6 s)
uint8_t   g_ligneIdx            = 0;   // index dans LigneId (0..COUNT-1)
uint8_t   g_gareListIdx         = 0;   // index dans g_garesOfLigne[]

// Suivi de la dernière sélection affichée sur le 14 segments — évite de rappeler
// showScrolling/showText à chaque frame (ce qui remettrait le scroll à 0 toutes les 20 ms).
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
constexpr uint32_t CAROUSEL_INTRO_MS     = 900;  // Durée d'affichage du mot "AUTO" à l'entrée
constexpr uint32_t TIMER_EDIT_TIMEOUT_MS = 6000; // Auto-validation après 6 s sans action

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

// Nombre total de lignes RER Vaud
constexpr uint8_t NB_LIGNES = (uint8_t)LigneId::COUNT;

// ---------------------------------------------------------------------------
// Moteur Serpentin (tracé progressif LED par LED en laissant la traînée)
// ---------------------------------------------------------------------------
constexpr uint16_t DEFAULT_SERP_MS   = 45;   // Vitesse par défaut (ms/LED)
constexpr uint16_t MIN_SERP_MS       = 15;   // Vitesse maximale (très rapide)
constexpr uint16_t MAX_SERP_MS       = 300;  // Vitesse minimale (très lent)
constexpr uint32_t SERP_BANNER_MS    = 1800; // Durée de la bannière de confirmation Web ("SOFF"/"S 45")
constexpr uint32_t SERP_LOOP_HOLD_MS = 800;  // Pause ligne pleine avant relance en mode boucle
constexpr uint8_t  MAX_TRACE_STEPS   = 112;  // Capacité max de LEDs ordonnées pour une ligne

bool      g_serpEnabled       = false;
bool      g_serpLoop          = false;
uint16_t  g_serpSpeedMs       = DEFAULT_SERP_MS;
bool      g_serpLoaded        = false;
bool      g_serpBannerActive  = false;
uint32_t  g_serpBannerUntil   = 0;

/** @brief Une étape élémentaire du tracé Serpentin (LED physique + indicateur gare/rail). */
struct TraceStep {
    LedRef led;
    bool   isGare;
};

/** @brief Chaîne ordonnée de gares décrivant une branche complète d'une ligne pour le tracé progressif. */
struct ExploreChain {
    uint8_t ligne;
    uint8_t gares[14];
    uint8_t len;
};

// Chaînes ordonnées de bout en bout (identiques au tracé physique PCB ; certaines lignes en Y
// comme S5, S30 ou S52 comportent 2 chaînes parcourues séquentiellement).
const ExploreChain EXPLORE_CHAINS[] = {
    { (uint8_t)LigneId::R1,   {26, 27, 11, 12, 13, 14, 15, 16, 17, 18}, 10 },
    { (uint8_t)LigneId::R2,   {26, 27, 11, 12, 13, 14, 15, 16, 17, 18}, 10 },
    { (uint8_t)LigneId::R3,   {1, 11, 12, 13},                           4 },
    { (uint8_t)LigneId::R4,   {0, 1, 11, 12, 13},                        5 },
    { (uint8_t)LigneId::R7,   {3, 2, 13},                                3 },
    { (uint8_t)LigneId::R8,   {9, 10, 11, 12, 2, 3, 21},                 7 },
    { (uint8_t)LigneId::R9,   {9, 10, 11, 12, 2, 3, 21, 20, 19},         9 },
    { (uint8_t)LigneId::R13,  {27, 26, 25},                              3 },
    { (uint8_t)LigneId::RE33, {6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}, 13 },
    { (uint8_t)LigneId::S5,   {25, 24, 23, 28},                          4 },
    { (uint8_t)LigneId::S5,   {20, 19, 23, 28},                          4 },
    { (uint8_t)LigneId::S30,  {27, 22, 21, 5},                           4 },
    { (uint8_t)LigneId::S40,  {12, 2, 3, 4, 5},                          5 },
    { (uint8_t)LigneId::S41,  {12, 2, 3, 4, 5},                          5 },
    { (uint8_t)LigneId::S52,  {21, 20, 19, 23, 28},                      5 },
    { (uint8_t)LigneId::S52,  {24, 23, 28},                              3 },
};
constexpr uint8_t NB_EXPLORE_CHAINS = sizeof(EXPLORE_CHAINS) / sizeof(EXPLORE_CHAINS[0]);

// Buffer et curseurs d'avancement du Serpentin pour la ligne courante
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
// Persistance NVS (Carrousel + Serpentin dans le namespace "trainboard")
// ---------------------------------------------------------------------------
bool g_carouselIntervalLoaded = false;

/**
 * @brief Charge depuis la mémoire flash NVS les réglages Carrousel (`car_sec`) et Serpentin (`serp_*`).
 */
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

/** @brief Sauvegarde la durée d'alternance du carrousel (`car_sec`) en NVS. */
void saveCarouselInterval() {
    Preferences prefs;
    if (prefs.begin("trainboard", false)) {
        prefs.putUChar("car_sec", g_carouselIntervalSec);
        prefs.end();
    }
}

/** @brief Sauvegarde les réglages du Serpentin (`serp_en`, `serp_lp`, `serp_ms`) en NVS. */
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
/**
 * @brief Extrait dans l'ordre géographique `gareA -> gareB` les LEDs physiques d'un tronçon de la ligne `id`.
 *
 * Gère les mêmes 3 particularités de câblage multi-bus / inversé du PCB que `ModeLive` :
 * `PALE(3)<->PAYE(21)`, `YVER(27)<->RENE(11)` et `KERZ(23)<->HORS(28)`, puis applique une
 * heuristique d'orientation sur la proximité des indices LED avec `GARES[gareA]` / `GARES[gareB]`.
 */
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

    // Cas particulier 1 : PALE(3) <-> PAYE(21) (jonction {0,46} + Bus 0 décroissant + Bus 2)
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

    // Cas particulier 2 : YVER(27) <-> RENE(11) (traverse Bus 3, puis Bus 0, puis Bus 1)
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

    // Cas général : collecte des LEDs du couple (gareA, gareB) puis inversion si nécessaire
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
    } else if (out[0].bus == ledB.bus && out[n - 1].bus == ledB.bus) {
        int d0 = abs((int)out[0].index - (int)ledB.index);
        int d1 = abs((int)out[n - 1].index - (int)ledB.index);
        if (d0 < d1) reverse = true;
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

/** @brief Ajoute une LED à la fin de `g_traceSteps[]` en ignorant les doublons consécutifs. */
void pushTraceStep(LedRef led, bool isGare) {
    if (g_traceCount >= MAX_TRACE_STEPS) return;
    // Évite les doublons consécutifs (gare commune entre 2 tronçons adjacents)
    if (g_traceCount > 0 &&
        g_traceSteps[g_traceCount - 1].led.bus == led.bus &&
        g_traceSteps[g_traceCount - 1].led.index == led.index) {
        return;
    }
    g_traceSteps[g_traceCount++] = { led, isGare };
}

/**
 * @brief Construit la séquence complète `g_traceSteps[]` (gares + rails) pour la ligne `id`.
 */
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

/**
 * @brief Démarre (ou relance) l'animation Serpentin depuis la première LED de la ligne `id`.
 */
void startSerpentin(LigneId id, uint32_t nowMs) {
    if (g_traceLigne != (uint8_t)id || g_traceCount == 0) {
        buildTraceStepsForLigne(id);
    }
    g_traceCurIdx     = 0;
    g_traceFinished   = (!g_serpEnabled || g_traceCount == 0);
    g_traceLastStepMs = nowMs;
    g_forceLedRepaint = true;
}

/**
 * @brief Invalide le cache de l'afficheur 14 segments pour forcer une mise à jour au prochain `doRender()`.
 */
void invalidateDisplayCache() {
    g_lastDisplayedLigne    = 0xFF;
    g_lastDisplayedGare     = 0xFF;
    g_lastDisplayedTimerSec = 0xFF;
    g_lastDisplayedLevel    = (g_level == NavLevel::LIGNE) ? NavLevel::GARE : NavLevel::LIGNE;
}

/**
 * @brief Bascule dans le mode Carrousel automatique (`AUTO`) à partir de la première ligne (R1).
 */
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

/**
 * @brief Fait avancer la minuterie du Carrousel et passe à la ligne suivante à échéance.
 *
 * Tant que la bannière `"AUTO"` est affichée ou que le Serpentin n'a pas fini de dessiner
 * la ligne courante, le chrono est figé pour garantir la pleine durée d'exposition configurée.
 */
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
// Helpers : rendu LED de la ligne (plein ou animation Serpentin + cache)
// ---------------------------------------------------------------------------

/**
 * @brief Peint les LEDs de la ligne `id` (en mode statique complet ou en animation Serpentin).
 *
 * Fonctionnement :
 * 1. Si le Serpentin est actif et qu'aucune gare n'est focalisée (`gareHighlightIdx < 0`),
 *    fait avancer l'index `g_traceCurIdx` selon `g_serpSpeedMs`, relance le tracé après
 *    `SERP_LOOP_HOLD_MS` si le mode boucle est actif, et dessine la traînée (tête en blanc
 *    pur, rails en couleur pleine, gares à 50 % d'intensité).
 * 2. Une fois le tracé terminé (ou si le Serpentin est désactivé), compare l'état courant au
 *    cache `g_lastPainted*` afin de court-circuiter `LedDriver::showAll()` (~30 ms) dès que
 *    rien n'a changé.
 * 3. Si `gareHighlightIdx >= 0`, la gare ciblée clignote en blanc pur selon `blinkOn`.
 */
void paintLigne(LigneId id, int gareHighlightIdx, bool blinkOn, uint32_t nowMs) {
    LineColor c = colorForLigne(id, nowMs);

    // 1) Branche animation Serpentin (vue ligne, carrousel ou aperçu Settings)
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
            // Avancement temporel indépendant du framerate (rattrape plusieurs pas si une frame a tardé)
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
                // Court-circuit cache pendant la progression du Serpentin entre deux pas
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
                        // Gare traversée dans la traînée (atténuée 50 % pour contraster avec les rails)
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

/**
 * @brief Collecte sans doublon les indices `GARES[]` de toutes les gares physiques desservies par la ligne `id`.
 */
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

/** @brief Reconstruit le tableau interne `g_garesOfLigne[]` pour la ligne `id`. */
void buildGareList(LigneId id) {
    g_nbGaresOfLigne = collectGaresForLigne(id, g_garesOfLigne, MAX_GARES_PAR_LIGNE);
}

// Boîtes aux lettres atomiques Core 0 (Web) -> Core 1 (`applyWebRequests`)
std::atomic<int8_t>  g_webReqLigne{-1};     // 0..NB_LIGNES-1 = ligne manuelle
std::atomic<bool>    g_webReqAllLines{false};
std::atomic<bool>    g_webReqCarousel{false};
std::atomic<int8_t>  g_webReqGare{-2};      // -2 = aucun, -1 = toute la ligne, >=0 = index GARES[]
std::atomic<int8_t>  g_webReqSerpEn{-1};    // -1 = inchangé, 0 = OFF, 1 = ON
std::atomic<int8_t>  g_webReqSerpLoop{-1};  // -1 = inchangé, 0 = OFF, 1 = ON
std::atomic<int16_t> g_webReqSerpMs{-1};    // <=0 = inchangé, sinon 15..300 ms/LED
std::atomic<bool>    g_webReqSerpReplay{false};

// Cache spécifique pour la vue réseau complet ("TOUS") avec alternance 30 s sur lignes communes
constexpr uint32_t SHARED_LINE_ALT_MS = 30000UL;
uint32_t g_lastAllLinesSlot   = 0xFFFFFFFF;
uint32_t g_lastAllLinesBiSlot = 0xFFFFFFFF;

/**
 * @brief Peint l'ensemble du réseau RER Vaud simultanément ("TOUS") :
 *        chaque tronçon ou gare partagé par plusieurs lignes alterne ses couleurs
 *        toutes les 30 secondes (exigence du cahier des charges `Directives_merged`).
 */
void paintAllLines(uint32_t nowMs) {
    uint32_t slot30s = nowMs / SHARED_LINE_ALT_MS;
    uint32_t biPer   = g_ligneAlternationPeriodMs ? g_ligneAlternationPeriodMs : LIGNE_ALTERNATION_PERIOD_MS;
    uint32_t biSlot  = nowMs / biPer;

    if (!g_forceLedRepaint &&
        g_lastPaintedLigne == 0xFE &&
        slot30s == g_lastAllLinesSlot &&
        biSlot == g_lastAllLinesBiSlot) {
        return;
    }

    LedDriver::clearAll();

    // 1) Tronçons (rails SMD) : alternance 30 s sur les segments partagés (`nbLignes > 1`)
    for (uint8_t t = 0; t < NB_TRONCONS; t++) {
        const Troncon& tr = TRONCONS[t];
        if (tr.nbLignes == 0) continue;
        LigneId lg = tr.lignes[slot30s % tr.nbLignes].ligne;
        LineColor c = colorForLigne(lg, nowMs);
        LedDriver::setPixel(tr.led.bus, tr.led.index, c.r, c.g, c.b);
    }

    // 2) Gares physiques (THT) : collecte les lignes desservant chaque gare, alternance 30 s à 50 %
    for (uint8_t g = 0; g < NB_GARES; g++) {
        if (!GARES[g].pivotAPI) continue;
        uint8_t lines[16];
        uint8_t nb = 0;
        for (uint8_t t = 0; t < NB_TRONCONS; t++) {
            for (uint8_t l = 0; l < TRONCONS[t].nbLignes; l++) {
                if (TRONCONS[t].lignes[l].idxGareAmont == g ||
                    TRONCONS[t].lignes[l].idxGareAval  == g) {
                    uint8_t lg = (uint8_t)TRONCONS[t].lignes[l].ligne;
                    bool exists = false;
                    for (uint8_t k = 0; k < nb; k++) {
                        if (lines[k] == lg) { exists = true; break; }
                    }
                    if (!exists && nb < 16) lines[nb++] = lg;
                }
            }
        }
        if (nb > 0) {
            LineColor c = colorForLigne((LigneId)lines[slot30s % nb], nowMs);
            LedDriver::setPixel(GARES[g].led.bus, GARES[g].led.index, c.r / 2, c.g / 2, c.b / 2);
        }
    }

    LedDriver::showAll();
    g_forceLedRepaint    = false;
    g_lastPaintedLigne   = 0xFE;
    g_lastAllLinesSlot   = slot30s;
    g_lastAllLinesBiSlot = biSlot;
}

/**
 * @brief Affiche brièvement (1,8 s) le retour visuel Serpentin (`"SOFF"` ou `"S 45"` / `"S160"`) sur le 14 segments.
 */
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

/**
 * @brief Consomme et applique sur Core 1 toutes les commandes atomiques postées depuis l'interface Web.
 *
 * Traite dans l'ordre : réglages/replay Serpentin (avec persistance NVS), activation du Carrousel,
 * sélection directe d'une ligne, puis sélection/désélection d'une gare sur la ligne active.
 */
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

    if (g_webReqAllLines.exchange(false)) {
        g_introBannerActive   = false;
        g_carouselIntroActive = false;
        g_serpBannerActive    = false;
        g_level               = NavLevel::ALL_LINES;
        g_traceFinished       = true;
        g_forceLedRepaint     = true;
        invalidateDisplayCache();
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
// Boucle de rendu principale selon l'état `g_level` courant
// ---------------------------------------------------------------------------
/**
 * @brief Exécute un cycle de rendu complet du Mode Exploration sur Core 1.
 *
 * Gère les requêtes Web, l'expiration des bannières temporaires, l'auto-validation
 * après 6 s des menus d'édition (`CAROUSEL_TIMER`, `SETTINGS`), puis délègue la
 * mise à jour du 14 segments et des LEDs à la branche correspondant à `g_level`.
 */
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
        // Clignotement blanc de la gare focalisée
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

    } else if (g_level == NavLevel::ALL_LINES) {
        if (!g_introBannerActive && !g_serpBannerActive) {
            if (g_lastDisplayedLevel != NavLevel::ALL_LINES) {
                DisplayDriver::showText("TOUS");
                g_lastDisplayedLevel = NavLevel::ALL_LINES;
            }
        }
        paintAllLines(now);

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
        // Laisse l'aperçu visuel (ligne courante ou carrousel) s'animer en direct pendant les réglages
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
// Interface publique ModeExplore
// ===========================================================================
namespace ModeExplore {

/**
 * @brief Initialise le Mode Exploration lors de son activation par ModeManager.
 *
 * Charge les préférences NVS (Carrousel + Serpentin), démarre sur la première ligne (R1)
 * avec la bannière défilante `"MODE LIGNE"` pendant 5 s, puis exécute un premier rendu.
 */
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
    uint16_t speed = g_settings.scrollSpeedMs ? g_settings.scrollSpeedMs : 220;
    DisplayDriver::showScrolling("MODE LIGNE", speed);
    doRender();
}

/** @brief Point d'entrée de rendu périodique appelé par la boucle Core 1. */
void render() {
    doRender();
}

/** @brief Force le redessin complet des LEDs et de l'afficheur 14 segments (ex. changement de luminosité). */
void refreshDisplay() {
    g_introBannerActive   = false;
    g_carouselIntroActive = false;
    g_serpBannerActive    = false;
    g_forceLedRepaint     = true;
    invalidateDisplayCache();
    doRender();
}

/** @brief Retourne l'intervalle d'alternance du Carrousel en secondes (charge la NVS si besoin). */
uint8_t getCarouselIntervalSec() {
    if (!g_carouselIntervalLoaded) loadExplorePrefs();
    return g_carouselIntervalSec;
}

/** @brief Met à jour l'intervalle du Carrousel (borné 1..60 s) avec sauvegarde NVS optionnelle. */
void setCarouselIntervalSec(uint8_t sec, bool saveNvs) {
    if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
    if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
    g_carouselIntervalSec    = sec;
    g_carouselIntervalLoaded = true;
    if (saveNvs) saveCarouselInterval();
}

/** @brief Retourne `true` si l'animation Serpentin est activée. */
bool isSerpentinEnabled() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpEnabled;
}

/** @brief Retourne `true` si l'animation Serpentin boucle automatiquement. */
bool isSerpentinLoop() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpLoop;
}

/** @brief Retourne la vitesse du Serpentin en ms/LED (15..300 ms). */
uint16_t getSerpentinSpeedMs() {
    if (!g_serpLoaded) loadExplorePrefs();
    return g_serpSpeedMs;
}

/**
 * @brief Capture l'état courant du Mode Exploration pour l'endpoint `/api/mode_ctrl` (Core 0).
 */
void getWebState(WebState& out) {
    NavLevel lvl = (g_level == NavLevel::SETTINGS) ? g_levelBeforeSettings : g_level;
    out.isCarousel       = (lvl == NavLevel::CAROUSEL || lvl == NavLevel::CAROUSEL_TIMER);
    out.isAllLines       = (lvl == NavLevel::ALL_LINES);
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

/** @brief Expose `collectGaresForLigne()` au serveur Web pour construire la liste des chips de gares. */
uint8_t getGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut) {
    return collectGaresForLigne(id, out, maxOut);
}

/** @brief Poste une demande atomique de sélection de ligne manuelle depuis le Web. */
void requestSelectLigne(uint8_t ligneIdx) {
    if (ligneIdx < NB_LIGNES) {
        g_webReqCarousel.store(false);
        g_webReqAllLines.store(false);
        g_webReqLigne.store((int8_t)ligneIdx);
    }
}

/** @brief Poste une demande atomique de démarrage du Carrousel `AUTO` depuis le Web. */
void requestStartCarousel() {
    g_webReqLigne.store(-1);
    g_webReqAllLines.store(false);
    g_webReqCarousel.store(true);
}

/** @brief Poste une demande atomique d'activation de la vue réseau complet (`TOUS`, alternance 30 s). */
void requestAllLines() {
    g_webReqLigne.store(-1);
    g_webReqCarousel.store(false);
    g_webReqAllLines.store(true);
}

/** @brief Poste une demande atomique de sélection/désélection de gare depuis le Web. */
void requestSelectGare(int8_t gareIdx) {
    g_webReqGare.store(gareIdx);
}

/** @brief Poste une demande atomique de configuration / replay du Serpentin depuis le Web. */
void requestSetSerpentin(int8_t enabled, int16_t speedMs, bool replay, int8_t loop) {
    if (enabled >= 0) g_webReqSerpEn.store(enabled ? 1 : 0);
    if (loop >= 0)    g_webReqSerpLoop.store(loop ? 1 : 0);
    if (speedMs > 0)  g_webReqSerpMs.store(speedMs);
    if (replay)       g_webReqSerpReplay.store(true);
}

/** @brief Indique à ModeManager si le menu embarqué Settings (3 pages) est ouvert. */
bool isInSettingsMenu() {
    return (g_level == NavLevel::SETTINGS);
}

/**
 * @brief Affiche sur le 14 segments la valeur de la page active du menu Settings :
 *        Page 0 = `"SOFF"` / `"S 45"` / `"S160"`, Page 1 = `"LOFF"` / `"L ON"`, Page 2 = `"T 3S"`..`"T60S"`.
 */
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

/**
 * @brief Ajuste le paramètre de la page courante du menu Settings selon `delta`, sauvegarde en NVS
 *        et relance immédiatement l'aperçu visuel sur les LEDs.
 *
 * - **Page 0 (Vitesse Serpentin)** : parcourt la table non-linéaire `PRESETS[]` (`OFF`, `15`..`300` ms/LED).
 * - **Page 1 (Boucle Serpentin)** : rotation droite = `L ON` (active aussi le Serpentin si éteint), gauche = `LOFF`.
 * - **Page 2 (Durée Carrousel)** : pas fin de 1 s entre 1 et 15 s, puis pas de 5 s entre 15 et 60 s.
 */
static void adjustCurrentSettingsPage(int delta) {
    if (delta == 0) return;
    if (!g_serpLoaded) loadExplorePrefs();
    uint32_t now = millis();
    g_settingsLastActMs = now;

    uint8_t activeL = (g_levelBeforeSettings == NavLevel::CAROUSEL)
                      ? g_carouselLigneIdx : g_ligneIdx;

    if (g_settingsPage == 0) {
        // Page 0 : Vitesse serpentin (SOFF, S 15 .. S300 ms/LED) via paliers ergonomiques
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

/**
 * @brief Valide la page courante du menu Settings (clic court Encodeur ou Nav2) :
 *        passe Page 0 -> Page 1 -> Page 2, puis sauvegarde en NVS et revient au niveau précédent.
 */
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

/**
 * @brief Geste « maintien Nav2 + rotation encodeur » : ouvre le menu Settings (Page 0) et ajuste.
 */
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

/**
 * @brief Traite une rotation de l'encodeur rotatif selon le niveau courant (`g_level`).
 *
 * - `SETTINGS` : ajuste la page courante du menu réglages.
 * - `LIGNE` : défilement circulaire sur les 14 lignes + 1 position supplémentaire pour entrer en `CAROUSEL`.
 * - `CAROUSEL` : quitte le mode automatique et revient sur la ligne adjacente (`R1` ou `S52`).
 * - `CAROUSEL_TIMER` : ajuste la durée d'alternance (1..15 s pas de 1 s, 15..60 s pas de 5 s).
 * - `GARE` : défilement circulaire parmi les gares physiques desservies par la ligne active.
 */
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

    if (g_level == NavLevel::LIGNE || g_level == NavLevel::ALL_LINES || g_level == NavLevel::CAROUSEL) {
        // Scroll circulaire : R1..S52 (0..NB_LIGNES-1) + TOUS / réseau 30 s (NB_LIGNES) + AUTO / Carrousel (NB_LIGNES+1)
        int curSlot = (g_level == NavLevel::ALL_LINES) ? (int)NB_LIGNES
                    : (g_level == NavLevel::CAROUSEL)  ? ((int)NB_LIGNES + 1)
                    : (int)g_ligneIdx;
        int total = (int)NB_LIGNES + 2;
        int next  = (curSlot + delta) % total;
        if (next < 0) next += total;
        if (next == (int)NB_LIGNES) {
            g_level               = NavLevel::ALL_LINES;
            g_carouselIntroActive = false;
            g_traceFinished       = true;
            g_forceLedRepaint     = true;
            invalidateDisplayCache();
        } else if (next == (int)NB_LIGNES + 1) {
            enterCarousel(millis());
        } else {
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

/**
 * @brief Traite un appui court ou long sur le bouton de l'encodeur rotatif.
 *
 * - **Appui court** : bascule `LIGNE <-> GARE`, `CAROUSEL <-> CAROUSEL_TIMER`, ou avance dans `SETTINGS`.
 * - **Appui long** : sauvegarde et ferme immédiatement `SETTINGS` ou `CAROUSEL_TIMER`, ou ramène au niveau `LIGNE`.
 */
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
        } else if (g_level == NavLevel::ALL_LINES) {
            // Clic en mode TOUS : force l'avance visuelle / revient sur R1
            g_level = NavLevel::LIGNE;
            startSerpentin((LigneId)g_ligneIdx, millis());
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
