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
enum class NavLevel : uint8_t { LIGNE, GARE, CAROUSEL, CAROUSEL_TIMER };

NavLevel  g_level        = NavLevel::LIGNE;
uint8_t   g_ligneIdx     = 0;   // index dans LigneId (0..COUNT-1)
uint8_t   g_gareListIdx  = 0;   // index dans g_garesOfLigne[]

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
// Persistance NVS du temps d'alternance du carrousel
// ---------------------------------------------------------------------------
bool g_carouselIntervalLoaded = false;

void loadCarouselInterval() {
    Preferences prefs;
    if (prefs.begin("trainboard", true)) {
        uint8_t sec = prefs.getUChar("car_sec", DEFAULT_CAROUSEL_SEC);
        prefs.end();
        if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
        if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
        g_carouselIntervalSec = sec;
    } else {
        g_carouselIntervalSec = DEFAULT_CAROUSEL_SEC;
    }
    g_carouselIntervalLoaded = true;
}

void saveCarouselInterval() {
    Preferences prefs;
    if (prefs.begin("trainboard", false)) {
        prefs.putUChar("car_sec", g_carouselIntervalSec);
        prefs.end();
    }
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
    uint32_t periodMs = (uint32_t)g_carouselIntervalSec * 1000UL;
    if (nowMs - g_carouselStepStartMs >= periodMs) {
        g_carouselStepStartMs = nowMs;
        g_carouselLigneIdx = (uint8_t)((g_carouselLigneIdx + 1) % NB_LIGNES);
    }
}

// ---------------------------------------------------------------------------
// Helpers : LED de la ligne
// ---------------------------------------------------------------------------

// Cache LED pour éviter de bloquer Core 1 (~30 ms) dans LedDriver::showAll()
// à chaque frame de 20 ms quand rien n'a changé sur les LEDs.
bool      g_forceLedRepaint          = true;
uint8_t   g_lastPaintedLigne         = 0xFF;
int       g_lastPaintedGareHighlight = -2;
bool      g_lastPaintedBlinkOn       = false;
LineColor g_lastPaintedColor         = {0, 0, 0};

