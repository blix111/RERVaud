// =============================================================================
// colors.cpp — Implémentation de la palette des lignes RER Vaud et NVS
// =============================================================================
// Rôle :
//   Stocke les couleurs par défaut (`DEFAULT_SPECS`) et actives (`LIGNE_SPECS`)
//   des 14 lignes du réseau, calcule la couleur instantanée avec gestion de
//   l'alternance bicolore (S30/S40/S41) et gère la sauvegarde dans la partition
//   NVS (namespace `"tb_colors"`, clés `"specs"` et `"alt_ms"`).
// =============================================================================

#include "colors.h"
#include <Preferences.h>
#include <string.h>

namespace {
  // Teintes partagées par les lignes régionales fribourgeoises/RER S30, S40, S41
  // qui alternent visuellement entre rose et cyan pour se distinguer des lignes R.
  constexpr LineColor ROSE = {0xFF, 0x33, 0x99};
  constexpr LineColor CYAN = {0x00, 0xCC, 0xCC};

  // Palette d'usine (en flash), indexée strictement dans l'ordre de `LigneId`.
  // Pour les lignes non alternantes, `secondaire` est identique à `primaire`.
  const LigneSpec DEFAULT_SPECS[(size_t)LigneId::COUNT] = {
    { {0xFF, 0x66, 0x00}, {0xFF, 0x66, 0x00}, false }, // R1    orange (Grandson-St Maurice)
    { {0xFF, 0x00, 0x00}, {0xFF, 0x00, 0x00}, false }, // R2    rouge
    { {0x00, 0x33, 0x99}, {0x00, 0x33, 0x99}, false }, // R3    bleu foncé
    { {0x00, 0x99, 0xFF}, {0x00, 0x99, 0xFF}, false }, // R4    bleu clair
    { {0xFF, 0xCC, 0x00}, {0xFF, 0xCC, 0x00}, false }, // R7    jaune
    { {0x66, 0xCC, 0x33}, {0x66, 0xCC, 0x33}, false }, // R8    vert clair
    { {0x00, 0x66, 0x22}, {0x00, 0x66, 0x22}, false }, // R9    vert foncé
    { {0x99, 0x33, 0xCC}, {0x99, 0x33, 0xCC}, false }, // R13   violet
    { {0x8B, 0x45, 0x13}, {0x8B, 0x45, 0x13}, false }, // RE33  marron
    { {0x80, 0x00, 0x20}, {0x80, 0x00, 0x20}, false }, // S5    bordeaux
    { ROSE,               CYAN,               true  }, // S30   alterne rose/cyan
    { ROSE,               CYAN,               true  }, // S40   alterne rose/cyan
    { ROSE,               CYAN,               true  }, // S41   alterne rose/cyan
    { {0xFF, 0xFF, 0xFF}, {0xFF, 0xFF, 0xFF}, false }, // S52   blanc
  };
}

// Table active en RAM, écrasée par `Colors::begin()` si une personnalisation
// valide existe en NVS ou modifiée à la volée depuis le Studio Web/USB.
LigneSpec LIGNE_SPECS[(size_t)LigneId::COUNT] = {
  { {0xFF, 0x66, 0x00}, {0xFF, 0x66, 0x00}, false },
  { {0xFF, 0x00, 0x00}, {0xFF, 0x00, 0x00}, false },
  { {0x00, 0x33, 0x99}, {0x00, 0x33, 0x99}, false },
  { {0x00, 0x99, 0xFF}, {0x00, 0x99, 0xFF}, false },
  { {0xFF, 0xCC, 0x00}, {0xFF, 0xCC, 0x00}, false },
  { {0x66, 0xCC, 0x33}, {0x66, 0xCC, 0x33}, false },
  { {0x00, 0x66, 0x22}, {0x00, 0x66, 0x22}, false },
  { {0x99, 0x33, 0xCC}, {0x99, 0x33, 0xCC}, false },
  { {0x8B, 0x45, 0x13}, {0x8B, 0x45, 0x13}, false },
  { {0x80, 0x00, 0x20}, {0x80, 0x00, 0x20}, false },
  { ROSE,               CYAN,               true  },
  { ROSE,               CYAN,               true  },
  { ROSE,               CYAN,               true  },
  { {0xFF, 0xFF, 0xFF}, {0xFF, 0xFF, 0xFF}, false },
};

