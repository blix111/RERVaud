/**
 * @file mode_pmr.h
 * @brief Mode Accessibilité PMR (LHand) : visualisation de la conformité d'accès des gares sur la carte LED.
 *
 * Rôle dans l'architecture (Core 1 — affichage & interactions) :
 * - Éteint les tronçons et allume chaque gare physique dans sa couleur réglementaire LHand
 *   (vert = conforme, orange = partiellement conforme, rouge = non conforme, bleu = inconnu).
 * - Permet de parcourir individuellement les gares à l'encodeur ou depuis le portail Web
 *   (clignotement blanc + nom court sur l'afficheur 14 segments) avec retour automatique à la vue globale.
 */
#pragma once
#include <Arduino.h>

namespace ModePmr {
  /// Initialise le mode PMR (vue globale, défilement `"ACCESSIBILITE"` et peinture initiale des gares).
  void begin();

  /// Boucle de rendu appelée sur Core 1 (applique les requêtes Web, gère le timeout de sélection et le clignotement).
  void render();

  /// Rotation de l'encodeur : sélectionne la gare physique suivante/précédente et affiche son nom court (4 car.).
  void handleEncoderDelta(int delta);

  /// Retourne l'indice `GARES[]` de la gare actuellement sélectionnée (`-1` si vue globale).
  int8_t getSelectedGare();

  /// Demande thread-safe depuis le Web de sélectionner une gare (`-1` = retour à la vue globale).
  void requestSelectGare(int8_t gareIdx); // -1 = vue globale
}
