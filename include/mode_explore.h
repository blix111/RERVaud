/**
 * @file mode_explore.h
 * @brief Mode Exploration / Mode Ligne : découverte interactive des lignes, gares, carrousel et effet serpentin.
 *
 * Rôle dans l'architecture (Core 1 — affichage & interactions) :
 * - Permet d'illuminer individuellement chacune des 14 lignes RER Vaud dans sa couleur officielle,
 *   d'inspecter les gares desservies par une ligne (clignotement blanc) ou de lancer un carrousel
 *   automatique (`AUTO`) faisant défiler tout le réseau.
 * - Intègre un moteur d'animation « Serpentin » (tracé progressif LED par LED avec tête blanche et
 *   traînée colorée, mode coup unique ou boucle) et un menu de réglages embarqué sur 3 pages
 *   persistant en mémoire NVS (`trainboard`).
 * - Expose des requêtes atomiques thread-safe pour le pilotage complet depuis le portail Web (Core 0).
 */
#pragma once
#include "button_input.h"
#include "colors.h"

namespace ModeExplore {
  /**
   * @brief Instantané complet de l'état du Mode Ligne destiné à l'interface Web (`/api/mode_ctrl`).
   */
  struct WebState {
    bool isCarousel;         ///< `true` si le carrousel automatique (`AUTO`) est actif
    bool isAllLines;         ///< `true` si la vue réseau complet (`TOUS`, alternance 30 s) est active
    uint8_t activeLigneIdx;  ///< Indice de la ligne affichée (manuelle ou courante du carrousel)
    int8_t selectedGareIdx;  ///< Indice dans `GARES[]` de la gare mise en évidence (`-1` si vue ligne entière)
    uint8_t carouselSec;     ///< Durée d'affichage par ligne en mode carrousel (1..60 s)
    bool serpentinEnabled;   ///< `true` si l'animation progressive Serpentin est activée
    bool serpentinLoop;      ///< `true` si le Serpentin boucle automatiquement sur la ligne sélectionnée
    uint16_t serpentinMs;    ///< Vitesse du Serpentin en millisecondes par LED (15..300 ms)
  };

  /// Initialise le mode Exploration (charge les préférences NVS, lance la bannière "MODE LIGNE" et le premier rendu).
  void begin();

  /// Boucle de rendu appelée périodiquement sur Core 1 (traite les requêtes Web, timers, carrousel, serpentin et LEDs).
  void render();

  /// Force le rafraîchissement immédiat des LEDs et de l'afficheur 14 segments (ex. après changement de luminosité).
  void refreshDisplay();

  /// Retourne l'intervalle d'alternance du carrousel en secondes (charge la NVS à la demande si nécessaire).
  uint8_t getCarouselIntervalSec();

  /// Modifie l'intervalle d'alternance du carrousel (borné 1..60 s) et le sauvegarde optionnellement en NVS.
  void setCarouselIntervalSec(uint8_t sec, bool saveNvs = true);

  /// Indique si l'animation Serpentin est activée.
  bool isSerpentinEnabled();

  /// Indique si l'animation Serpentin est configurée en boucle continue.
  bool isSerpentinLoop();

  /// Retourne la vitesse actuelle du Serpentin en millisecondes par LED (15..300 ms).
  uint16_t getSerpentinSpeedMs();

  // --- Pont de contrôle thread-safe depuis l'interface Web (Core 0 -> appliqué sur Core 1) ---

  /// Remplit la structure `WebState` avec l'état courant du mode Exploration.
  void getWebState(WebState& out);

  /// Collecte les indices `GARES[]` de toutes les gares physiques desservies par la ligne `id`.
  uint8_t getGaresForLigne(LigneId id, uint8_t out[], uint8_t maxOut);

  /// Demande la sélection manuelle d'une ligne (`0..LigneId::COUNT-1`) depuis le Web.
  void requestSelectLigne(uint8_t ligneIdx);

  /// Demande le passage en mode Carrousel automatique (`AUTO`) depuis le Web.
  void requestStartCarousel();

  /// Demande le passage en vue réseau complet (`TOUS`, alternance 30 s sur lignes communes) depuis le Web.
  void requestAllLines();

  /// Demande la mise en surbrillance d'une gare de la ligne active (`-1` = retour à la vue ligne entière).
  void requestSelectGare(int8_t gareIdx); // -1 = retour vue ligne entière

  /**
   * @brief Demande la modification des paramètres du Serpentin depuis le Web.
   * @param enabled `-1` = inchangé, `0` = OFF, `1` = ON.
   * @param speedMs `<= 0` = inchangé, sinon vitesse en ms/LED (bornée 15..300 ms).
   * @param replay  Si `true`, relance immédiatement le tracé Serpentin depuis le début de la ligne.
   * @param loop    `-1` = inchangé, `0` = boucle OFF, `1` = boucle ON.
   */
  void requestSetSerpentin(int8_t enabled, int16_t speedMs, bool replay = false, int8_t loop = -1);

  // --- Entrées physiques (encodeur rotatif + bouton Nav2) ---
  // Encodeur : rotation = navigue parmi les lignes + mode CARROUSEL ("AUTO") ou les gares ;
  // clic court = entrer dans les gares (ou régler l'intervalle du carrousel en mode AUTO) ;
  // maintien Nav2 + rotation = ouvre les réglages du Mode Ligne (vitesse -> boucle -> durée carrousel) ;
  // dans les réglages : rotation = ajuste, clic court Nav2 ou Encodeur = OK / réglage suivant.

  /// Retourne `true` lorsque le menu embarqué Settings (3 pages) est actuellement ouvert.
  bool isInSettingsMenu();

  /// Valide la page courante du menu Settings et passe à la page suivante (ou ferme et sauvegarde après la page 2).
  void handleSettingsOk();

  /// Traite une rotation de l'encodeur selon le niveau actif (`LIGNE`, `GARE`, `CAROUSEL`, `CAROUSEL_TIMER`, `SETTINGS`).
  void handleEncoderDelta(int delta);

  /// Traite le geste « maintien Nav2 + rotation » : ouvre le menu Settings (Page 0) et ajuste la valeur courante.
  void handleSerpentinDelta(int delta);

  /// Traite un appui court ou long sur le bouton de l'encodeur rotatif.
  void handleEncoderButton(ButtonEventType type);
}