// Demi-période active (ms) pour le basculement primaire <-> secondaire.
uint32_t g_ligneAlternationPeriodMs = LIGNE_ALTERNATION_PERIOD_MS;

// Noms textuels alignés sur `LigneId`, utilisés pour l'affichage 14 segments et les API.
const char* const LIGNE_NOMS[(size_t)LigneId::COUNT] = {
  "R1", "R2", "R3", "R4", "R7", "R8", "R9", "R13", "RE33", "S5", "S30", "S40", "S41", "S52",
};

/// Retourne une référence constante vers la spécification active de la ligne `id`.
const LigneSpec& specForLigne(LigneId id) {
  return LIGNE_SPECS[(size_t)id];
}

/// Retourne le nom court (ex. `"R1"`, `"RE33"`) de la ligne `id`.
const char* nomForLigne(LigneId id) {
  return LIGNE_NOMS[(size_t)id];
}

/// Calcule la couleur à afficher à l'instant `nowMs`.
/// Pour une ligne alternante, divise `nowMs` par la période active (plancher de
/// sécurité à 200 ms pour éviter une division par zéro ou un scintillement illisible)
/// et sélectionne `primaire` sur les intervalles pairs, `secondaire` sur les impairs.
LineColor colorForLigne(LigneId id, uint32_t nowMs) {
  const LigneSpec& spec = specForLigne(id);
  if (!spec.alterne) return spec.primaire;
  uint32_t period = (g_ligneAlternationPeriodMs >= 200) ? g_ligneAlternationPeriodMs : 1500;
  bool phase = (nowMs / period) % 2 == 0;
  return phase ? spec.primaire : spec.secondaire;
}

namespace Colors {
  /// Initialise `LIGNE_SPECS` depuis `DEFAULT_SPECS`, puis charge le blob NVS
  /// `"tb_colors"/"specs"` uniquement si sa taille correspond exactement à
  /// `sizeof(LIGNE_SPECS)` (protection contre une évolution du nombre de lignes).
  void begin() {
    memcpy(LIGNE_SPECS, DEFAULT_SPECS, sizeof(LIGNE_SPECS));
    Preferences prefs;
    if (prefs.begin("tb_colors", true)) {
      if (prefs.getBytesLength("specs") == sizeof(LIGNE_SPECS)) {
        prefs.getBytes("specs", LIGNE_SPECS, sizeof(LIGNE_SPECS));
      }
      g_ligneAlternationPeriodMs = prefs.getUInt("alt_ms", LIGNE_ALTERNATION_PERIOD_MS);
      prefs.end();
    }
  }

  /// Modifie en RAM la couleur d'une ligne (utilisé par le Studio Web/USB).
  /// Si `alterne` est `false`, aligne `secondaire` sur `primaire` par cohérence.
  void setSpec(LigneId id, LineColor primaire, LineColor secondaire, bool alterne) {
    if ((size_t)id >= (size_t)LigneId::COUNT) return;
    LIGNE_SPECS[(size_t)id].primaire = primaire;
    LIGNE_SPECS[(size_t)id].secondaire = alterne ? secondaire : primaire;
    LIGNE_SPECS[(size_t)id].alterne = alterne;
  }

  /// Persiste la palette active et la période d'alternance dans la flash NVS.
  void saveToNvs() {
    Preferences prefs;
    if (prefs.begin("tb_colors", false)) {
      prefs.putBytes("specs", LIGNE_SPECS, sizeof(LIGNE_SPECS));
      prefs.putUInt("alt_ms", g_ligneAlternationPeriodMs);
      prefs.end();
    }
  }

  /// Réinitialise toutes les lignes aux valeurs d'usine et réécrit la NVS.
  void resetDefaults() {
    memcpy(LIGNE_SPECS, DEFAULT_SPECS, sizeof(LIGNE_SPECS));
    g_ligneAlternationPeriodMs = LIGNE_ALTERNATION_PERIOD_MS;
    saveToNvs();
  }
}

