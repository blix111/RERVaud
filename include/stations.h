#pragma once
#include <Arduino.h>
#include "colors.h"

// =============================================================================
// stations.h — Modèle topologique du réseau RER Vaud mappé sur les LEDs du PCB
// =============================================================================
// Rôle :
//   Décrit la correspondance entre la géographie ferroviaire (gares et tronçons
//   de voie) et les adresses physiques `(bus, index)` des LEDs du PCB.
//   Les tables constantes `GARES[]` et `TRONCONS[]` sont définies dans
//   `stations.cpp` (générées/exportées via l'outil de calibration `CalibTool`).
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
  const char* nomCourt;   ///< Code court (4 car. max) affiché sur le 14 segments (ex. "LSN ")
  const char* nomAPI;     ///< Nom exact attendu par l'API horaires `search.ch` (ex. "Lausanne")
  LedRef led;             ///< Adresse LED THT 5 mm de la gare sur le PCB
  bool pivotAPI;          ///< true si la gare est interrogée activement par le poller API
  uint8_t niveauPMR;      ///< Ancien champ PMR (0 = inconnu, conservé pour rétrocompatibilité)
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

/// Table constante de toutes les gares du réseau (définie dans `stations.cpp`).
extern const Gare GARES[];
/// Nombre total d'entrées dans `GARES[]`.
extern const uint8_t NB_GARES;

/// Table constante de toutes les LEDs de voie (définie dans `stations.cpp`).
extern const Troncon TRONCONS[];
/// Nombre total d'entrées dans `TRONCONS[]`.
extern const uint8_t NB_TRONCONS;

/// Recherche l'index d'une gare dans `GARES[]` à partir de son code court (insensible
/// aux espaces/casse selon implémentation). Retourne `-1` si introuvable.
int findGareIndexByCode(const char* nomCourt);

/// Convertit la fréquentation journalière (`voyageurs`) d'une gare en pourcentage
/// normalisé (0..100 %) utilisé pour l'affichage et l'échelle colorimétrique PAX.
uint8_t affluencePercentForGare(const Gare& g);

/// Retourne la couleur RGB associée à un statut d'accessibilité LHand.
LineColor colorForLHand(LHandStatus status);

