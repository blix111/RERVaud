#pragma once
#include <Arduino.h>

namespace WifiManager {
  enum class State { IDLE, SCANNING, CONNECTING, CONNECTED, PORTAL_ACTIVE, FAILED };

  void begin();          // Démarre AP permanent + serveur Web + connexion STA si SSID sauvegardé
  bool isConnected();
  bool isWebActive();    // true si le portail Web a reçu une requête récemment
  State state();
  void loop();           // Gère connexion/reconnexion STA (appelé depuis taskCore0Network)
  void handleWeb();      // Sert DNS + WebServer sans être bloqué par les requêtes HTTPS
  void saveCredentials(const char* ssid, const char* pass);
}
