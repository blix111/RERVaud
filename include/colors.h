#pragma once
#include <Arduino.h>

// =============================================================================
// colors.h — Palette RGB des lignes RER Vaud et alternance temporelle
// =============================================================================
// Rôle :
//   Définit l'identifiant de chaque ligne ferroviaire représentée sur la carte
//   (R1..S52), sa couleur primaire/secondaire, le calcul de couleur à l'instant
//   `nowMs` (pour les lignes bicolores alternantes) et la persistance en NVS.
//
// Architecture FreeRTOS :
//   - Initialisé une fois au boot dans `SharedState::begin()`.
//   - Lu à 50 Hz depuis Core 1 (`taskCore1Ui`) lors du rendu des LEDs.
//   - Modifiable à chaud depuis le Studio Web/USB (Core 0 / `loop()`).
//
// Clés NVS (namespace "tb_colors") :
//   - "specs"  : bloc binaire contenant le tableau `LIGNE_SPECS` complet.
//   - "alt_ms" : période d'alternance en millisecondes (`g_ligneAlternationPeriodMs`).
// =============================================================================

/// Identifiant numérique des 14 lignes gérées par le TrainBoard.
/// L'ordre doit rester strictement aligné avec `LIGNE_SPECS[]`, `LIGNE_NOMS[]`
/// et l'interface Studio Web/USB. `COUNT` sert de sentinelle pour la taille.
enum class LigneId : uint8_t {
  R1, R2, R3, R4, R7, R8, R9, R13, RE33, S5, S30, S40, S41, S52, COUNT
};

/// Couleur RGB 24 bits (composantes 0..255 avant application de la luminosité globale).
struct LineColor { uint8_t r, g, b; };

/// Spécification visuelle d'une ligne ferroviaire.
/// Les lignes S30, S40 et S41 alternent entre deux couleurs dans le temps au lieu
/// d'avoir une couleur fixe ; pour une ligne fixe (`alterne == false`),
/// `secondaire` vaut `primaire`, ce qui permet un traitement uniforme.
struct LigneSpec {
  LineColor primaire;   ///< Couleur principale (phase paire)
  LineColor secondaire; ///< Couleur secondaire (phase impaire si `alterne == true`)
  bool alterne;         ///< true si la ligne clignote entre primaire et secondaire
};

/// Période par défaut d'une demi-alternance (en ms) pour les lignes bicolores.
constexpr uint32_t LIGNE_ALTERNATION_PERIOD_MS = 1500;

/// Table active des spécifications de couleur (modifiable en RAM et sauvée en NVS).
extern LigneSpec LIGNE_SPECS[(size_t)LigneId::COUNT];
/// Période d'alternance courante (ms), configurable depuis le Studio Web/USB.
extern uint32_t g_ligneAlternationPeriodMs;
/// Libellés textuels officiels des lignes ("R1", "RE33", "S30", ...).
extern const char* const LIGNE_NOMS[(size_t)LigneId::COUNT];

/// Retourne la spécification de couleur (`LigneSpec`) associée à une ligne.
const LigneSpec& specForLigne(LigneId id);

/// Retourne le nom court (chaîne C terminée par '\0') associé à une ligne.
const char* nomForLigne(LigneId id);

/// Calcule la couleur RGB à afficher à l'instant `nowMs` (millis()).
/// Gère automatiquement la bascule de phase pour les lignes alternantes.
LineColor colorForLigne(LigneId id, uint32_t nowMs);

namespace Colors {
  /// Charge les couleurs par défaut puis restaure la personnalisation depuis NVS ("tb_colors").
  void begin();
  /// Met à jour en RAM la spécification d'une ligne (sans sauvegarder immédiatement en NVS).
  void setSpec(LigneId id, LineColor primaire, LineColor secondaire, bool alterne);
  /// Écrit la table `LIGNE_SPECS` et `g_ligneAlternationPeriodMs` dans la flash NVS.
  void saveToNvs();
  /// Restaure les couleurs d'usine et les enregistre immédiatement en NVS.
  void resetDefaults();
}

