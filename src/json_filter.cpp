#include "json_filter.h"

JsonDocument buildStationboardFilter() {
  JsonDocument filter;
  JsonObject c = filter["connections"].add<JsonObject>();
  c["time"] = true;
  c["*G"] = true;
  c["*L"] = true;
  c["*Z"] = true;
  c["line"] = true;
  c["dep_delay"] = true;
  c["arr_delay"] = true;
  c["terminal"]["name"] = true;
  JsonObject s = c["subsequent_stops"].add<JsonObject>();
  s["name"] = true;
  s["arr"] = true;
  s["dep"] = true;
  s["arr_delay"] = true;
  s["dep_delay"] = true;
  return filter;
}
