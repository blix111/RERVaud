# TrainBoard — Carte LED Temps Réel RER Vaud (CFF)

Firmware embarqué complet pour la carte électronique **TrainBoard** (format PCB A4, projet interdisciplinaire **ETRO 4 — EPSIC Lausanne**), représentant le réseau ferroviaire **RER Vaud (CFF)** à l'aide de **229 LEDs RGB adressables WS2812B** (201 SMD pour les voies + 28 THT pour les gares), d'un **afficheur alphanumérique 4×14 segments I2C** et d'une interface physique (**encodeur rotatif cliquable + bouton Nav2**) doublée d'une **application Web mobile embarquée**.

> Le guide d'utilisation illustré complet est disponible dans [`Guide_Utilisateur_TrainBoard.pdf`](Guide_Utilisateur_TrainBoard.pdf) (source HTML/Markdown incluse) et les spécifications techniques détaillées dans [`CLAUDE.md`](CLAUDE.md).

---

## Fonctionnalités principales

| Mode | Accès | Description |
|---|---|---|
| **LIVE** (Temps réel) | Démarrage / clic court `Nav2` | Positionnement interpolé à la seconde près des trains CFF via l'API temps réel `search.ch` (`HTTP/1.0`, sans TLS), synchronisation NTP suisse (`CET/CEST`), filtres par famille/ligne (`TOUS`, `ALLR`, `ALRE`, `ALLS`, `R1`..`S52`), sélection individuelle d'un train et code couleur réglementaire des retards (Vert 0–2 min, Orange 3–5 min, Rouge > 5 min, Rouge clignotant = Supprimé, Bleu = Sans temps réel). |
| **MODE LIGNE** (`EXPLORE`) | Clic court `Nav2` | Visualisation individuelle des **14 lignes** du RER Vaud dans leurs couleurs officielles (alternance Rose/Cyan 1,5 s pour `S30`/`S40`/`S41`), inspection des gares de la ligne, **Carrousel automatique (`AUTO`, 1–60 s)**, **animation Serpentin** (tracé progressif LED par LED avec tête blanche et option Boucle) et menu embarqué Settings sur 3 pages sauvegardé en NVS. |
| **PAX** (Affluence) | Clic court `Nav2` | Éclaire les 28 gares THT en blanc chaud selon une courbe gamma en **6 paliers** de fréquentation CFF (100 % > 100 000, 80 % > 30 000, 60 % > 25 000, 40 % > 20 000, 20 % > 10 000, 10 % < 10 000 voyageurs/jour). |
| **PMR** (Accessibilité LHand) | Clic court `Nav2` | Indique la conformité de chaque gare à la loi LHand : **Vert** (conforme), **Orange** (partiellement conforme), **Rouge** (non conforme), **Bleu** (statut inconnu). |
| **Menu Luminosité** | Maintien clic encodeur 2,5 s | Page 1 : luminosité LED **1 à 10 %** (`b 1%`..`b10%`, sécurité USB 5 V et confort visuel) ; Page 2 : afficheur 14 segments **0 à 15** (`d 0`..`d15`). Persistance NVS. |
| **Portail Web Mobile** | `http://trainboard.local` ou Wi-Fi `TrainBoard-Setup` (`192.168.4.1`) | Mode dual **AP + STA permanent** avec portail captif DNS et mDNS : 3 onglets (**Wi-Fi** avec scanner asynchrone, **Réglages & Télécommande** adaptative par mode, **Avancé** avec télémétrie, inspecteur de gares API, logs temps réel et paramètres NVS). |
| **Calibration & Studio PC** | Maintien `Nav2` au boot (`CAL`) ou USB en arrière-plan | Application desktop WebSerial/HTTP (`tools/calib_web/index.html`) : carte simulateur SVG, comparateur CFF temps réel, éditeur de couleurs NVS, test LED par LED et export C++/CSV. |

---

## Matériel validé (`include/config.h`)

| Périphérique | Composant / Interface | Broches ESP32-S3 | Notes techniques |
|---|---|---|---|
| **MCU** | `ESP32-S3-WROOM-1-N4` | — | Dual-Core 240 MHz, 4 Mo Flash DIO (`huge_app.csv`), 0 Mo PSRAM |
| **Alimentation** | USB-C 5 V + Switch ON/OFF + `AMS1117-3.3` | — | Rail 5 V pour buffer/LEDs, rail 3,3 V pour ESP32 et HT16K33 |
| **USB natif** | USB CDC (`ARDUINO_USB_MODE=1`) | `IO19` / `IO20` | Programmation, logs et Studio WebSerial (115200 bauds) |
| **4 bus LED** | 201 SMD 3535 + 28 THT 5 mm via `74AHCT125PW` + 4× 330 Ω | `GPIO 4, 5, 6, 7` | 4 canaux matériels RMT 800 kHz (Bus 0: 91, Bus 1: 56, Bus 2: 29, Bus 3: 53 LEDs) |
| **Encodeur rotatif** | Bourns `PEC12R` (A / B / Clic) | `GPIO 10, 11, 12` | ISR quadrature en `IRAM_ATTR` (code de Gray) + `INPUT_PULLUP` |
| **Bouton Nav2** | Poussoir `3CSH9` | `GPIO 8` | `INPUT_PULLUP` (actif à `LOW`), maintien au boot → `CAL` |
| **Afficheur 4×14 seg.** | Module I2C `HT16K33` (3,3 V) | `SDA=14`, `SCL=13` | Bus I2C `50 kHz`, adresse `0x70`, 16 niveaux PWM |

