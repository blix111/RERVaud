// =============================================================================
// task_core1_ui.cpp — Tâche temps réel d'interface utilisateur et de rendu (Core 1)
// =============================================================================
// Rôle :
//   Boucle principale de l'interface physique du TrainBoard, épinglée sur Core 1
//   (pile 8 Ko, priorité 1). Assure à chaque itération (cadence 200 Hz / 5 ms) :
//     1. L'échantillonnage des boutons et de l'encodeur (`ButtonInput::poll()`).
//     2. Le routage des événements bouton et rotations vers `ModeManager` et le
//        mode actif (`ModeLive`, `ModeExplore`, `ModePax`, `ModePmr`, `BRIGHTNESS`).
//     3. L'application thread-safe des commandes asynchrones issues du Web
//        (changement de mode `g_requestedMode`, luminosités `g_pending*Bright`)
//        afin que Core 1 reste l'unique maître des bus matériels RMT et I2C.
//     4. La détection des transitions de mode et le rendu LEDs/afficheur bridé
//        à 50 Hz max (toutes les 20 ms), suspendu si `g_studioLedOverride == true`.
// =============================================================================

#include <Arduino.h>
#include "button_input.h"
#include "mode_manager.h"
#include "display_driver.h"
#include "led_driver.h"
#include "mode_explore.h"
#include "mode_pax.h"
#include "mode_pmr.h"
#include "mode_live.h"
#include "shared_state.h"
#include "calib_tool.h"

