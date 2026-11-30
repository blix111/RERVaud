/**
 * @file json_filter.cpp
 * @brief Définition du filtre ArduinoJson utilisé lors du streaming de `search.ch`.
 *
 * L'API `http://search.ch/timetable/api/stationboard.json` renvoie pour chaque départ
 * une structure très verbeuse (coordonnées GPS, voies, couleurs CSS, icônes, remarques…).
 * Ce filtre déclaratif indique à `ArduinoJson` quels nœuds extraire en mémoire et jette
 * tout le reste durant la lecture du socket TCP, ce qui est indispensable sur ESP32-S3
 * sans PSRAM.
 */
#include "json_filter.h"

/**
 * @brief Construit le masque de filtrage ArduinoJson pour `stationboard.json` (`search.ch`).
 *
 * La convention ArduinoJson consiste à mettre `true` sur chaque feuille à conserver et à
 * créer un élément modèle (`add<JsonObject>()`) dans chaque tableau JSON (`connections`,
 * `subsequent_stops`) pour appliquer le filtre à tous ses éléments.
 *
 * @return Document de filtrage prêt à être transmis à `DeserializationOption::Filter(...)`.
 */
JsonDocument buildStationboardFilter() {
  JsonDocument filter;
  // Tableau racine des départs de la gare interrogée
  JsonObject c = filter["connections"].add<JsonObject>();
  c["time"] = true;              // Horaire théorique de départ au format "YYYY-MM-DD HH:MM:SS"
  c["*G"] = true;                // Catégorie CFF / RER (ex. "R", "RE", "S")
  c["*L"] = true;                // Numéro de ligne (ex. "1", "33", "40")
  c["*Z"] = true;                // Numéro unique de course / train (ex. "12456") pour déduplication
  c["line"] = true;              // Libellé complet de ligne de secours (ex. "R1", "RE33")
  c["dep_delay"] = true;         // Retard au départ ("+0", "+5", "X" si supprimé)
  c["arr_delay"] = true;         // Retard à l'arrivée au point d'interrogation
  c["terminal"]["name"] = true;  // Nom du terminus final (affiché sur le 14 segments et le Web)

  // Tableau des arrêts suivants le long de l'itinéraire complet de la course
  JsonObject s = c["subsequent_stops"].add<JsonObject>();
  s["name"] = true;              // Nom officiel de la gare d'arrêt (mappé sur GARES[])
  s["arr"] = true;               // Heure théorique d'arrivée à cet arrêt
  s["dep"] = true;               // Heure théorique de départ de cet arrêt
  s["arr_delay"] = true;         // Retard réel/prévu à l'arrivée ("+3", "X", etc.)
  s["dep_delay"] = true;         // Retard réel/prévu au départ
  return filter;
}
