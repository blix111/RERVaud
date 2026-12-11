# Spécification Technique & Architecture — TrainBoard (RER Vaud / CFF)

## 1. Contexte et Objectif du Projet
Firmware embarqué pour une carte électronique custom au format A4 (**TrainBoard**, projet interdisciplinaire **ETRO 4 — EPSIC Lausanne**), inspirée du projet *Trainboard* d'OurkEngineering.
Le système représente le réseau ferroviaire **RER Vaud (CFF)** à l'aide de **229 LEDs adressables WS2812B** réparties sur 4 bus (201 SMD 3535 pour les voies + 28 THT 5 mm pour les gares), d'un **afficheur alphanumérique 4 digits 14 segments I2C** et d'une interface physique (**encodeur rotatif cliquable + bouton Nav2**) complétée par un **portail Web mobile embarqué**.

---

## 2. Architecture Matérielle Validée (`include/config.h`)

### 2.1 Microcontrôleur et Environnement de Build
* **MCU :** `ESP32-S3-WROOM-1-N4` (Dual-Core 240 MHz, 4 Mo Flash interne en mode **DIO**, **0 Mo de PSRAM**, partition `huge_app.csv`).
* **Alimentation :** Entrée USB-C 5 V (résistances 5,1 kΩ sur CC1/CC2) → interrupteur mécanique ON/OFF (`500SSP1S1M6QEA`) → rail 5 V (buffer + LEDs) et régulateur LDO `AMS1117-3.3` sortant un rail `3,3 V` stable (ESP32-S3 + afficheur HT16K33).
* **Port USB :** USB natif ESP32-S3 (`IO19` / `IO20`) sans puce UART externe (`ARDUINO_USB_MODE=1`, `ARDUINO_USB_CDC_ON_BOOT=1`, `Serial.setTxTimeoutMs(10)` obligatoire pour éviter le blocage TX sous Arduino-ESP32 3.1.1).
* **Plateforme cible :** PlatformIO utilisant `pioarduino` (Arduino-ESP32 3.1.1 / ESP-IDF 5.3) et `ArduinoJson ^7.0.0`.

### 2.2 Table de Brochage (Pinout Définitif)

| Périphérique | Composant / Interface | GPIO ESP32-S3 | Contraintes & Notes Techniques |
| :--- | :--- | :--- | :--- |
| **Bus LED 0** | WS2812B via `74AHCT125PW` + 330 Ω | `GPIO 4` | 91 LEDs actives (max 250), canal RMT 0 |
| **Bus LED 1** | WS2812B via `74AHCT125PW` + 330 Ω | `GPIO 5` | 56 LEDs actives (max 250), canal RMT 1 |
| **Bus LED 2** | WS2812B via `74AHCT125PW` + 330 Ω | `GPIO 6` | 29 LEDs actives (max 250), canal RMT 2 |
| **Bus LED 3** | WS2812B via `74AHCT125PW` + 330 Ω | `GPIO 7` | 53 LEDs actives (max 250), canal RMT 3 |
| **Encodeur A** | Encodeur rotatif mécanique Bourns `PEC12R` | `GPIO 10` | `INPUT_PULLUP` + ISR `IRAM_ATTR` (code de Gray) |
| **Encodeur B** | Encodeur rotatif mécanique Bourns `PEC12R` | `GPIO 11` | `INPUT_PULLUP` + ISR `IRAM_ATTR` |
| **Clic Encodeur** | Bouton poussoir intégré à l'encodeur | `GPIO 12` | `INPUT_PULLUP` (actif à `LOW`), échantillonné à 200 Hz |
| **Bouton Nav2** | Bouton poussoir `3CSH9` | `GPIO 8` | `INPUT_PULLUP` (actif à `LOW`), maintien au boot → `CAL` |
| **I2C SDA** | Afficheur 4 digits 14 segments (`HT16K33`) | `GPIO 14` | Bus I2C à `50 kHz` (`Wire.setClock(50000)`) |
| **I2C SCL** | Afficheur 4 digits 14 segments (`HT16K33`) | `GPIO 13` | Adresse I2C `0x70`, alimentation en **3,3 V** |

### 2.3 Contraintes Électriques et Mémoire
* **Budget courant USB :** Luminosité globale LED strictement bornée entre **`1 %` et `10 %`** (`LED_BRIGHTNESS_MIN=1`, `LED_BRIGHTNESS_MAX=10`, défaut `5 %`). Consommation moyenne maximale ~350 mA (pic ~612 mA), compatible avec tout port/chargeur USB 5 V ≥ 1 A.
* **Contrainte RAM (sans PSRAM) :** Parsing JSON en streaming via `DeserializationOption::Filter` (`json_filter.cpp`) et lecteur tamponné `BufferedClientReader` (1 Ko) sur `HTTP/1.0` sans TLS (`http://search.ch/timetable/api/stationboard.json`), avec tampon JSON statique `g_jsonBuf[5632]` pour le serveur Web.

---

## 3. Architecture Logicielle & Fonctionnalités Implémentées

