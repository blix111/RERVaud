/**
 * @file json_filter.h
 * @brief Construction du filtre ArduinoJson pour le décodage en streaming de l'API `search.ch`.
 *
 * Les réponses JSON de `search.ch/timetable/api/stationboard.json` (avec `subsequent_stops`)
 * peuvent dépasser plusieurs dizaines de kilo-octets. Comme l'ESP32-S3 cible fonctionne sans
 * PSRAM, `DeserializationOption::Filter` écarte à la volée tous les champs inutilisés dès la
 * lecture du flux TCP, maintenant l'empreinte mémoire du `JsonDocument` très faible.
 */
#pragma once
#include <ArduinoJson.h>

/**
 * @brief Construit et retourne le document de filtrage ArduinoJson pour `stationboard.json` (`search.ch`).
 *
 * Ne retient que les clés strictement consommées par `ApiClient::fetchStationTrips()` :
 * - identifiants de ligne/course (`*G`, `*L`, `*Z`, `line`),
 * - horaire de départ, retards (`time`, `dep_delay`, `arr_delay`) et terminus (`terminal.name`),
 * - liste des arrêts suivants (`subsequent_stops[]` : `name`, `arr`, `dep`, `arr_delay`, `dep_delay`).
 *
 * @return `JsonDocument` prêt à être passé à `DeserializationOption::Filter(...)`.
 */
JsonDocument buildStationboardFilter();
