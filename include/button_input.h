#pragma once
#include <Arduino.h>

// =============================================================================
// button_input.h — Acquisition des boutons poussoirs et de l'encodeur rotatif
// =============================================================================
// Rôle :
//   Fournit une interface non bloquante pour lire l'encodeur rotatif en
//   quadrature et les deux boutons poussoirs physiques (clic de l'encodeur et
//   bouton secondaire `NAV2`), avec détection des appuis courts, appuis longs,
//   maintien prolongé (menu luminosité) et combinaisons `NAV2 + rotation`.
//
// Architecture FreeRTOS :
//   - Les fronts de l'encodeur (pins A et B) sont capturés par une ISR placée
//     en IRAM (`encoderIsr`) utilisant une table de transition en code de Gray
//     protégée par un spinlock (`portMUX_TYPE`).
//   - `poll()`, `take*Delta()` et `popEvent()` sont appelés exclusivement sur
//     Core 1 dans `taskCore1Ui` à 200 Hz (toutes les 5 ms).
// =============================================================================

/// Identifiant de la source physique d'un événement bouton.
enum class ButtonId : uint8_t {
  ENCODER, ///< Bouton poussoir intégré à l'axe de l'encodeur rotatif
  NAV2,    ///< Bouton de navigation secondaire (changement de mode / modificateur)
  BOTH     ///< Combinaison logique (maintien encodeur seul ou encodeur + NAV2)
};

/// Nature du geste détecté sur un bouton.
enum class ButtonEventType : uint8_t {
  SHORT_PRESS, ///< Appui bref validé au relâchement (>= 30 ms, < seuil long)
  LONG_PRESS,  ///< Appui long détecté dès 600 ms de maintien (sur NAV2)
  HOLD_3S,     ///< Maintien prolongé (~2.5 s) ouvrant/fermant le menu luminosité
  HOLD_ROTATE  ///< Bascule vers/depuis `LIVE_TRAINS` (géré côté `ModeManager`)
};

/// Événement discret dépilé par `taskCore1Ui` et routé vers `ModeManager` / modes.
struct ButtonEvent {
  ButtonId button;      ///< Bouton (ou combinaison) concerné
  ButtonEventType type; ///< Type de geste détecté
};

namespace ButtonInput {
  /// Configure les 4 broches en `INPUT_PULLUP`, lit l'état initial A/B et
  /// attache les interruptions matérielles `CHANGE` sur l'encodeur.
  void begin();

  /// Met à jour les machines à états des boutons et transfère les crans
  /// accumulés par l'ISR. À appeler à chaque tick de `taskCore1Ui` (non bloquant).
  void poll();

  /// Retourne le nombre de crans d'encodeur tournés sans bouton maintenu
  /// depuis le dernier appel, puis remet ce compteur à zéro.
  int takeEncoderDelta();

  /// Retourne le nombre de crans tournés pendant que `NAV2` est maintenu
  /// (filtrage de ligne en LIVE, vitesse de serpentin en EXPLORE), puis remet à zéro.
  int takeNavHeldEncoderDelta();

  /// Dépile le prochain événement bouton de la file FIFO interne (taille 8).
  /// Retourne `true` si un événement a été extrait dans `outEvent`, `false` si vide.
  bool popEvent(ButtonEvent& outEvent);
}

