#pragma once
#include <Arduino.h>
#include "shared_state.h"

namespace ApiClient {
  // Interroge transport.opendata.ch/v1/stationboard avec passList filtrée en streaming
  // (ArduinoJson DeserializationOption::Filter) et extrait les courses réelles LiveTrip
  // avec leurs vrais horaires d'arrivée/départ et retards arrêt par arrêt.
  bool fetchStationTrips(const char* stationApiName,
                         LiveTrip out[], uint8_t maxOut, uint8_t* outCount);
}
