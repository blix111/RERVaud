/**
 * @file api_client.h
 * @brief Client HTTP temps réel vers l'API publique suisse search.ch (horaires CFF / RER Vaud).
 *
 * Rôle dans l'architecture (Core 0 — tâche réseau `taskCore0Network`) :
 * - Interroge l'endpoint `http://search.ch/timetable/api/stationboard.json` en HTTP direct
 *   (sans TLS/HTTPS, ce qui libère ~50 Ko de heap et divise la latence réseau par ~6).
 * - Utilise un filtrage JSON en streaming (`buildStationboardFilter()` + lecteur tamponné 1 Ko)
 *   pour ne conserver que les champs utiles sans dépasser la RAM interne de l'ESP32-S3 (0 PSRAM).
 * - Convertit les départs bruts en courses structurées `LiveTrip` prêtes à être fusionnées dans
 *   `g_sharedData` et interpolées en temps réel sur la carte LED par `ModeLive`.
 */
#pragma once
#include <Arduino.h>
#include "shared_state.h"

namespace ApiClient {
  /**
   * @brief Récupère les courses RER Vaud au départ d'une gare pivot via l'API `search.ch`.
   *
   * Effectue une requête HTTP GET sur `stationboard.json` (avec `show_delays=1` et
   * `show_subsequent_stops=1`), filtre les trains appartenant réellement au réseau RER Vaud,
   * résout chaque arrêt sur les gares du PCB et propage les retards intermédiaires.
   *
   * @param stationApiName Nom exact de la gare attendu par `search.ch` (ex. `"Lausanne"`, `"Renens VD"`).
   * @param out            Tableau de sortie recevant les courses `LiveTrip` extraites.
   * @param maxOut         Capacité maximale du tableau `out` (typiquement `MAX_FETCH_TRIPS`).
   * @param outCount       Pointeur recevant le nombre effectif de courses écrites dans `out`.
   * @return `true` si la requête HTTP 200 et le décodage JSON ont réussi, `false` sinon.
   */
  bool fetchStationTrips(const char* stationApiName,
                         LiveTrip out[], uint8_t maxOut, uint8_t* outCount);
}
