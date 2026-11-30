#pragma once
#include <Arduino.h>

namespace SysLog {
  enum class Level : uint8_t { INFO, OK, WARN, ERR, API };

  struct LastApiInfo {
    char station[32];
    char url[192];
    int16_t httpCode;
    uint16_t durationMs;
    uint8_t count;
    uint32_t uptimeMs;
    bool ok;
  };

  void logf(Level lvl, const char* fmt, ...);
  void clear();
  size_t writeJson(char* out, size_t outSize);

  void setLastApiCall(const char* station, const char* url, int httpCode,
                      uint16_t durationMs, uint8_t count, bool ok);
  void getLastApiCall(LastApiInfo& out);
}
