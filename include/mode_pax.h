/**
 * @file mode_pax.h
 * @brief Mode Affluence voyageurs (PAX) : visualisation de la fréquentation des gares sur la carte LED.
 *
 * Rôle dans l'architecture (Core 1 — affichage & interactions) :
 * - Éteint les tronçons ferroviaires pour mettre exclusivement en valeur les gares physiques
 *   avec une intensité lumineuse blanc chaud suivant une courbe gamma en 6 paliers d'affluence.
 * - Permet de sélectionner une gare via l'encodeur rotatif ou l'interface Web (clignotement blanc
 *   et défilement du nom de la gare sur l'afficheur 14 segments) avant retour automatique à la vue globale.
 */
#pragma once
#include <Arduino.h>

namespace ModePax {
  /// Initialise le mode PAX (vue globale, défilement `"INFLUENCE"` et peinture initiale des gares).
  void begin();

  /// Boucle de rendu appelée sur Core 1 (applique les requêtes Web, gère le timeout de sélection et le clignotement).
  void render();

  /// Rotation de l'encodeur : passe à la gare physique suivante/précédente et affiche son nom.
  void handleEncoderDelta(int delta);

  /// Retourne l'indice `GARES[]` de la gare actuellement sélectionnée (`-1` si vue globale).
  int8_t getSelectedGare();

  /// Demande thread-safe depuis le Web de sélectionner une gare (`-1` = retour à la vue globale).
  void requestSelectGare(int8_t gareIdx); // -1 = vue globale
}
