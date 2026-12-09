/**
 * @file mode_live.h
 * @brief Mode temps réel (VUE LIVE) : positionnement des trains RER Vaud sur la carte LED.
 *
 * Rôle dans l'architecture (Core 1 — affichage & interactions) :
 * - Récupère périodiquement une copie thread-safe des courses `LiveTrip` alimentées sur Core 0
 *   par `taskCore0Network` (API `search.ch`).
 * - Calcule pour chaque train actif sa position exacte à la seconde près (à quai dans une gare
 *   ou interpolé linéairement entre deux gares le long des LEDs physiques du PCB).
 * - Code la ponctualité selon le cahier des charges (vert 0-2 min, orange 3-5 min, rouge >5 min,
 *   rouge clignotant si supprimé, bleu si aucune donnée temps réel) avec différenciation visuelle
 *   R / RE / S et affiche l'heure NTP ou la fiche détaillée du train sélectionné sur le 14 segments.
 * - Expose des fonctions thread-safe (atomiques + spinlock `portMUX_TYPE`) permettant à l'interface
 *   Web (Core 0) de lire les trains actifs, sélectionner un train, filtrer par famille/ligne ou
 *   déclencher une resynchronisation (`SYNC`).
 */
#pragma once
#include <Arduino.h>

namespace ModeLive {
  /**
   * @brief Instantané léger d'un train actif exposé à l'interface Web (`/api/mode_ctrl`).
   */
  struct LiveTrainInfo {
    uint8_t ligne;        ///< Indice de ligne dans `LigneId` (0..LigneId::COUNT-1)
    uint8_t gareAmont;    ///< Indice `GARES[]` de la gare d'origine du tronçon (ou de la gare si à quai)
    uint8_t gareAval;     ///< Indice `GARES[]` de la gare suivante du tronçon (identique à `gareAmont` si à quai)
    int16_t delayMin;     ///< Retard en minutes (>= 0)
    bool cancelled;       ///< `true` si la course est signalée supprimée par `search.ch`
    bool hasRealtime;     ///< `true` si une donnée temps réel (`dep_delay`/`arr_delay`) est disponible
    char destination[24]; ///< Nom du terminus affiché sur le bandeau Web et l'afficheur 14 segments
  };

  /// Initialise le mode LIVE (réinitialise filtre et sélection, lance la bannière "VUE LIVE" puis premier rendu).
  void begin(bool trainMode = true);

  /// Boucle de rendu temps réel appelée à chaque frame sur Core 1 (rafraîchissement 400 ms, peinture LED 50 ms, horloge/bandeau).
  void render();

  /// Rotation de l'encodeur : sélectionne le train actif précédent/suivant et affiche sa bannière détaillée.
  void handleEncoderDelta(int delta);

  /// Maintien Nav2 + rotation de l'encodeur : fait défiler le filtre famille/ligne (`TOUS`, `ALLR`, `ALRE`, `ALLS`, `R1`..`S52`).
  void handleFilterDelta(int delta);

  /// Clic court sur l'encodeur : quitte la sélection de train et déclenche un re-poll rapide (`SYNC`) de toutes les gares du filtre actif.
  void handleEncoderButton();

  // --- Pont de contrôle thread-safe depuis l'interface Web (Core 0 -> Core 1) ---

  /**
   * @brief Copie la liste courante des trains actifs dans un tampon appelant (protégé par spinlock).
   * @param out            Tableau de destination des trains actifs.
   * @param maxOut         Taille maximale du tableau `out`.
   * @param outSelectedIdx Optionnel : reçoit l'indice du train sélectionné (`-1` = vue globale).
   * @param outFilterIdx   Optionnel : reçoit l'indice du filtre actif (`0`..`17`).
   * @return Nombre de trains copiés dans `out`.
   */
  uint8_t getActiveTrains(LiveTrainInfo out[], uint8_t maxOut,
                          int8_t* outSelectedIdx, uint8_t* outFilterIdx);

  /// Demande la sélection d'un train depuis le Web (`-1` = retour à la vue globale avec horloge).
  void requestSelectTrain(int8_t idx);     // -1 = vue globale (heure)

  /// Demande l'application d'un filtre famille/ligne depuis le Web (`0`=TOUS, `1`=ALLR, `2`=ALRE, `3`=ALLS, `4..17`=R1..S52).
  void requestSetFilterIdx(uint8_t idx);   // 0=TOUS, 1=ALLR, 2=ALRE, 3=ALLS, 4..17=R1..S52

  /// Demande une resynchronisation API immédiate depuis le Web (équivalent d'un clic court encodeur `SYNC`).
  void requestSync();                      // équivalent clic court encodeur (SYNC)
}