/// Point d'entrée de la tâche FreeRTOS `core1_ui` (ne retourne jamais).
void taskCore1Ui(void* param) {
  (void)param;

  // Valeur sentinelle invalide : garantit que le premier passage dans la boucle
  // détecte `cur != lastMode` et initialise proprement le mode de départ (`LIVE`).
  Mode lastMode = (Mode)0xFF;
  uint32_t lastRenderTime = 0;         // Horodatage du dernier rendu 50 Hz
  uint32_t lastBrightnessActivity = 0; // Dernière action dans `BRIGHTNESS` (timeout 15 s)
  uint8_t lastBrightPage = 0;          // Détection de bascule page 0 (LED) <-> page 1 (afficheur)

  // Formate et affiche sur le 14 segments la valeur de la page active du menu `BRIGHTNESS` :
  //   - Page 0 (LEDs)      : `"b 15%"` ou `"100%"` (4 caractères exacts)
  //   - Page 1 (afficheur) : `"d 4 "` (niveau matériel HT16K33 de 0 à 15)
  auto showBrightnessPage = []() {
    char buf[8];
    if (ModeManager::brightnessPage() == 0) {
      uint8_t p = LedDriver::getBrightnessPercent();
      if (p >= 100) snprintf(buf, sizeof(buf), "100%%");
      else snprintf(buf, sizeof(buf), "b%2d%%", p);
    } else {
      snprintf(buf, sizeof(buf), "d%2d ", DisplayDriver::getBrightness());
    }
    DisplayDriver::showText(buf);
  };

  for (;;) {
    // --- 0. Passerelle USB WebSerial Studio (exécutée sur la même tâche que RMT/I2C) ---
    CalibTool::pollBackground();

    // --- 1. Acquisition non bloquante des boutons et de l'encodeur (200 Hz) ---
    ButtonInput::poll();

    // --- 2. Traitement de la file d'événements bouton ---
    ButtonEvent ev;
    while (ButtonInput::popEvent(ev)) {
      // Dès qu'on appuie sur un bouton physique, on reprend la main au Studio Web/USB
      // et on force un ré-affichage complet du mode courant via la sentinelle `0xFF`.
      if (g_studioLedOverride.load()) {
        g_studioLedOverride.store(false);
        lastMode = (Mode)0xFF; // force le rafraîchissement du mode normal dès qu'on touche un bouton
      }
      // Cas prioritaire : dans le sous-menu Settings du Mode Ligne (`EXPLORE`),
      // un clic court sur NAV2 ou ENCODER valide le réglage courant au lieu de
      // déclencher un changement de mode global via `ModeManager`.
      if (ModeManager::current() == Mode::EXPLORE && ModeExplore::isInSettingsMenu() &&
          ev.type == ButtonEventType::SHORT_PRESS &&
          (ev.button == ButtonId::NAV2 || ev.button == ButtonId::ENCODER)) {
        ModeExplore::handleSettingsOk();
        continue;
      }
      ModeManager::handleButtonEvent(ev);
      // Délégation des clics de l'encodeur au mode actif (ex. sélection/navigation)
      if (ev.button == ButtonId::ENCODER) {
        if (ModeManager::current() == Mode::EXPLORE) {
          ModeExplore::handleEncoderButton(ev.type);
        } else if ((ModeManager::current() == Mode::LIVE ||
                    ModeManager::current() == Mode::LIVE_TRAINS) &&
                   ev.type == ButtonEventType::SHORT_PRESS) {
          ModeLive::handleEncoderButton();
        }
      }
    }

    // --- 3. Rotation encodeur avec NAV2 maintenu (geste modificateur) ---
    // En LIVE / LIVE_TRAINS : change le filtre de ligne (TOUS, ALLR, R1..S52).
    // En EXPLORE            : ajuste la vitesse de l'animation serpentin.
    int navDelta = ButtonInput::takeNavHeldEncoderDelta();
    if (navDelta != 0) {
      if (g_studioLedOverride.load()) {
        g_studioLedOverride.store(false);
      }
      if (ModeManager::current() == Mode::LIVE ||
          ModeManager::current() == Mode::LIVE_TRAINS) {
        ModeLive::handleFilterDelta(navDelta);
      } else if (ModeManager::current() == Mode::EXPLORE) {
        ModeExplore::handleSerpentinDelta(navDelta);
      }
    }

    // --- 4. Rotation libre de l'encodeur ---
    int delta = ButtonInput::takeEncoderDelta();
    if (delta != 0) {
      if (ModeManager::current() == Mode::BRIGHTNESS) {
        // Réinitialise le chronomètre d'inactivité (15 s) à chaque cran tourné.
        lastBrightnessActivity = millis();
        if (ModeManager::brightnessPage() == 0) {
          // Page 0 : LEDs, pas fin de 1 % par cran, accéléré (×4) si l'utilisateur
          // tourne vite (>= 2 crans capturés dans la même fenêtre de 5 ms).
          int newP = (int)LedDriver::getBrightnessPercent() + delta * ((abs(delta) >= 2) ? 4 : 1);
          if (newP < 0) newP = 0;
          if (newP > 100) newP = 100;
          LedDriver::setBrightnessPercent((uint8_t)newP);
          // Rafraîchit immédiatement les LEDs (avec le framebuffer conservé du mode
          // précédent) pour offrir un retour visuel instantané de la luminosité.
          LedDriver::showAll();
        } else {
          // Page 1 : afficheur 14 segments, niveau matériel HT16K33 0..15.
          int newL = (int)DisplayDriver::getBrightness() + delta;
          if (newL < 0) newL = 0;
          if (newL > 15) newL = 15;
          DisplayDriver::setBrightness((uint8_t)newL);
        }
        showBrightnessPage();
      } else if (ModeManager::current() == Mode::LIVE ||
                 ModeManager::current() == Mode::LIVE_TRAINS) {
        ModeLive::handleEncoderDelta(delta);
      } else if (ModeManager::current() == Mode::EXPLORE) {
        ModeExplore::handleEncoderDelta(delta);
      } else if (ModeManager::current() == Mode::PAX) {
        ModePax::handleEncoderDelta(delta);
      } else if (ModeManager::current() == Mode::PMR) {
        ModePmr::handleEncoderDelta(delta);
      }
    }

    // --- 5. Application thread-safe des réglages luminosité demandés depuis le Web ---
    // Core 0 écrit dans les atomiques `g_pending*Bright` ; Core 1 les consomme
    // atomiquement (`exchange(-1)`) pour piloter RMT/I2C sans concurrence matérielle.
    int16_t reqLedB = g_pendingLedBright.exchange(-1);
    if (reqLedB >= 0 && reqLedB <= 100) {
      LedDriver::setBrightnessPercent((uint8_t)reqLedB);
      LedDriver::saveBrightness();
      LedDriver::showAll();
    }
    int8_t reqDispB = g_pendingDispBright.exchange(-1);
    if (reqDispB >= 0 && reqDispB <= 15) {
      DisplayDriver::setBrightness((uint8_t)reqDispB);
      DisplayDriver::saveBrightness();
    }

    // Consomme une éventuelle demande de changement de mode émise par le Web.
    ModeManager::tick();

    // --- 6. Détection et initialisation lors d'un changement de mode ---
    Mode cur = ModeManager::current();
    if (cur != lastMode) {
      Mode prevMode = lastMode;
      lastMode = cur;

      // On n'efface pas le framebuffer lors d'un aller-retour avec `BRIGHTNESS`
      // afin que l'utilisateur voie en temps réel l'effet de son réglage sur la carte.
      if (cur != Mode::BRIGHTNESS && prevMode != Mode::BRIGHTNESS) {
        LedDriver::clearAll();
      }
      switch (cur) {
        case Mode::EXPLORE:
          // Au retour depuis `BRIGHTNESS`, on restaure simplement le texte afficheur
          // sans perdre la ligne/gare actuellement sélectionnée dans `ModeExplore`.
          if (prevMode != Mode::BRIGHTNESS) {
            ModeExplore::begin();
          } else {
            ModeExplore::refreshDisplay();
          }
          break;
        case Mode::LIVE:
          ModeLive::begin(false);
          break;
        case Mode::LIVE_TRAINS:
          ModeLive::begin(true);
          break;
        case Mode::PAX:
          ModePax::begin();
          break;
        case Mode::PMR:
          ModePmr::begin();
          break;
        case Mode::CAL:
          DisplayDriver::showText("CAL ");
          LedDriver::showAll();
          break;
        case Mode::BRIGHTNESS: {
          lastBrightnessActivity = millis();
          lastBrightPage = ModeManager::brightnessPage();
          showBrightnessPage();
          LedDriver::showAll();
          break;
        }
      }
    }

    // --- 7. Gestion des sous-pages et timeout d'inactivité (15 s) de BRIGHTNESS ---
    // Placé APRÈS la détection de changement de mode, sinon `lastBrightnessActivity`
    // ne serait pas encore initialisé à l'entrée et le menu se fermerait immédiatement.
    if (cur == Mode::BRIGHTNESS && lastMode == Mode::BRIGHTNESS) {
      if (ModeManager::brightnessPage() != lastBrightPage) { // changement de page par clic
        lastBrightPage = ModeManager::brightnessPage();
        lastBrightnessActivity = millis();
        showBrightnessPage();
      }
      if (millis() - lastBrightnessActivity > 15000) {
        // Simule un `HOLD_3S` pour réutiliser le chemin unique de sortie + sauvegarde NVS.
        ButtonEvent fakeExit{ButtonId::BOTH, ButtonEventType::HOLD_3S}; // quitte + sauvegarde
        ModeManager::handleButtonEvent(fakeExit);
      }
    }

    // --- 8. Rendu périodique du mode courant (bridé à 50 Hz max = 20 ms) ---
    // Suspendu lorsque le Studio Web/USB pilote directement les LEDs (`g_studioLedOverride`).
    uint32_t now = millis();
    if (!g_studioLedOverride.load() && (now - lastRenderTime >= 20)) {
      lastRenderTime = now;
      switch (cur) {
        case Mode::LIVE:
        case Mode::LIVE_TRAINS: ModeLive::render(); break;
        case Mode::EXPLORE:     ModeExplore::render(); break;
        case Mode::PAX:         ModePax::render(); break;
        case Mode::PMR:         ModePmr::render(); break;
        case Mode::BRIGHTNESS: DisplayDriver::update(); break;
        default:               DisplayDriver::update(); break;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(5)); // Cadence 200 Hz pour une excellente réactivité boutons/encodeur
  }
}

