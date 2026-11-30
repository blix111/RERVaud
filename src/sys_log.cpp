#include "sys_log.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace {
  constexpr uint8_t  LOG_CAPACITY = 30;
  constexpr uint8_t  LOG_MSG_LEN  = 112;

  struct LogEntry {
    uint32_t seq;
    uint32_t uptimeMs;
    SysLog::Level level;
    char msg[LOG_MSG_LEN];
  };

  portMUX_TYPE g_logMux = portMUX_INITIALIZER_UNLOCKED;
  LogEntry g_ring[LOG_CAPACITY];
  uint8_t  g_head  = 0;
  uint8_t  g_count = 0;
  uint32_t g_nextSeq = 1;

  SysLog::LastApiInfo g_lastApi = {};

  const char* levelTag(SysLog::Level lvl) {
    switch (lvl) {
      case SysLog::Level::OK:   return "OK";
      case SysLog::Level::WARN: return "WARN";
      case SysLog::Level::ERR:  return "ERR";
      case SysLog::Level::API:  return "API";
      default:                  return "INFO";
    }
  }

  void appendRaw(char* dst, size_t dstSize, size_t& pos, const char* s) {
    while (*s && pos + 1 < dstSize) {
      dst[pos++] = *s++;
    }
    dst[pos] = '\0';
  }

  void appendJsonStr(char* dst, size_t dstSize, size_t& pos, const char* s) {
    if (pos + 2 >= dstSize) return;
    dst[pos++] = '"';
    for (size_t i = 0; s[i] != '\0'; i++) {
      unsigned char c = (unsigned char)s[i];
      if (c == '"' || c == '\\') {
        if (pos + 3 >= dstSize) break;
        dst[pos++] = '\\';
        dst[pos++] = (char)c;
      } else if (c >= 0x20) {
        if (pos + 2 >= dstSize) break;
        dst[pos++] = (char)c;
      }
    }
    if (pos + 1 < dstSize) dst[pos++] = '"';
    dst[pos] = '\0';
  }
}

namespace SysLog {
  void logf(Level lvl, const char* fmt, ...) {
    char buf[LOG_MSG_LEN];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    uint32_t now = millis();
    portENTER_CRITICAL(&g_logMux);
    LogEntry& e = g_ring[g_head];
    e.seq      = g_nextSeq++;
    e.uptimeMs = now;
    e.level    = lvl;
    strlcpy(e.msg, buf, sizeof(e.msg));
    g_head = (uint8_t)((g_head + 1) % LOG_CAPACITY);
    if (g_count < LOG_CAPACITY) g_count++;
    portEXIT_CRITICAL(&g_logMux);

    if (Serial) {
      Serial.printf("[%lu.%01lu][%s] %s\n", (unsigned long)(now / 1000),
                    (unsigned long)((now % 1000) / 100), levelTag(lvl), buf);
    }
  }

  void clear() {
    portENTER_CRITICAL(&g_logMux);
    g_head  = 0;
    g_count = 0;
    portEXIT_CRITICAL(&g_logMux);
  }

  size_t writeJson(char* out, size_t outSize) {
    if (outSize < 4) return 0;
    LogEntry snap[LOG_CAPACITY];
    uint8_t n = 0;

    portENTER_CRITICAL(&g_logMux);
    n = g_count;
    uint8_t start = (uint8_t)((g_head + LOG_CAPACITY - g_count) % LOG_CAPACITY);
    for (uint8_t i = 0; i < n; i++) {
      snap[i] = g_ring[(start + i) % LOG_CAPACITY];
    }
    portEXIT_CRITICAL(&g_logMux);

    size_t pos = 0;
    out[0] = '\0';
    appendRaw(out, outSize, pos, "[");
    for (uint8_t i = 0; i < n; i++) {
      if (pos + 180 >= outSize) break;
      if (i > 0) appendRaw(out, outSize, pos, ",");
      char hdr[64];
      snprintf(hdr, sizeof(hdr), "{\"id\":%lu,\"ms\":%lu,\"lvl\":\"%s\",\"msg\":",
               (unsigned long)snap[i].seq,
               (unsigned long)snap[i].uptimeMs,
               levelTag(snap[i].level));
      appendRaw(out, outSize, pos, hdr);
      appendJsonStr(out, outSize, pos, snap[i].msg);
      appendRaw(out, outSize, pos, "}");
    }
    appendRaw(out, outSize, pos, "]");
    return pos;
  }

  void setLastApiCall(const char* station, const char* url, int httpCode,
                      uint16_t durationMs, uint8_t count, bool ok) {
    uint32_t now = millis();
    portENTER_CRITICAL(&g_logMux);
    strlcpy(g_lastApi.station, station ? station : "", sizeof(g_lastApi.station));
    strlcpy(g_lastApi.url, url ? url : "", sizeof(g_lastApi.url));
    g_lastApi.httpCode   = (int16_t)httpCode;
    g_lastApi.durationMs = durationMs;
    g_lastApi.count      = count;
    g_lastApi.uptimeMs   = now;
    g_lastApi.ok         = ok;
    portEXIT_CRITICAL(&g_logMux);
  }

  void getLastApiCall(LastApiInfo& out) {
    portENTER_CRITICAL(&g_logMux);
    out = g_lastApi;
    portEXIT_CRITICAL(&g_logMux);
  }
}