---

## Architecture logicielle (FreeRTOS Dual-Core)

- **Core 0 — Réseau & Portail Web** :
  - `taskCore0Network` (pile 16 Ko) : supervision Wi-Fi STA/AP, synchronisation NTP (`Europe/Zurich`), polling HTTP/1.0 `search.ch` avec filtrage JSON en streaming (`ArduinoJson` `DeserializationOption::Filter` + tampon 1 Ko), fusion multi-gares (`mergeTrip`) et purge automatique des courses expirées sous `g_dataMutex`.
  - `taskCore0Web` (pile 10 Ko) : serveur DNS portail captif, serveur HTTP port 80, API REST JSON sans fragmentation (`g_jsonBuf` statique) et mDNS `trainboard.local`.
- **Core 1 — Temps Réel, Matériel & Studio USB** :
  - `taskCore1Ui` (pile 8 Ko, 200 Hz / rendu 50 Hz) : acquisition boutons/encodeur, machine à états (`ModeManager`), rendu des 4 modes (`ModeLive`, `ModeExplore`, `ModePax`, `ModePmr`), pilotage exclusif des bus RMT/I2C et écouteur WebSerial en arrière-plan (`CalibTool::pollBackground()`).

---

## Arborescence du dépôt

```text
include/
  config.h              Brochage GPIO, limites LED (1..10 %) et I2C
  colors.h              Palette des 14 lignes RER Vaud + persistance NVS
  stations.h            Modèle topologique (28 gares + HORS, 201 tronçons, LINE_CHAINS)
  shared_state.h        État partagé (g_sharedData, AppSettings, atomiques Core 0 <-> Core 1)
  portal_html.h         Interface Web mobile autonome stockée en Flash PROGMEM
  led_driver.h          Pilote WS2812B 4 bus sur RMT matériel
  display_driver.h      Pilote HT16K33 4×14 segments I2C (texte fixe et défilant)
  button_input.h        ISR quadrature encodeur + détection gestes boutons
  mode_manager.h        Machine à états des modes (LIVE, EXPLORE, PAX, PMR, BRIGHTNESS)
  mode_live.h           Mode temps réel (interpolation, retards, filtres, pont Web)
  mode_explore.h        Mode Ligne (lignes, gares, carrousel AUTO, Serpentin, Settings)
  mode_pax.h            Mode Affluence (6 paliers gamma)
  mode_pmr.h            Mode Accessibilité LHand (4 statuts)
  wifi_manager.h        Wi-Fi AP+STA permanent, portail captif, mDNS, API REST
  api_client.h          Client HTTP/1.0 search.ch + parsing temps réel
  json_filter.h         Filtre ArduinoJson en streaming (0 PSRAM)
  ntp_time.h            Client SNTP + fuseau POSIX Europe/Zurich
  sys_log.h             Journal circulaire thread-safe (30 entrées) + métriques API
  calib_tool.h          Outil de calibration matériel & passerelle Studio USB/HTTP
src/                    Implémentations C++ correspondantes (main_app.cpp / main_calib.cpp)
tools/
  calib_web/index.html  TrainBoard Studio (simulateur SVG, comparateur CFF, calibration)
  validate_calib_csv.js Validateur Node.js des exports CSV de calibration
CSV/                    Exports bruts de la session de calibration matérielle
reference/              Sketch de calibration d'origine conservé pour historique
schema_bloc_RER_Vaud.drawio   Schéma bloc fonctionnel (Draw.io)
Guide_Utilisateur_TrainBoard.pdf  Guide d'utilisation complet illustré
platformio.ini          Environnements PlatformIO : esp32-s3-devkitm-1 et calib
```

---

## Compilation et téléversement (PlatformIO)

```bash
# Compiler le firmware principal (application complète)
pio run -e esp32-s3-devkitm-1

# Téléverser sur la carte via USB-C natif
pio run -e esp32-s3-devkitm-1 -t upload

# Ouvrir le moniteur série (115200 bauds)
pio device monitor

# Compiler l'outil de calibration autonome
pio run -e calib
```

---

## Commandes physiques rapides

- **Clic court `Nav2`** : changer de mode (`LIVE → MODE LIGNE → PAX → PMR → LIVE`).
- **Maintien clic encodeur (2,5 s)** : ouvrir le menu **Luminosité** (`b 1%..b10%` → clic → `d 0..d15` → clic = sauvegarde NVS).
- **En `LIVE`** : tourner l'encodeur = inspecter un train ; clic court encodeur = `SYNC` (re-poll immédiat) ; maintenir `Nav2` + tourner = filtrer (`TOUS`, `ALLR`, `ALRE`, `ALLS`, `R1`..`S52`).
- **En `MODE LIGNE`** : tourner = `R1..S52` + `AUTO` (Carrousel) ; clic court = gares de la ligne (ou durée Carrousel en `AUTO`) ; maintenir `Nav2` + tourner = ouvrir le menu **Settings 3 pages** (Vitesse Serpentin → Boucle → Durée Carrousel).
- **En `PAX` / `PMR`** : tourner l'encodeur = mettre en surbrillance une gare (clignotement blanc + nom sur l'afficheur).
- **Maintien `Nav2` au boot** : démarrer en mode Calibration exclusif (`CAL`).
