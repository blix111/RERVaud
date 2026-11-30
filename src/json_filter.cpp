#include "json_filter.h"

JsonDocument buildStationboardFilter() {
  JsonDocument filter;
  JsonObject sb = filter["stationboard"].add<JsonObject>();
  sb["name"] = true;
  sb["category"] = true;
  sb["number"] = true;
  sb["to"] = true;
  sb["stop"]["departure"] = true;
  sb["stop"]["delay"] = true;
  JsonObject pl = sb["passList"].add<JsonObject>();
  pl["station"]["name"] = true;
  pl["arrival"] = true;
  pl["departure"] = true;
  pl["delay"] = true;
  pl["prognosis"]["arrival"] = true;
  pl["prognosis"]["departure"] = true;
  return filter;
}
