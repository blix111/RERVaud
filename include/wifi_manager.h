/**
 * @file wifi_manager.h
 * @brief Gestionnaire Wi-Fi dual-mode (AP permanent + Station STA), portail captif, mDNS et API Web.
 *
 * Architecture multi-tâches sur Core 0 :
 * - Le TrainBoard maintient en permanence un point d'accès local (`TrainBoard-Setup`, `192.168.4.1`)
 *   avec serveur DNS wildcard (portail captif) et serveur HTTP sur le port 80, tout en se connectant
 *   simultanément en mode Station (STA) au réseau Wi-Fi configuré en NVS (accessible aussi via
 *   `http://trainboard.local` grâce à mDNS).
 * - `loop()` est appelé par `taskCore0Network` pour superviser la machine d'états Wi-Fi (connexion,
 *   timeout, reconnexion périodique), tandis que `handleWeb()` peut être appelé depuis une tâche
 *   dédiée sur Core 0 afin que l'interface Web reste fluide même pendant les requêtes HTTP `search.ch`.
 */
#pragma once
#include <Arduino.h>

namespace WifiManager {
  /**
   * @brief États possibles de la machine d'états Wi-Fi STA/AP.
   */
  enum class State {
    IDLE,          ///< Non initialisé
    SCANNING,      ///< Scan Wi-Fi en cours (réservé)
    CONNECTING,    ///< Tentative de connexion STA au réseau sauvegardé en NVS
    CONNECTED,     ///< Connecté au Wi-Fi STA (mDNS actif + accès Internet pour NTP et search.ch)
    PORTAL_ACTIVE, ///< Mode point d'accès autonome (`TrainBoard-Setup`) avec retentative périodique STA
    FAILED         ///< Échec de connexion (réservé)
  };

  /// Charge les identifiants NVS, démarre l'AP permanent + DNS + serveur Web, puis lance la connexion STA si un SSID existe.
  void begin();

  /// Indique si le module est actuellement connecté en mode Station (STA) avec une liaison Wi-Fi active.
  bool isConnected();

  /// Retourne `true` si un utilisateur a sollicité le serveur Web récemment (permet de ralentir le polling API pour préserver la réactivité).
  bool isWebActive();

  /// Retourne l'état courant de la machine d'états Wi-Fi.
  State state();

  /// Supervise la connexion/reconnexion STA, le timeout et le démarrage mDNS (appelé périodiquement depuis `taskCore0Network`).
  void loop();

  /// Traite les requêtes DNS (portail captif) et HTTP du serveur Web sans être bloqué par les appels HTTP `search.ch`.
  void handleWeb();

  /// Enregistre un nouveau couple SSID / mot de passe en mémoire flash NVS (namespace `"trainboard"`).
  void saveCredentials(const char* ssid, const char* pass);
}