### 3.1 Répartition Dual-Core FreeRTOS
* **Core 0 — `taskCore0Network` (pile 16 Ko) :** Wi-Fi AP+STA (`WifiManager::loop()`), synchronisation NTP (`Europe/Zurich`, `CET-1CEST,M3.5.0,M10.5.0/3`), polling adaptatif `search.ch` sur 26 gares pivots en filtre `TOUS` (24 gares PCB + 2 jonctions `Le Day` et `Gümmenen`), balayage rapide initial (60 ms) puis régime établi (1900 ms, cycle complet < 1 min), fusion multi-gares (`mergeTrip()`) et purge automatique sous `g_dataMutex`.
* **Core 0 — `taskCore0Web` (pile 10 Ko) :** Serveur DNS wildcard (portail captif), serveur HTTP port 80 (`PORTAL_HTML` en PROGMEM dans `include/portal_html.h`), API REST JSON et mDNS `http://trainboard.local`.
* **Core 1 — `taskCore1Ui` (pile 8 Ko, 200 Hz / rendu 50 Hz) :** Passerelle Studio USB (`CalibTool::pollBackground()`), lecture boutons/encodeur, machine à états (`ModeManager`), rendu des 4 modes et pilotage exclusif RMT/I2C. Communication inter-cœurs par `std::atomic`, `g_dataMutex` et spinlocks `portMUX_TYPE` (`g_liveMux`, `g_exploreMux`, `g_logMux`).

### 3.2 Charte Graphique des 14 Lignes RER Vaud (`src/colors.cpp`)
* **R1** : Orange (`#FF6600`)
* **R2** : Rouge (`#FF0000`)
* **R3** : Bleu foncé (`#003399`)
* **R4** : Bleu clair (`#0099FF`)
* **R7** : Jaune (`#FFCC00`)
* **R8** : Vert clair (`#66CC33`)
* **R9** : Vert foncé (`#006622`)
* **R13** : Violet (`#9933CC`)
* **RE33** : Marron (`#8B4513`)
* **S5** : Bordeaux (`#800020`)
* **S30 / S40 / S41** : Alternance Rose (`#FF3399`) / Cyan (`#00CCCC`), période 1,5 s (`g_ligneAlternationPeriodMs`, modifiable en NVS)
* **S52** : Blanc (`#FFFFFF`)

### 3.3 Modes de Fonctionnement
1. **`LIVE` (Trafic Temps Réel) :**
   * Interpolation linéaire des trains à la seconde près sur les LEDs physiques (`LINE_CHAINS[]` + `getOrderedSegmentLeds()` dans `stations.cpp`), train à quai sur la LED THT de la gare dans la fenêtre ±35 s (`stationWindowSec`).
   * Barème officiel des retards : **Vert** (0–2 min), **Orange** (3–5 min), **Rouge** (> 5 min), **Rouge clignotant 250 ms** (supprimé), **Bleu** (aucune donnée temps réel / hors-ligne). Priorité à l'état le plus critique en cas de superposition.
   * Différenciation R / RE / S par filtres (`Nav2 + encodeur` ou Web : `TOUS`, `ALLR`, `ALRE`, `ALLS`, `R1`..`S52`) et inspection individuelle sur l'afficheur 14 segments (`<LIGNE> <DEST> +<N>MIN` / `SUPPR` / `NO RT`).
   * Clic court encodeur = `SYNC` (re-poll immédiat de toutes les gares du filtre).
2. **`MODE LIGNE` (`EXPLORE`) :**
   * Sélection individuelle des 14 lignes + mode **Carrousel automatique (`AUTO`, 1–60 s, défaut 3 s)**.
   * Clic court sur une ligne = inspection de ses gares (clignotement blanc 400 ms + code 4 car.).
   * **Moteur Serpentin** : tracé progressif LED par LED avec tête blanche et traînée colorée (15–300 ms/LED, option Boucle).
   * **Menu Settings embarqué (3 pages)** via `Nav2 + encodeur` : Page 0 Vitesse Serpentin (`SOFF`, `S 15`..`S300`), Page 1 Boucle (`LOFF`/`L ON`), Page 2 Durée Carrousel (`T 1S`..`T60S`), validation par clic court ou timeout 6 s → NVS.
3. **`PAX` (Affluence Voyageurs) :**
   * 28 gares THT éclairées en blanc chaud sur **6 paliers avec courbe gamma** (>100k = 100 %, >30k = 80 %, >25k = 60 %, >20k = 40 %, >10k = 20 %, <10k = 10 %) à partir des données CFF embarquées dans `GARES[]`.
   * Défilement `"AFFLUENCE"` ; rotation encodeur = inspection gare (clignotement blanc + nom complet).
4. **`PMR` (Accessibilité LHand) :**
   * 28 gares THT colorées selon leur statut LHand embarqué : **Vert** (conforme : 5 gares), **Orange** (partiel : 11 gares), **Rouge** (non conforme : 7 gares), **Bleu** (inconnu : 5 gares — Villeneuve, Morat, Payerne, Kerzers, Ins).
   * Défilement `"ACCESSIBILITE"` ; rotation encodeur = inspection gare (clignotement blanc + code court 4 car.).
5. **`BRIGHTNESS` (Menu Luminosité caché) :**
   * Maintien clic encodeur 2,5 s : Page 0 LEDs (`b 1%`..`b10%`), Page 1 Afficheur (`d 0`..`d15`), sauvegarde automatique en NVS.
6. **`CAL` (Mode Calibration & TrainBoard Studio) :**
   * Maintien `Nav2` au démarrage (exclusif) ou connexion USB WebSerial en arrière-plan depuis `tools/calib_web/index.html`.

### 3.4 Connectivité & Persistance NVS
* **Wi-Fi permanent AP + STA :** Point d'accès `TrainBoard-Setup` (`192.168.4.1`, portail captif DNS) actif en permanence, en parallèle de la connexion STA (`http://trainboard.local`).
* **Namespaces NVS :**
  * `trainboard` : `ssid`, `pass`, `bright`, `dbright`, `car_sec`, `serp_en`, `serp_lp`, `serp_ms`.
  * `tb_cfg` : `cfg` (`AppSettings`).
  * `tb_colors` : `specs` (`LIGNE_SPECS`), `alt_ms` (`g_ligneAlternationPeriodMs`).