// Allume toutes les LEDs appartenant à la ligne id.
// gareHighlightIdx : si >= 0, fait clignoter cette gare en blanc (niveau GARE).
void paintLigne(LigneId id, int gareHighlightIdx, bool blinkOn, uint32_t nowMs) {
    LineColor c = colorForLigne(id, nowMs);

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
std::atomic<int8_t> g_webReqLigne{-1};     // 0..NB_LIGNES-1 = ligne manuelle
std::atomic<bool>   g_webReqCarousel{false};
std::atomic<int8_t> g_webReqGare{-2};      // -2 = aucun, -1 = toute la ligne, >=0 = index GARES[]

void applyWebRequests(uint32_t nowMs) {
    if (g_webReqCarousel.exchange(false)) {
        g_introBannerActive = false;
        enterCarousel(nowMs);
        g_forceLedRepaint = true;
    }
    int8_t reqL = g_webReqLigne.exchange(-1);
    if (reqL >= 0 && reqL < (int8_t)NB_LIGNES) {
        g_introBannerActive   = false;
        g_carouselIntroActive = false;
        g_level               = NavLevel::LIGNE;
        g_ligneIdx            = (uint8_t)reqL;
        g_forceLedRepaint     = true;
        invalidateDisplayCache();
    }
    int8_t reqG = g_webReqGare.exchange(-2);
    if (reqG != -2) {
        g_introBannerActive   = false;
        g_carouselIntroActive = false;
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

    // Validation automatique du réglage de durée après 6s d'inactivité
    if (g_level == NavLevel::CAROUSEL_TIMER &&
        (now - g_timerEditLastActivityMs >= TIMER_EDIT_TIMEOUT_MS)) {
        saveCarouselInterval();
        g_level = NavLevel::CAROUSEL;
        g_carouselIntroActive = false;
        invalidateDisplayCache();
    }

    if (g_level == NavLevel::LIGNE) {
        LigneId id = (LigneId)g_ligneIdx;
        if (!g_introBannerActive) {
            // Affichage du nom de la ligne une fois la bannière de 5s terminée ou annulée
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
        if (g_lastDisplayedLevel != NavLevel::GARE ||
            g_lastDisplayedGare  != gareListVal) {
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

        if (!g_carouselIntroActive) {
            if (g_lastDisplayedLevel != NavLevel::CAROUSEL ||
                g_lastDisplayedLigne != g_carouselLigneIdx) {
                DisplayDriver::showText(nomForLigne(id));
                g_lastDisplayedLevel = NavLevel::CAROUSEL;
                g_lastDisplayedLigne = g_carouselLigneIdx;
            }
        }

        paintLigne(id, -1, true, now);

    } else { // NavLevel::CAROUSEL_TIMER
        // Le carrousel continue en arrière-plan pour visualiser directement la nouvelle vitesse
        updateCarouselTick(now);
        LigneId id = (LigneId)g_carouselLigneIdx;

        if (g_lastDisplayedLevel    != NavLevel::CAROUSEL_TIMER ||
            g_lastDisplayedTimerSec != g_carouselIntervalSec) {
            char buf[8];
            snprintf(buf, sizeof(buf), "T%2uS", (unsigned)g_carouselIntervalSec);
            DisplayDriver::showText(buf);
            g_lastDisplayedLevel    = NavLevel::CAROUSEL_TIMER;
            g_lastDisplayedTimerSec = g_carouselIntervalSec;
        }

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
    loadCarouselInterval();
    g_level                = NavLevel::LIGNE;
    g_ligneIdx             = 0;
    g_gareListIdx          = 0;
    g_carouselLigneIdx     = 0;
    g_carouselIntroActive  = false;
    g_blinkLast            = millis();
    g_blinkState           = true;
    g_introBannerActive    = true;
    g_introBannerStartMs   = millis();
    g_forceLedRepaint      = true;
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
    g_forceLedRepaint     = true;
    invalidateDisplayCache();
    doRender();
}

uint8_t getCarouselIntervalSec() {
    if (!g_carouselIntervalLoaded) loadCarouselInterval();
    return g_carouselIntervalSec;
}

void setCarouselIntervalSec(uint8_t sec, bool saveNvs) {
    if (sec < MIN_CAROUSEL_SEC) sec = MIN_CAROUSEL_SEC;
    if (sec > MAX_CAROUSEL_SEC) sec = MAX_CAROUSEL_SEC;
    g_carouselIntervalSec    = sec;
    g_carouselIntervalLoaded = true;
    if (saveNvs) saveCarouselInterval();
}

void getWebState(WebState& out) {
    NavLevel lvl = g_level;
    out.isCarousel     = (lvl == NavLevel::CAROUSEL || lvl == NavLevel::CAROUSEL_TIMER);
    out.activeLigneIdx = out.isCarousel ? g_carouselLigneIdx : g_ligneIdx;
    if (lvl == NavLevel::GARE && g_nbGaresOfLigne > 0 && g_gareListIdx < g_nbGaresOfLigne) {
        out.selectedGareIdx = (int8_t)g_garesOfLigne[g_gareListIdx];
    } else {
        out.selectedGareIdx = -1;
    }
    out.carouselSec = getCarouselIntervalSec();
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

void handleEncoderDelta(int delta) {
    if (g_introBannerActive) {
        g_introBannerActive = false;
        invalidateDisplayCache();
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
        if (g_level == NavLevel::LIGNE) {
            // Entrer dans la sélection de gare pour cette ligne
            g_level = NavLevel::GARE;
            g_gareListIdx = 0;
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
        if (g_level == NavLevel::CAROUSEL_TIMER) {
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
