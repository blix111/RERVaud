#pragma once
#include <Arduino.h>
#include "colors.h"

// =============================================================================
// stations.h — Modèle topologique du réseau RER Vaud mappé sur les LEDs du PCB
// =============================================================================
// Rôle :
//   Décrit la correspondance entre la géographie ferroviaire (28 gares + 1
//   sentinelle hors-PCB et 201 tronçons SMD) et les adresses physiques
//   `(bus, index)` des LEDs du PCB. Fournit également les chaînes ordonnées
//   de gares par ligne (`LINE_CHAINS[]`) et l'ordonnancement physique des LEDs
//   de chaque tronçon (`getOrderedSegmentLeds()`), partagés entre `ModeLive`
//   (interpolation temps réel) et `ModeExplore` (animation Serpentin).
//
// Architecture FreeRTOS :
//   - Données constantes en flash (`const`), consultables simultanément sans
//     verrou par Core 0 (requêtes `search.ch`, résolution de noms) et Core 1
//     (rendu LEDs et afficheur 14 segments).
// =============================================================================

/// Adresse matérielle d'une LED physique sur le TrainBoard.
struct LedRef {
  uint8_t bus;   ///< Numéro de bus RMT (0..NUM_BUSES-1)
  uint8_t index; ///< Position de la LED dans la chaîne du bus (0..MAX_LEDS_PER_BUS-1)
};

/// Statut d'accessibilité selon la Loi sur l'égalité pour les handicapés (LHand),
/// utilisé par le mode `PMR` pour colorer chaque gare.
enum class LHandStatus : uint8_t {
  CONFORME = 0,      ///< Vert   : gare entièrement conforme à la LHand
  PARTIEL = 1,       ///< Orange : gare partiellement conforme à la LHand
  NON_CONFORME = 2,  ///< Rouge  : gare non conforme à la LHand
  INCONNU = 3        ///< Bleu   : statut d'accessibilité non renseigné
};

/// Descripteur d'une gare du réseau (ou de l'entrée sentinelle hors carte).
struct Gare {
  const char* nomCourt;   ///< Code court (4 car. max) affiché sur le 14 segments (ex. "LAUS")
  const char* nomAPI;     ///< Nom exact attendu par l'API horaires `search.ch` (ex. "Lausanne")
  LedRef led;             ///< Adresse LED THT 5 mm de la gare sur le PCB
  bool pivotAPI;          ///< true si la gare physique existe sur le PCB et est interrogée par l'API
  uint32_t voyageurs;     ///< Fréquentation moyenne (voyageurs / jour ouvrable) pour le mode PAX
  LHandStatus lhand;      ///< Statut d'accessibilité LHand affiché en mode PMR
};

/// Association d'une LED de voie à une ligne et à ses deux gares encadrantes.
/// `idxGareAmont` et `idxGareAval` sont définis par ligne, et non par LED :
/// sur un tronçon commun ou un embranchement, une même LED physique peut être
/// empruntée par plusieurs lignes qui divergent ensuite, chacune ayant ses propres
/// gares encadrantes pour l'interpolation des trains.
struct TronconLigne {
  LigneId ligne;        ///< Ligne empruntant cette LED de voie
  uint8_t idxGareAmont; ///< Index dans `GARES[]` de la gare située en amont
  uint8_t idxGareAval;  ///< Index dans `GARES[]` de la gare située en aval
};

/// Nombre maximal de lignes différentes pouvant partager une même LED de tronçon.
constexpr uint8_t MAX_LIGNES_PAR_TRONCON = 8;

/// Descripteur d'une LED SMD de voie (tronçon entre deux gares).
struct Troncon {
  LedRef led;                                  ///< Adresse physique `(bus, index)` de la LED SMD
  TronconLigne lignes[MAX_LIGNES_PAR_TRONCON]; ///< Lignes passant sur cette LED et leurs bornes
  uint8_t nbLignes;                            ///< Nombre d'entrées valides dans `lignes[]`
};

/// Chaîne ordonnée des indices `GARES[]` formant une branche complète d'une ligne RER Vaud.
/// Certaines lignes en Y (S5, S52) disposent de deux chaînes parcourues séquentiellement.
struct LineChain {
  uint8_t ligne;     ///< Indice `LigneId`
  uint8_t gares[14]; ///< Indices ordonnés dans `GARES[]` d'un terminus à l'autre
  uint8_t len;       ///< Nombre d'entrées valides dans `gares[]`
};

/// Table constante de toutes les gares du réseau (définie dans `stations.cpp`).
extern const Gare GARES[];
/// Nombre total d'entrées dans `GARES[]`.
extern const uint8_t NB_GARES;

/// Table constante de toutes les LEDs de voie (définie dans `stations.cpp`).
extern const Troncon TRONCONS[];
/// Nombre total d'entrées dans `TRONCONS[]`.
extern const uint8_t NB_TRONCONS;

/// Table constante des chaînes ordonnées de gares par ligne (définie dans `stations.cpp`).
extern const LineChain LINE_CHAINS[];
/// Nombre total de branches dans `LINE_CHAINS[]`.
extern const uint8_t NB_LINE_CHAINS;

/// Recherche l'index d'une gare dans `GARES[]` à partir de son code court (insensible
/// à la casse). Retourne `-1` si introuvable.
int findGareIndexByCode(const char* nomCourt);

/// Convertit la fréquentation journalière (`voyageurs`) d'une gare en 6 paliers
/// normalisés (10, 20, 40, 60, 80, 100 %) utilisés par le mode PAX.
uint8_t affluencePercentForGare(const Gare& g);

/// Retourne la couleur RGB associée à un statut d'accessibilité LHand (mode PMR).
LineColor colorForLHand(LHandStatus status);

/// Extrait dans l'ordre géographique `gareA -> gareB` les LEDs physiques d'un tronçon.
/// Gère les 3 liaisons multi-bus/inversées du PCB (`PALE<->PAYE`, `YVER<->RENE`, `KERZ<->HORS`).
/// Si `filterLigne >= 0`, ne retient que les LEDs appartenant à la ligne `(LigneId)filterLigne`.
/// Retourne le nombre de LEDs placées dans `out` (0 si les deux gares ne sont pas adjacentes).
uint8_t getOrderedSegmentLeds(uint8_t gareA, uint8_t gareB,
                              LedRef out[], uint8_t maxLeds,
                              int8_t filterLigne = -1);
