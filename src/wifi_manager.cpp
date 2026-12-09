/**
 * @file wifi_manager.cpp
 * @brief Gestionnaire Wi-Fi AP+STA permanent, portail captif DNS, mDNS (`trainboard.local`) et API Web REST (Core 0).
 *
 * Architecture réseau & Web sur Core 0 :
 * - **Mode dual AP+STA permanent** : le point d'accès `TrainBoard-Setup` (`192.168.4.1`) reste actif
 *   en permanence avec un serveur DNS wildcard (`DNSServer` sur port 53) afin de déclencher
 *   automatiquement le portail captif sur iOS, Android, Windows et Firefox même si le Wi-Fi domestique
 *   est absent ou mal configuré. En parallèle, l'interface STA se connecte au réseau enregistré en NVS
 *   et publie le service mDNS `http://trainboard.local`.
 * - **Découplage Web / API `search.ch`** : `handleWeb()` tourne indépendamment de `taskCore0Network`
 *   pour servir instantanément le HTML stocké en flash (`PORTAL_HTML` en PROGMEM) et l'API REST JSON
 *   sans jamais attendre la fin d'une requête HTTP `search.ch`.
 * - **Zéro fragmentation heap** : toutes les réponses JSON sont assemblées manuellement dans un tampon
 *   statique unique `g_jsonBuf[5632]` (Core 0 uniquement), évitant les allocations dynamiques `String`.
 * - **Synchronisation inter-cœurs** : les commandes utilisateur (`/api/mode`, `/api/settings`,
 *   `/api/mode_ctrl`, `/api/poll`) sont transmises à Core 1 ou à `taskCore0Network` via des variables
 *   `std::atomic`, et les lectures de `g_sharedData` se font sous `g_dataMutex`.
 */
#include "wifi_manager.h"
#include "shared_state.h"
#include "led_driver.h"
#include "display_driver.h"
#include "mode_explore.h"
#include "mode_live.h"
#include "mode_pax.h"
#include "mode_pmr.h"
#include "mode_manager.h"
#include "colors.h"
#include "stations.h"
#include "ntp_time.h"
#include "sys_log.h"
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
  // --- État de la machine d'états Wi-Fi et identifiants chargés depuis NVS ---
  WifiManager::State currentState = WifiManager::State::IDLE;

  char ssid[33] = ""; ///< SSID STA courant (max 32 octets IEEE 802.11 + '\0')
  char pass[65] = ""; ///< Clé WPA/WPA2 STA courante (max 64 octets + '\0')

  uint32_t connectStart        = 0;     ///< Horodatage millis() de la tentative STA en cours
  uint32_t lastReconnect       = 0;     ///< Horodatage de la dernière tentative de reconnexion
  uint32_t lastWebActivityMs   = 0;     ///< Horodatage de la dernière requête HTTP reçue sur le portail
  bool     mdnsStarted         = false; ///< Empêche de réinitialiser mDNS inutilement

  // Temporisations de la supervision Wi-Fi et de la fenêtre d'activité Web
  constexpr uint32_t CONNECT_TIMEOUT_MS   = 15000; ///< Timeout de connexion STA avant bascule AP seul
  constexpr uint32_t RECONNECT_PERIOD_MS  = 30000; ///< Intervalle minimal entre tentatives après coupure STA
  constexpr uint32_t PORTAL_RETRY_MS      = 60000; ///< Retentative discrète STA toutes les 60 s en mode AP
  constexpr uint32_t WEB_ACTIVE_WINDOW_MS = 2500;  ///< Durée pendant laquelle le Web est considéré actif
  constexpr uint8_t  MAX_SCAN_NETS        = 20;    ///< Nombre max de SSID uniques retournés par `/scan`

  WebServer* server = nullptr; ///< Serveur HTTP embarqué (port 80)
  DNSServer* dns    = nullptr; ///< Serveur DNS wildcard (port 53 -> 192.168.4.1 pour le portail captif)

  // Buffer JSON statique partagé entre les endpoints HTTP (Core 0 uniquement, zéro fragmentation)
  char g_jsonBuf[5632];

  /** @brief Entrée dédupliquée et triée d'un réseau Wi-Fi détecté par `WiFi.scanNetworks()`. */
  struct ScannedNet {
    char ssid[33];
    int32_t rssi;
    bool enc;
  };

  /** @brief Marque une activité HTTP récente (ralentit légèrement le polling `search.ch` et suspend les retries STA). */
  void markWebActivity() {
    lastWebActivityMs = millis();
  }

  /** @brief Concatène une chaîne brute dans un tampon fixe sans risque de débordement. */
  void appendRaw(char* dst, size_t dstSize, size_t& pos, const char* txt) {
    while (*txt && pos + 1 < dstSize) {
      dst[pos++] = *txt++;
    }
    dst[pos] = '\0';
  }

  /**
   * @brief Sérialise une chaîne C en littéral JSON entouré de guillemets avec échappement `"` et `\`.
   * Ignore les caractères de contrôle `< 0x20` pour garantir un JSON strictement valide.
   */
  void appendJsonStr(char* dst, size_t dstSize, size_t& pos, const char* src) {
    if (pos + 2 >= dstSize) return;
    dst[pos++] = '"';
    if (src) {
      for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
          if (pos + 3 >= dstSize) break;
          dst[pos++] = '\\';
          dst[pos++] = (char)c;
        } else if (c >= 0x20) {
          if (pos + 2 >= dstSize) break;
          dst[pos++] = (char)c;
        }
      }
    }
    if (pos + 1 < dstSize) dst[pos++] = '"';
    dst[pos] = '\0';
  }

  /** @brief Échappe les caractères spéciaux HTML (`&`, `<`, `>`, `"`, `'`) avant injection dans une page de confirmation. */
  String escapeHtml(const String& in) {
    String out;
    out.reserve(in.length() + 16);
    for (size_t i = 0; i < in.length(); i++) {
      char c = in[i];
      if      (c == '&')  out += "&amp;";
      else if (c == '<')  out += "&lt;";
      else if (c == '>')  out += "&gt;";
      else if (c == '"')  out += "&quot;";
      else if (c == '\'') out += "&#39;";
      else                out += c;
    }
    return out;
  }

  /** @brief Convertit l'énumération `WifiManager::State` en chaîne lisible pour `/api/state`. */
  const char* stateLabel(WifiManager::State st) {
    switch (st) {
      case WifiManager::State::CONNECTED:     return "CONNECTED";
      case WifiManager::State::CONNECTING:    return "CONNECTING";
      case WifiManager::State::PORTAL_ACTIVE: return "AP_ONLY";
      default:                                return "IDLE";
    }
  }

  /** @brief Envoie une réponse HTTP JSON avec en-têtes anti-cache stricts (`no-store`). */
  void sendJson(int code, const char* body) {
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    server->send(code, "application/json; charset=utf-8", body);
  }

  // =========================================================================
  // Interface Web embarquée (Flash PROGMEM, 100 % autonome hors-ligne)
  // =========================================================================
  const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>TrainBoard — RER Vaud</title>
<style>
  :root{--bg:#0d1017;--card:#161b26;--card2:#1d2433;--border:#2b3447;--text:#f1f5f9;--muted:#94a3b8;--red:#e60000;--red2:#ff2b2b;--green:#22c55e;--amber:#f59e0b;--cyan:#38bdf8}
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--text);min-height:100vh;padding:14px 12px 32px;display:flex;justify-content:center}
  .wrap{width:100%;max-width:460px}
  .hdr{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:12px}
  .hdr-l{display:flex;align-items:center;gap:11px;min-width:0}
  .logo{width:42px;height:42px;border-radius:12px;background:var(--red);display:flex;align-items:center;justify-content:center;flex-shrink:0;box-shadow:0 6px 18px rgba(230,0,0,.35)}
  .hdr h1{font-size:1.12rem;font-weight:700;line-height:1.15}
  .hdr p{font-size:.76rem;color:var(--muted);margin-top:2px}
  .pill{font-size:.72rem;font-weight:700;padding:5px 9px;border-radius:99px;border:1px solid var(--border);background:var(--card);color:var(--muted);white-space:nowrap}
  .pill.ok{background:rgba(34,197,94,.14);border-color:rgba(34,197,94,.4);color:#86efac}
  .pill.warn{background:rgba(245,158,11,.14);border-color:rgba(245,158,11,.4);color:#fde68a}
  .tabs{display:grid;grid-template-columns:1fr 1fr 1fr;gap:6px;background:var(--card);border:1px solid var(--border);border-radius:12px;padding:4px;margin-bottom:13px}
  .tab{background:none;border:none;color:var(--muted);font-size:.84rem;font-weight:600;padding:9px 6px;border-radius:9px;cursor:pointer;transition:background .15s,color .15s}
  .tab.active{background:var(--red);color:#fff;box-shadow:0 3px 12px rgba(230,0,0,.35)}
  .pane{display:none}.pane.active{display:block}
  .card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:14px;margin-bottom:12px;box-shadow:0 8px 24px rgba(0,0,0,.25)}
  .row-hdr{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:11px}
  .row-hdr h2{font-size:.93rem;font-weight:700}
  .btn{background:var(--card2);color:var(--text);border:1px solid var(--border);border-radius:9px;padding:8px 12px;font-size:.82rem;font-weight:600;cursor:pointer;display:inline-flex;align-items:center;justify-content:center;gap:6px;transition:background .15s,border-color .15s}
  .btn:hover{background:#252e42;border-color:#42506d}
  .btn:disabled{opacity:.6;cursor:wait}
  .btn-red{background:var(--red);border-color:var(--red);color:#fff}
  .btn-red:hover{background:var(--red2);border-color:var(--red2)}
  .btn-sm{padding:6px 10px;font-size:.77rem}
  .btn-full{width:100%;padding:12px;font-size:.92rem;border-radius:11px}
  .spin{animation:sp 1s linear infinite}
  @keyframes sp{to{transform:rotate(360deg)}}
  .info-box{background:var(--card2);border:1px solid var(--border);border-radius:10px;padding:10px 12px;font-size:.8rem;color:var(--muted);line-height:1.5}
  .info-box strong{color:var(--text)}
  .list{display:flex;flex-direction:column;gap:7px;max-height:240px;overflow-y:auto;padding-right:2px}
  .net{width:100%;text-align:left;background:var(--card2);border:1px solid transparent;border-radius:10px;padding:9px 11px;color:var(--text);cursor:pointer;display:flex;align-items:center;justify-content:space-between;gap:10px}
  .net:hover{background:#232b3d;border-color:#3b4761}
  .net.sel{border-color:var(--red2);background:rgba(230,0,0,.14)}
  .net-l{min-width:0;flex:1}
  .net-ssid{font-size:.91rem;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .net-meta{font-size:.73rem;color:var(--muted);margin-top:2px}
  .net-r{display:flex;align-items:center;gap:8px;flex-shrink:0}
  .bars{display:inline-flex;align-items:flex-end;gap:2px;height:14px}
  .bars i{display:block;width:3px;border-radius:1px;background:#334155}
  .bars.q4 i{background:var(--green)}.bars.q3 i:nth-child(-n+3){background:var(--green)}.bars.q2 i:nth-child(-n+2){background:var(--amber)}.bars.q1 i:nth-child(1){background:var(--red2)}
  .bars i:nth-child(1){height:4px}.bars i:nth-child(2){height:7px}.bars i:nth-child(3){height:10px}.bars i:nth-child(4){height:14px}
  .empty{text-align:center;color:var(--muted);font-size:.82rem;padding:18px 8px}
  .field{margin-bottom:12px}
  .field label{display:flex;justify-content:space-between;font-size:.8rem;color:var(--muted);margin-bottom:5px;font-weight:500}
  .field label b{color:var(--text)}
  .inp-wrap{position:relative}
  input[type=text],input[type=password],input[type=number],select{width:100%;background:var(--bg);color:var(--text);border:1px solid var(--border);border-radius:9px;padding:10px 11px;font-size:.9rem;outline:none}
  input:focus,select:focus{border-color:var(--red2)}
  input[type=range]{width:100%;accent-color:var(--red);cursor:pointer}
  .pw-inp{padding-right:44px}
  .pw-btn{position:absolute;right:6px;top:50%;transform:translateY(-50%);background:none;border:none;color:var(--muted);cursor:pointer;padding:6px;border-radius:7px;display:flex}
  .pw-btn:hover{color:var(--text)}
  .hint{font-size:.75rem;color:var(--muted);margin-top:5px;min-height:1em}
  .modes{display:grid;grid-template-columns:1fr 1fr;gap:8px}
  .mbtn{background:var(--card2);border:1px solid var(--border);color:var(--text);border-radius:10px;padding:12px 8px;font-size:.86rem;font-weight:700;cursor:pointer;text-align:center}
  .mbtn span{display:block;font-size:.71rem;font-weight:400;color:var(--muted);margin-top:2px}
  .mbtn.active{border-color:var(--red2);background:rgba(230,0,0,.18)}
  .mbtn.active span{color:#fecaca}
  .grid2{display:grid;grid-template-columns:1fr 1fr;gap:8px}
  .kpi{background:var(--card2);border:1px solid var(--border);border-radius:10px;padding:9px 10px}
  .kpi .k{font-size:.7rem;color:var(--muted);text-transform:uppercase;letter-spacing:.03em}
  .kpi .v{font-size:.95rem;font-weight:700;margin-top:3px}
  .kpi .v.ok{color:var(--green)}.kpi .v.err{color:#f87171}
  .urlbox{margin-top:9px;background:var(--bg);border:1px solid var(--border);border-radius:8px;padding:8px 10px;font-family:ui-monospace,Consolas,monospace;font-size:.72rem;color:#cbd5e1;word-break:break-all;line-height:1.4}
  .dep-list{display:flex;flex-direction:column;gap:6px;margin-top:10px;max-height:220px;overflow-y:auto}
  .dep{background:var(--card2);border-radius:8px;padding:8px 10px;display:flex;align-items:center;justify-content:space-between;gap:8px;font-size:.8rem}
  .badge{background:var(--red);color:#fff;font-weight:700;font-size:.72rem;padding:2px 7px;border-radius:6px;min-width:42px;text-align:center}
  .dep-mid{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
  .dep-r{font-family:ui-monospace,Consolas,monospace;font-size:.78rem;white-space:nowrap}
  .dly{color:#f87171;font-weight:700;margin-left:4px}
  .logbox{background:#07090e;border:1px solid var(--border);border-radius:10px;padding:9px;height:220px;overflow-y:auto;font-family:ui-monospace,Consolas,monospace;font-size:.72rem;line-height:1.45}
  .lg{white-space:pre-wrap;word-break:break-word;margin-bottom:2px}
  .lg-t{color:#64748b}.lg-API{color:var(--cyan)}.lg-OK{color:var(--green)}.lg-WARN{color:var(--amber)}.lg-ERR{color:#f87171}.lg-INFO{color:#cbd5e1}
  .btn-row{display:flex;gap:8px;flex-wrap:wrap}
  .btn-row>*{flex:1}
  .toast{position:fixed;bottom:16px;left:50%;transform:translateX(-50%);background:#1e293b;border:1px solid #475569;color:#fff;padding:9px 16px;border-radius:99px;font-size:.82rem;font-weight:600;box-shadow:0 8px 24px rgba(0,0,0,.45);opacity:0;pointer-events:none;transition:opacity .2s;z-index:99}
  .toast.show{opacity:1}
  .git-link{display:flex;align-items:center;justify-content:space-between;gap:10px;text-decoration:none;background:var(--card2);border:1px solid var(--border);border-radius:10px;padding:11px 13px;color:var(--text);font-size:.84rem;font-weight:600}
  .git-link:hover{border-color:var(--red2);background:#232b3d}
  .foot{text-align:center;font-size:.73rem;color:#64748b;margin-top:8px;line-height:1.5}
  .foot a{color:#94a3b8;text-decoration:underline}
  .line-grid{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-top:8px}
  .lbtn{background:var(--card2);border:1px solid var(--border);color:var(--text);border-radius:9px;padding:9px 4px;font-size:.8rem;font-weight:700;cursor:pointer;display:flex;align-items:center;justify-content:center;gap:5px}
  .lbtn:hover{border-color:#4b5b7a}
  .lbtn.active{border-color:#fff;background:rgba(255,255,255,.14);box-shadow:0 0 0 1px rgba(255,255,255,.25)}
  .dot{width:9px;height:9px;border-radius:50%;flex-shrink:0;border:1px solid rgba(255,255,255,.25)}
  .chips{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px}
  .chip{background:var(--card2);border:1px solid var(--border);color:var(--text);border-radius:99px;padding:6px 10px;font-size:.75rem;font-weight:600;cursor:pointer;display:inline-flex;align-items:center;gap:5px}
  .chip.active{border-color:var(--red2);background:rgba(230,0,0,.22);color:#fff}
  .tr-list{display:flex;flex-direction:column;gap:6px;margin-top:8px;max-height:240px;overflow-y:auto}
  .tr-btn{width:100%;text-align:left;background:var(--card2);border:1px solid transparent;border-radius:9px;padding:8px 10px;color:var(--text);cursor:pointer;display:flex;align-items:center;justify-content:space-between;gap:8px;font-size:.79rem}
  .tr-btn:hover{border-color:#3b4761}
  .tr-btn.active{border-color:#fff;background:rgba(255,255,255,.12)}
  .tr-sub{font-size:.7rem;color:var(--muted);margin-top:2px}
  .subttl{font-size:.77rem;font-weight:700;color:var(--muted);margin-top:12px;text-transform:uppercase;letter-spacing:.03em}
  .legend{display:flex;flex-wrap:wrap;gap:8px;font-size:.72rem;color:var(--muted);margin-bottom:8px}
  .legend span{display:inline-flex;align-items:center;gap:4px}
</style>
</head>
<body>
<div class="wrap">
  <div class="hdr">
    <div class="hdr-l">
      <div class="logo" aria-hidden="true">
        <svg width="23" height="23" viewBox="0 0 24 24" fill="none" stroke="#fff" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round">
          <rect x="4" y="3" width="16" height="14" rx="3"/><path d="M4 11h16"/><path d="M8 17l-2 4"/><path d="M16 17l2 4"/><circle cx="8.5" cy="14" r="1"/><circle cx="15.5" cy="14" r="1"/>
        </svg>
      </div>
      <div>
        <h1>TrainBoard — RER Vaud</h1>
        <p id="hdrSub">Connexion &amp; pilotage</p>
      </div>
    </div>
    <span id="wifiPill" class="pill">...</span>
  </div>

  <div class="tabs">
    <button type="button" class="tab active" onclick="openTab('wifi',this)">Wi-Fi</button>
    <button type="button" class="tab" onclick="openTab('cfg',this)">R&eacute;glages</button>
    <button type="button" class="tab" onclick="openTab('adv',this)">Avanc&eacute;</button>
  </div>

  <!-- ==================== ONGLET 1 : WI-FI ==================== -->
  <section id="tab-wifi" class="pane active">
    <div class="card">
      <div class="row-hdr"><h2>&Eacute;tat r&eacute;seau</h2><button type="button" class="btn btn-sm" onclick="loadState()">Actualiser</button></div>
      <div id="netInfo" class="info-box">Chargement...</div>
    </div>

    <div class="card">
      <div class="row-hdr">
        <h2>R&eacute;seaux Wi-Fi disponibles</h2>
        <button type="button" id="scanBtn" class="btn btn-sm" onclick="startScan(true)">
          <svg id="scanIco" width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.3" stroke-linecap="round" stroke-linejoin="round">
            <path d="M21 12a9 9 0 1 1-2.64-6.36"/><polyline points="21 3 21 9 15 9"/>
          </svg>
          <span id="scanTxt">Scanner</span>
        </button>
      </div>
      <div id="netList" class="list"><div class="empty">Appuyez sur Scanner ou patientez...</div></div>
    </div>

    <div class="card">
      <form id="wifiForm" method="POST" action="/save" onsubmit="onSubmitWifi()">
        <div class="field">
          <label for="ssid">Nom du r&eacute;seau (SSID)</label>
          <input id="ssid" name="s" type="text" maxlength="32" required autocomplete="off" autocapitalize="none" spellcheck="false" placeholder="Choisir ci-dessus ou saisir">
        </div>
        <div class="field">
          <label for="pass">Mot de passe</label>
          <div class="inp-wrap">
            <input id="pass" name="p" type="password" class="pw-inp" maxlength="64" autocomplete="current-password" placeholder="Mot de passe Wi-Fi">
            <button type="button" class="pw-btn" onclick="togglePw()" title="Afficher / Masquer">
              <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">
                <path d="M1 12s4-8 11-8 11 8 11 8-4 8-11 8-11-8-11-8z"/><circle cx="12" cy="12" r="3"/>
              </svg>
            </button>
          </div>
          <div id="pwHint" class="hint"></div>
        </div>
        <button id="subBtn" type="submit" class="btn btn-red btn-full">Enregistrer et connecter</button>
      </form>
    </div>
  </section>

  <!-- ==================== ONGLET 2 : REGLAGES ==================== -->
  <section id="tab-cfg" class="pane">
    <div class="card">
      <div class="row-hdr"><h2>Mode d'affichage</h2></div>
      <div class="modes">
        <button type="button" class="mbtn" data-m="0" onclick="setMode(0)">LIVE<span>Trafic temps r&eacute;el</span></button>
        <button type="button" class="mbtn" data-m="4" onclick="setMode(4)">MODE LIGNE<span>Lignes &amp; Carrousel</span></button>
        <button type="button" class="mbtn" data-m="2" onclick="setMode(2)">PAX<span>Affluence gares</span></button>
        <button type="button" class="mbtn" data-m="3" onclick="setMode(3)">PMR<span>Accessibilit&eacute; LHand</span></button>
      </div>
    </div>

    <div id="modeCtrlCard" class="card">
      <div class="row-hdr">
        <h2 id="mcTitle">Contr&ocirc;le du mode</h2>
        <button type="button" class="btn btn-sm" onclick="loadModeCtrl()">Actualiser</button>
      </div>
      <div id="mcBody"><div class="empty">Chargement...</div></div>
    </div>

    <div class="card">
      <div class="row-hdr"><h2>Luminosit&eacute;</h2></div>
      <div class="field">
        <label>Luminosit&eacute; LEDs <b id="vLedB">15%</b></label>
        <input id="rLedB" type="range" min="0" max="100" value="15" oninput="vLedB.textContent=this.value+'%'" onchange="postQuick({ledBright:this.value})">
      </div>
      <div class="field" style="margin-bottom:0">
        <label>Afficheur 14 segments <b id="vDispB">4 / 15</b></label>
        <input id="rDispB" type="range" min="0" max="15" value="4" oninput="vDispB.textContent=this.value+' / 15'" onchange="postQuick({dispBright:this.value})">
      </div>
    </div>

    <div id="liveSettingsCard" class="card">
      <div class="row-hdr"><h2>R&eacute;glages affichage trafic</h2></div>
      <div class="field">
        <label>Vitesse d&eacute;filement texte <b id="vScroll">220 ms</b></label>
        <input id="rScroll" type="range" min="80" max="500" step="10" value="220" oninput="vScroll.textContent=this.value+' ms'">
      </div>
      <div class="field">
        <label>Fen&ecirc;tre train &agrave; quai <b id="vWin">35 s</b></label>
        <input id="rWin" type="range" min="10" max="120" step="5" value="35" oninput="vWin.textContent=this.value+' s'">
      </div>
      <div class="field">
        <label>Carrousel Mode Ligne <b id="vCar">3 s</b></label>
        <input id="rCar" type="range" min="1" max="60" value="3" oninput="vCar.textContent=this.value+' s'" onchange="postQuick({carouselSec:this.value})">
      </div>
      <div class="field">
        <label for="sNoTrain">Gare sans train imminent</label>
        <select id="sNoTrain">
          <option value="1">Vert doux (veille)</option>
          <option value="0">&Eacute;teinte</option>
        </select>
      </div>
      <div class="btn-row">
        <button type="button" class="btn btn-red" onclick="saveBasicSettings()">Enregistrer (NVS)</button>
        <button type="button" class="btn" onclick="resetSettings()">D&eacute;fauts</button>
      </div>
    </div>

    <div class="card">
      <div class="btn-row">
        <button type="button" class="btn" onclick="rebootEsp()">Red&eacute;marrer la carte</button>
      </div>
    </div>
  </section>

  <!-- ==================== ONGLET 3 : MODE AVANCE ==================== -->
  <section id="tab-adv" class="pane">
    <div class="card">
      <div class="row-hdr"><h2>Diagnostic syst&egrave;me &amp; API CFF</h2><button type="button" class="btn btn-sm" onclick="refreshAdv()">Actualiser</button></div>
      <div class="grid2">
        <div class="kpi"><div class="k">Sant&eacute; API</div><div id="kApi" class="v">-</div></div>
        <div class="kpi"><div class="k">Requ&ecirc;tes OK / Err</div><div id="kPolls" class="v">-</div></div>
        <div class="kpi"><div class="k">Heure NTP</div><div id="kNtp" class="v">-</div></div>
        <div class="kpi"><div class="k">RAM libre</div><div id="kRam" class="v">-</div></div>
        <div class="kpi"><div class="k">Uptime</div><div id="kUp" class="v">-</div></div>
        <div class="kpi"><div class="k">Signal Wi-Fi</div><div id="kRssi" class="v">-</div></div>
      </div>
      <div id="lastApiBox" class="urlbox">Aucune requ&ecirc;te API effectu&eacute;e pour le moment.</div>
    </div>

    <div class="card">
      <div class="row-hdr"><h2>Requ&ecirc;tes API &amp; Gares en cache</h2></div>
      <div class="field">
        <label for="selSt">S&eacute;lectionner une gare CFF</label>
        <select id="selSt" onchange="loadStationDetail()"></select>
      </div>
      <div class="btn-row">
        <button type="button" class="btn btn-red btn-sm" onclick="forcePollSelected()">Forcer requ&ecirc;te API</button>
        <button type="button" class="btn btn-sm" onclick="forcePollAll()">Tout re-poller</button>
      </div>
      <div id="depList" class="dep-list"><div class="empty">S&eacute;lectionnez une gare...</div></div>
    </div>

    <div class="card">
      <div class="row-hdr">
        <h2>Logs syst&egrave;me en direct</h2>
        <div style="display:flex;gap:6px">
          <button type="button" id="logPauseBtn" class="btn btn-sm" onclick="toggleLogPause()">Pause</button>
          <button type="button" class="btn btn-sm" onclick="clearLogs()">Effacer</button>
        </div>
      </div>
      <div id="logBox" class="logbox"><div class="empty">Chargement des logs...</div></div>
    </div>

    <div class="card">
      <div class="row-hdr"><h2>Param&egrave;tres experts API &amp; Retards</h2></div>
      <div class="grid2">
        <div class="field"><label>Poll rapide (ms)</label><input id="eFast" type="number" min="10" max="5000"></div>
        <div class="field"><label>Poll normal (ms)</label><input id="eNorm" type="number" min="20" max="10000"></div>
        <div class="field"><label>Limite API (5..20)</label><input id="eLim" type="number" min="5" max="20"></div>
        <div class="field"><label>Lookahead gare (s)</label><input id="eLook" type="number" min="60" max="7200"></div>
        <div class="field"><label>&Eacute;chelle trajet (%)</label><input id="eScale" type="number" min="25" max="300"></div>
        <div class="field"><label>Clignotement base (ms)</label><input id="eBBase" type="number" min="150" max="2000"></div>
        <div class="field"><label>Pas retard (ms/min)</label><input id="eBStep" type="number" min="10" max="400"></div>
      </div>
      <button type="button" class="btn btn-red btn-full" onclick="saveExpertSettings()">Enregistrer param&egrave;tres experts</button>
    </div>

    <div class="card">
      <div class="row-hdr"><h2>Projet &amp; Code source</h2></div>
      <a class="git-link" href="https://github.com/blix111/RERVaud" target="_blank" rel="noopener">
        <span>GitHub : blix111/RERVaud</span>
        <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M18 13v6a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2h6"/><polyline points="15 3 21 3 21 9"/><line x1="10" y1="14" x2="21" y2="3"/></svg>
      </a>
      <div id="buildInfo" class="hint" style="margin-top:9px">ESP32-S3-WROOM-1-N4 &bull; EPSIC Lausanne</div>
    </div>
  </section>

  <div class="foot">
    AP permanent : <b>TrainBoard-Setup</b> (192.168.4.1) &bull; <a href="https://github.com/blix111/RERVaud" target="_blank" rel="noopener">GitHub</a>
  </div>
</div>
<div id="toast" class="toast"></div>

<script>
let activeTab = 'wifi';
let pollTimer = null, pollTries = 0, selectedSsid = '';
let advTimer = null, cfgTimer = null, logsPaused = false, stationsLoaded = false;

function toast(msg) {
  const t = document.getElementById('toast');
  t.textContent = msg;
  t.classList.add('show');
  setTimeout(() => t.classList.remove('show'), 2100);
}

function openTab(id, btn) {
  activeTab = id;
  document.querySelectorAll('.tab').forEach(b => b.classList.remove('active'));
  document.querySelectorAll('.pane').forEach(p => p.classList.remove('active'));
  btn.classList.add('active');
  document.getElementById('tab-' + id).classList.add('active');
  if (advTimer) { clearInterval(advTimer); advTimer = null; }
  if (cfgTimer) { clearInterval(cfgTimer); cfgTimer = null; }
  if (id === 'cfg') {
    loadState();
    loadModeCtrl();
    cfgTimer = setInterval(() => { loadModeCtrl(); }, 2500);
  }
  if (id === 'adv') {
    refreshAdv();
    if (!stationsLoaded) loadStations();
    advTimer = setInterval(() => { if (!logsPaused) loadLogs(); loadState(); }, 2500);
  }
}

function fmtUptime(s) {
  const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), sec = s % 60;
  return (h ? h + 'h ' : '') + String(m).padStart(2,'0') + 'm ' + String(sec).padStart(2,'0') + 's';
}

function loadState() {
  return fetch('/api/state', { cache: 'no-store' })
    .then(r => r.json())
    .then(d => {
      const pill = document.getElementById('wifiPill');
      if (d.connected) {
        pill.textContent = 'Wi-Fi OK';
        pill.className = 'pill ok';
        document.getElementById('hdrSub').textContent = d.ssid + ' \u2022 ' + d.staIp;
      } else {
        pill.textContent = 'AP seul';
        pill.className = 'pill warn';
        document.getElementById('hdrSub').textContent = 'TrainBoard-Setup \u2022 ' + d.apIp;
      }

      const ni = document.getElementById('netInfo');
      ni.innerHTML = d.connected
        ? 'Connect&eacute; &agrave; <strong>' + esc(d.ssid) + '</strong> (' + d.rssi + ' dBm)<br>IP locale : <strong>' + esc(d.staIp) + '</strong> &bull; <strong>trainboard.local</strong><br>Point d\'acc&egrave;s : <strong>TrainBoard-Setup</strong> (' + esc(d.apIp) + ')'
        : 'Non connect&eacute; au Wi-Fi' + (d.ssid ? ' (dernier : <strong>' + esc(d.ssid) + '</strong>)' : '') + '<br>Point d\'acc&egrave;s actif : <strong>TrainBoard-Setup</strong> (' + esc(d.apIp) + ')';

      document.querySelectorAll('.mbtn').forEach(b => {
        const m = parseInt(b.dataset.m, 10);
        const cur = (d.mode === 1) ? 0 : d.mode;
        b.classList.toggle('active', m === cur);
      });

      document.getElementById('rLedB').value = d.ledBright;
      document.getElementById('vLedB').textContent = d.ledBright + '%';
      document.getElementById('rDispB').value = d.dispBright;
      document.getElementById('vDispB').textContent = d.dispBright + ' / 15';
      document.getElementById('rCar').value = d.carouselSec;
      document.getElementById('vCar').textContent = d.carouselSec + ' s';

      if (d.settings) {
        const s = d.settings;
        document.getElementById('rScroll').value = s.scrollSpeedMs;
        document.getElementById('vScroll').textContent = s.scrollSpeedMs + ' ms';
        document.getElementById('rWin').value = s.stationWindowSec;
        document.getElementById('vWin').textContent = s.stationWindowSec + ' s';
        document.getElementById('sNoTrain').value = s.gareNoTrainMode;
        if (document.activeElement.tagName !== 'INPUT') {
          document.getElementById('eFast').value = s.pollFastMs;
          document.getElementById('eNorm').value = s.pollNormalMs;
          document.getElementById('eLim').value = s.apiLimit;
          document.getElementById('eLook').value = s.gareLookaheadSec;
          document.getElementById('eScale').value = s.travelScalePct;
          document.getElementById('eBBase').value = s.blinkBaseHalfMs;
          document.getElementById('eBStep').value = s.blinkStepPerMinMs;
        }
      }

      const kApi = document.getElementById('kApi');
      kApi.textContent = d.connected ? (d.apiHealthy ? 'OK' : 'En attente / Erreur') : 'Hors-ligne';
      kApi.className = 'v ' + (d.apiHealthy ? 'ok' : 'err');
      document.getElementById('kPolls').textContent = d.pollsOk + ' / ' + d.pollsFail;
      document.getElementById('kNtp').textContent = d.ntpSynced ? d.time : 'Non synchro';
      document.getElementById('kRam').textContent = Math.round(d.freeHeap / 1024) + ' Ko';
      document.getElementById('kUp').textContent = fmtUptime(d.uptimeSec);
      document.getElementById('kRssi').textContent = d.connected ? (d.rssi + ' dBm') : 'N/A';

      if (d.lastApi && d.lastApi.station) {
        const a = d.lastApi;
        document.getElementById('lastApiBox').innerHTML =
          '<b>Derni&egrave;re requ&ecirc;te :</b> ' + esc(a.station) + ' &rarr; HTTP ' + a.httpCode +
          ' (' + a.ms + ' ms, ' + a.count + ' trains, il y a ' + a.ageSec + ' s)<br>' + esc(a.url);
      }
      if (d.build) {
        document.getElementById('buildInfo').textContent = 'ESP32-S3-WROOM-1-N4 \u2022 Build : ' + d.build;
      }
      return d;
    }).catch(() => {});
}

function esc(s) {
  return String(s || '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}

// --- Wi-Fi Scanner ---
function setScanUI(on) {
  document.getElementById('scanBtn').disabled = on;
  document.getElementById('scanIco').classList.toggle('spin', on);
  document.getElementById('scanTxt').textContent = on ? 'Scan...' : 'Scanner';
}
function qInfo(rssi) {
  if (rssi >= -55) return { cls: 'q4', lbl: 'Excellent' };
  if (rssi >= -67) return { cls: 'q3', lbl: 'Bon' };
  if (rssi >= -78) return { cls: 'q2', lbl: 'Moyen' };
  return { cls: 'q1', lbl: 'Faible' };
}
function selectNet(ssid, enc, el) {
  selectedSsid = ssid;
  document.querySelectorAll('.net.sel').forEach(x => x.classList.remove('sel'));
  if (el) el.classList.add('sel');
  document.getElementById('ssid').value = ssid;
  const p = document.getElementById('pass'), h = document.getElementById('pwHint');
  if (enc) { h.textContent = ''; p.focus(); }
  else { p.value = ''; h.textContent = 'R\u00e9seau ouvert (aucun mot de passe requis)'; }
}
function renderNets(nets) {
  const box = document.getElementById('netList');
  box.innerHTML = '';
  if (!nets || !nets.length) {
    box.innerHTML = '<div class="empty">Aucun r&eacute;seau trouv&eacute;. Appuyez sur Scanner.</div>';
    return;
  }
  nets.forEach(n => {
    const q = qInfo(n.rssi);
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'net' + (n.ssid === selectedSsid ? ' sel' : '');
    b.onclick = () => selectNet(n.ssid, n.enc, b);
    const l = document.createElement('div');
    l.className = 'net-l';
    l.innerHTML = '<div class="net-ssid">' + esc(n.ssid) + '</div><div class="net-meta">' + q.lbl + ' (' + n.rssi + ' dBm) &bull; ' + (n.enc ? 'S&eacute;curis&eacute;' : 'Ouvert') + '</div>';
    const r = document.createElement('div');
    r.className = 'net-r';
    if (n.enc) r.innerHTML = '<svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="#94a3b8" stroke-width="2.2"><rect x="5" y="11" width="14" height="10" rx="2"/><path d="M8 11V7a4 4 0 0 1 8 0v4"/></svg>';
    r.innerHTML += '<span class="bars ' + q.cls + '"><i></i><i></i><i></i><i></i></span>';
    b.appendChild(l); b.appendChild(r); box.appendChild(b);
  });
}
function fetchScan(refresh) {
  fetch(refresh ? '/scan?refresh=1' : '/scan', { cache: 'no-store' })
    .then(r => r.json())
    .then(d => {
      if (d.scanning) {
        setScanUI(true);
        if (pollTries++ < 20) pollTimer = setTimeout(() => fetchScan(false), 650);
        else { setScanUI(false); document.getElementById('netList').innerHTML = '<div class="empty">Scan expir&eacute;. R&eacute;essayez.</div>'; }
      } else {
        setScanUI(false);
        renderNets(d.networks);
      }
    }).catch(() => { setScanUI(false); });
}
function startScan(refresh) {
  if (pollTimer) clearTimeout(pollTimer);
  pollTries = 0; setScanUI(true);
  if (refresh) document.getElementById('netList').innerHTML = '<div class="empty">Scan des r&eacute;seaux en cours...</div>';
  fetchScan(refresh);
}
function togglePw() { const i = document.getElementById('pass'); i.type = (i.type === 'password') ? 'text' : 'password'; }
function onSubmitWifi() { const b = document.getElementById('subBtn'); b.disabled = true; b.textContent = 'Enregistrement...'; }

// --- Settings & Modes ---
function postForm(url, obj) {
  const p = new URLSearchParams();
  Object.keys(obj).forEach(k => p.append(k, obj[k]));
  return fetch(url, { method: 'POST', body: p }).then(r => r.json());
}
function setMode(m) {
  postForm('/api/mode', { m }).then(() => {
    toast('Mode appliqu\u00e9');
    setTimeout(() => { loadState(); loadModeCtrl(); }, 150);
  });
}
function sendModeCtrl(obj, msg) {
  postForm('/api/mode_ctrl', obj).then(() => {
    if (msg) toast(msg);
    setTimeout(() => { loadModeCtrl(); loadState(); }, 120);
  });
}
function loadModeCtrl() {
  fetch('/api/mode_ctrl', { cache: 'no-store' })
    .then(r => r.json())
    .then(d => renderModeCtrl(d))
    .catch(() => {});
}
function renderModeCtrl(d) {
  const ttl = document.getElementById('mcTitle');
  const box = document.getElementById('mcBody');
  // Ne pas reconstruire le DOM pendant que l'utilisateur glisse un curseur dans #mcBody
  const ae = document.activeElement;
  if (ae && box.contains(ae) && ae.tagName === 'INPUT' && ae.type === 'range') return;
  const prevList = box.querySelector('.tr-list');
  const prevScroll = prevList ? prevList.scrollTop : 0;
  const m = (d.mode === 1) ? 0 : d.mode;
  document.querySelectorAll('.mbtn').forEach(b => b.classList.toggle('active', parseInt(b.dataset.m,10) === m));

  if (m === 4) { // MODE LIGNE
    ttl.textContent = 'Mode Ligne \u2014 Choix, R\u00e9seau 30s, Carrousel & Serpentin';
    let h = '<div class="btn-row" style="margin-bottom:8px">' +
            '<button type="button" class="btn btn-sm ' + (d.isAllLines ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'explore_all\'},\'Vue r\\u00e9seau TOUS (30s)\')">' +
            (d.isAllLines ? 'R\u00e9seau TOUS (30s) actif' : 'R\u00e9seau TOUS (30s)') + '</button>' +
            '<button type="button" class="btn btn-sm ' + (d.isCarousel ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'explore_carousel\'},\'Carrousel activ\\u00e9\')">' +
            (d.isCarousel ? 'Carrousel AUTO (' + d.carouselSec + 's) \u2022 ' + esc(d.activeName) : 'Carrousel AUTO (' + d.carouselSec + 's)') + '</button></div>';
    h += '<div class="field" style="margin-top:6px;margin-bottom:4px"><label>Intervalle Carrousel <b id="vMcCar">' + d.carouselSec + ' s</b></label>' +
         '<input type="range" min="1" max="60" value="' + d.carouselSec + '" oninput="document.getElementById(\'vMcCar\').textContent=this.value+\' s\';document.getElementById(\'vCar\').textContent=this.value+\' s\';document.getElementById(\'rCar\').value=this.value" onchange="postQuick({carouselSec:this.value})"></div>';
    const spOn = !!d.serpentin;
    const spLp = !!d.serpentinLoop;
    const spMs = d.serpentinMs || 45;
    h += '<div class="subttl">Effet Serpentin (tra&icirc;n&eacute;e LED par LED)</div>';
    h += '<div class="btn-row" style="margin-bottom:8px">' +
         '<button type="button" class="btn btn-sm ' + (spOn ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'explore_serpentin\',enabled:' + (spOn ? 0 : 1) + '},' + (spOn ? '\'Serpentin d\\u00e9sactiv\\u00e9\'' : '\'Serpentin activ\\u00e9\'') + ')">' +
         (spOn ? 'Serpentin : ON' : 'Serpentin : OFF') + '</button>' +
         '<button type="button" class="btn btn-sm ' + (spOn && spLp ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'explore_serpentin\',enabled:1,loop:' + (spLp ? 0 : 1) + '},' + (spLp ? '\'Boucle d\\u00e9sactiv\\u00e9e\'' : '\'Serpentin en boucle\'') + ')">' +
         (spLp ? 'Boucle : ON' : 'Boucle : OFF') + '</button>' +
         '<button type="button" class="btn btn-sm" onclick="sendModeCtrl({action:\'explore_serpentin\',enabled:1,replay:1},\'Serpentin relanc\\u00e9\')">Rejouer</button></div>';
    h += '<div class="field" style="margin-bottom:4px"><label>Vitesse Serpentin (rapide &harr; lent) <b id="vSerp">' + spMs + ' ms/LED</b></label>' +
         '<input type="range" min="15" max="300" step="5" value="' + spMs + '" oninput="document.getElementById(\'vSerp\').textContent=this.value+\' ms/LED\'" onchange="sendModeCtrl({action:\'explore_serpentin\',enabled:1,ms:this.value},\'Vitesse \'+this.value+\' ms/LED\')"></div>';
    h += '<div class="subttl">Choisir une ligne</div><div class="line-grid">';
    (d.lines || []).forEach(l => {
      const act = (!d.isCarousel && !d.isAllLines && d.activeLigne === l.idx);
      h += '<button type="button" class="lbtn' + (act ? ' active' : '') + '" onclick="sendModeCtrl({action:\'explore_ligne\',idx:' + l.idx + '},\'Ligne ' + esc(l.name) + '\')">' +
           '<span class="dot" style="background:' + l.col + '"></span>' + esc(l.name) + '</button>';
    });
    h += '</div>';
    if (!d.isCarousel && !d.isAllLines && d.gares && d.gares.length) {
      h += '<div class="subttl">Mettre en &eacute;vidence une gare (' + esc(d.activeName) + ')</div><div class="chips">';
      h += '<button type="button" class="chip' + (d.selectedGare < 0 ? ' active' : '') + '" onclick="sendModeCtrl({action:\'explore_gare\',idx:-1},\'Toute la ligne\')">Toute la ligne</button>';
      d.gares.forEach(g => {
        h += '<button type="button" class="chip' + (d.selectedGare === g.idx ? ' active' : '') + '" onclick="sendModeCtrl({action:\'explore_gare\',idx:' + g.idx + '},\'Gare ' + esc(g.code) + '\')">' + esc(g.name) + '</button>';
      });
      h += '</div>';
    }
    box.innerHTML = h;

  } else if (m === 0) { // LIVE
    ttl.textContent = 'Mode LIVE \u2014 Trains & Filtres';
    let h = '<div class="legend"><span><i class="dot" style="background:#22c55e"></i>0\u20132m</span>' +
            '<span><i class="dot" style="background:#fb923c"></i>3\u20135m</span>' +
            '<span><i class="dot" style="background:#ef4444"></i>&gt;5m / Suppr.</span>' +
            '<span><i class="dot" style="background:#3b82f6"></i>Sans RT</span></div>';
    h += '<div class="btn-row" style="margin-bottom:8px">' +
            '<button type="button" class="btn btn-sm ' + (d.selectedTrain < 0 ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'live_train\',idx:-1},\'Vue globale + heure\')">Vue globale (Heure)</button>' +
            '<button type="button" class="btn btn-sm" onclick="sendModeCtrl({action:\'live_sync\'},\'SYNC API lanc\\u00e9e\')">SYNC API</button></div>';
    h += '<div class="subttl">Filtre LIVE (synchro Nav2+encodeur)</div><div class="chips">';
    const fams = [[0,'TOUS'],[1,'ALLR (R)'],[2,'ALRE (RE33)'],[3,'ALLS (S)']];
    fams.forEach(f => {
      h += '<button type="button" class="chip' + (d.filterIdx === f[0] ? ' active' : '') + '" onclick="sendModeCtrl({action:\'live_filter\',idx:' + f[0] + '},\'Filtre ' + f[1] + '\')">' + f[1] + '</button>';
    });
    (d.lines || []).forEach(l => {
      const fi = l.idx + 4;
      const act = (d.filterIdx === fi);
      h += '<button type="button" class="chip' + (act ? ' active' : '') + '" onclick="sendModeCtrl({action:\'live_filter\',idx:' + (act ? 0 : fi) + '},' + (act ? '\'Filtre TOUS\'' : '\'Filtre ' + esc(l.name) + '\'') + ')">' +
           '<span class="dot" style="background:' + l.col + '"></span>' + esc(l.name) + '</button>';
    });
    h += '</div>';
    const trs = d.trains || [];
    h += '<div class="subttl">Trains en circulation (' + trs.length + ') \u2014 cliquer pour rep&eacute;rer</div>';
    if (!trs.length) {
      h += '<div class="empty">Aucun train actif d&eacute;tect&eacute; sur ce filtre pour le moment.</div>';
    } else {
      h += '<div class="tr-list">';
      trs.forEach(t => {
        const noRt = (t.hasRt === false);
        const dc = t.cancelled ? '#ef4444' : (noRt ? '#3b82f6' : (t.delay > 5 ? '#ef4444' : (t.delay >= 3 ? '#fb923c' : '#22c55e')));
        const dl = t.cancelled ? 'SUPPR' : (noRt ? 'Sans RT' : (t.delay > 0 ? ('+' + t.delay + 'm') : '\u00c0 l\'heure'));
        h += '<button type="button" class="tr-btn' + (d.selectedTrain === t.idx ? ' active' : '') + '" onclick="sendModeCtrl({action:\'live_train\',idx:' + t.idx + '},\'Train ' + esc(t.code) + ' rep\\u00e9r\\u00e9\')">' +
             '<div style="display:flex;align-items:center;gap:8px;min-width:0;flex:1">' +
             '<span class="badge" style="background:' + t.col + ';color:' + (t.col === '#ffffff' || t.col === '#ffcc00' ? '#0f172a' : '#fff') + '">' + esc(t.code) + '</span>' +
             '<div style="min-width:0"><div style="font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis">' + esc(t.dest || t.to) + '</div>' +
             '<div class="tr-sub">' + esc(t.from) + ' &rarr; ' + esc(t.to) + '</div></div></div>' +
             '<span style="font-weight:700;font-size:.75rem;color:' + dc + ';white-space:nowrap">' + dl + '</span></button>';
      });
      h += '</div>';
    }
    box.innerHTML = h;
    const newList = box.querySelector('.tr-list');
    if (newList && prevScroll > 0) newList.scrollTop = prevScroll;

  } else if (m === 2) { // PAX
    ttl.textContent = 'Mode PAX \u2014 Affluence des gares';
    let h = '<button type="button" class="btn btn-full btn-sm ' + (d.selectedGare < 0 ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'pax_gare\',idx:-1},\'Vue globale PAX\')">Vue globale (toutes les gares)</button>';
    h += '<div class="subttl">Rep&eacute;rer une gare (clignote en blanc)</div><div class="chips">';
    (d.gares || []).forEach(g => {
      h += '<button type="button" class="chip' + (d.selectedGare === g.idx ? ' active' : '') + '" onclick="sendModeCtrl({action:\'pax_gare\',idx:' + g.idx + '},\'Gare ' + esc(g.name) + '\')">' +
           esc(g.name) + ' <span style="color:#94a3b8">' + g.pct + '%</span></button>';
    });
    h += '</div>';
    box.innerHTML = h;

  } else if (m === 3) { // PMR
    ttl.textContent = 'Mode PMR \u2014 Accessibilit&eacute; LHand';
    let h = '<div class="legend"><span><i class="dot" style="background:#00e600"></i>Conforme</span>' +
            '<span><i class="dot" style="background:#ff6600"></i>Partielle</span>' +
            '<span><i class="dot" style="background:#e60000"></i>Non conforme</span>' +
            '<span><i class="dot" style="background:#0066ff"></i>Inconnu</span></div>';
    h += '<button type="button" class="btn btn-full btn-sm ' + (d.selectedGare < 0 ? 'btn-red' : '') + '" onclick="sendModeCtrl({action:\'pmr_gare\',idx:-1},\'Vue globale PMR\')">Vue globale (toutes les gares)</button>';
    h += '<div class="subttl">Rep&eacute;rer une gare (clignote en blanc)</div><div class="chips">';
    (d.gares || []).forEach(g => {
      h += '<button type="button" class="chip' + (d.selectedGare === g.idx ? ' active' : '') + '" onclick="sendModeCtrl({action:\'pmr_gare\',idx:' + g.idx + '},\'Gare ' + esc(g.code) + '\')">' +
           '<span class="dot" style="background:' + g.col + '"></span>' + esc(g.name) + '</button>';
    });
    h += '</div>';
    box.innerHTML = h;

  } else {
    ttl.textContent = 'Contr\u00f4le du mode';
    box.innerHTML = '<div class="empty">S&eacute;lectionnez un mode ci-dessus.</div>';
  }
}
function postQuick(obj) {
  postForm('/api/settings', obj).then(() => toast('Appliqu\u00e9'));
}
function saveBasicSettings() {
  postForm('/api/settings', {
    scrollSpeedMs: document.getElementById('rScroll').value,
    stationWindowSec: document.getElementById('rWin').value,
    gareNoTrainMode: document.getElementById('sNoTrain').value,
    carouselSec: document.getElementById('rCar').value,
    save: 1
  }).then(() => toast('R\u00e9glages enregistr\u00e9s en NVS'));
}
function saveExpertSettings() {
  postForm('/api/settings', {
    pollFastMs: document.getElementById('eFast').value,
    pollNormalMs: document.getElementById('eNorm').value,
    apiLimit: document.getElementById('eLim').value,
    gareLookaheadSec: document.getElementById('eLook').value,
    travelScalePct: document.getElementById('eScale').value,
    blinkBaseHalfMs: document.getElementById('eBBase').value,
    blinkStepPerMinMs: document.getElementById('eBStep').value,
    save: 1
  }).then(() => toast('Param\u00e8tres experts enregistr\u00e9s'));
}
function resetSettings() {
  if (!confirm('R\u00e9initialiser les r\u00e9glages par d\u00e9faut ?')) return;
  postForm('/api/settings', { reset: 1 }).then(() => { toast('Valeurs par d\u00e9faut restaur\u00e9es'); loadState(); });
}
function rebootEsp() {
  if (!confirm('Red\u00e9marrer le TrainBoard ?')) return;
  fetch('/api/reboot', { method: 'POST' }).catch(() => {});
  toast('Red\u00e9marrage en cours...');
}

// --- Mode Avance : Logs & Stations API ---
function loadStations() {
  fetch('/api/stations', { cache: 'no-store' })
    .then(r => r.json())
    .then(list => {
      const sel = document.getElementById('selSt');
      const prev = sel.value;
      sel.innerHTML = '';
      list.forEach(st => {
        const o = document.createElement('option');
        o.value = st.idx;
        o.textContent = st.name + ' (' + st.code + ') — ' + (st.polled ? (st.count + ' trains') : 'non poll\u00e9e');
        sel.appendChild(o);
      });
      if (prev) sel.value = prev;
      stationsLoaded = true;
      loadStationDetail();
    }).catch(() => {});
}
function loadStationDetail() {
  const idx = document.getElementById('selSt').value;
  if (idx === '') return;
  fetch('/api/station?idx=' + idx, { cache: 'no-store' })
    .then(r => r.json())
    .then(d => {
      const box = document.getElementById('depList');
      if (!d.departures || !d.departures.length) {
        box.innerHTML = '<div class="empty">' + (d.polled ? 'Aucun train RER Vaud en cache pour cette gare.' : 'Gare pas encore interrog&eacute;e.') + '</div>';
        return;
      }
      box.innerHTML = d.departures.map(x =>
        '<div class="dep"><span class="badge">' + esc(x.line) + '</span>' +
        '<div class="dep-mid">' + esc(x.dest) + '</div>' +
        '<div class="dep-r">' + esc(x.dep) + (x.delay > 0 ? '<span class="dly">+' + x.delay + 'm</span>' : '') + '</div></div>'
      ).join('');
    }).catch(() => {});
}
function forcePollSelected() {
  const idx = document.getElementById('selSt').value;
  if (idx === '') return;
  postForm('/api/poll', { idx }).then(() => {
    toast('Requ\u00eate API lanc\u00e9e...');
    setTimeout(() => { loadStations(); loadStationDetail(); loadLogs(); loadState(); }, 900);
  });
}
function forcePollAll() {
  postForm('/api/poll', { all: 1 }).then(() => {
    toast('Re-poll complet lanc\u00e9');
    setTimeout(() => { loadLogs(); loadState(); }, 900);
  });
}
function loadLogs() {
  fetch('/api/logs', { cache: 'no-store' })
    .then(r => r.json())
    .then(d => {
      const box = document.getElementById('logBox');
      const atBottom = (box.scrollHeight - box.scrollTop - box.clientHeight) < 30;
      if (!d.logs || !d.logs.length) {
        box.innerHTML = '<div class="empty">Aucun log.</div>';
        return;
      }
      box.innerHTML = d.logs.map(l => {
        const s = (l.ms / 1000).toFixed(1);
        return '<div class="lg"><span class="lg-t">[' + s + 's]</span> <span class="lg-' + l.lvl + '">[' + l.lvl + '] ' + esc(l.msg) + '</span></div>';
      }).join('');
      if (atBottom) box.scrollTop = box.scrollHeight;
    }).catch(() => {});
}
function toggleLogPause() {
  logsPaused = !logsPaused;
  document.getElementById('logPauseBtn').textContent = logsPaused ? 'Reprendre' : 'Pause';
}
function clearLogs() {
  fetch('/api/logs/clear', { method: 'POST' }).then(() => loadLogs());
}
function refreshAdv() {
  loadState();
  loadLogs();
  loadStations();
}

window.addEventListener('DOMContentLoaded', () => {
  loadState().then(d => {
    if (d && !d.connected) startScan(false);
    else fetchScan(false);
  });
});
</script>
</body>
</html>)rawliteral";

  // =========================================================================
  // Handlers HTTP — Portail Web & API REST JSON (Core 0)
  // =========================================================================

  /** @brief `GET /` — Sert la page unique autonome stockée en flash PROGMEM (`PORTAL_HTML`). */
  void sendPortalPage() {
    markWebActivity();
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    server->send_P(200, "text/html; charset=utf-8", PORTAL_HTML);
  }

  /**
   * @brief `GET /scan` — Lance (si `?refresh=1`) ou renvoie les résultats d'un scan Wi-Fi asynchrone.
   *
   * Déduplique les SSID identiques (réseaux mesh/répéteurs) en gardant le meilleur RSSI,
   * puis trie la liste par puissance de signal décroissante avant sérialisation JSON.
   */
  void handleScan() {
    markWebActivity();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';

    bool forceRefresh = server->hasArg("refresh");
    int n = WiFi.scanComplete();

    if (forceRefresh && n != WIFI_SCAN_RUNNING) {
      // Si STA est bloqué en tentative de connexion, on la met en pause pour laisser le scan réussir
      if (currentState == WifiManager::State::CONNECTING) {
        WiFi.disconnect(false);
      }
      WiFi.scanDelete();
      WiFi.scanNetworks(true, false); // Scan asynchrone non bloquant
      n = WIFI_SCAN_RUNNING;
      SysLog::logf(SysLog::Level::INFO, "Scan Wi-Fi lance depuis le Web");
    } else if (n == WIFI_SCAN_FAILED && currentState == WifiManager::State::PORTAL_ACTIVE) {
      WiFi.scanNetworks(true, false);
      n = WIFI_SCAN_RUNNING;
    }

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"scanning\":");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, (n == WIFI_SCAN_RUNNING) ? "true" : "false");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"savedSsid\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, ssid);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"networks\":[");

    if (n > 0) {
      ScannedNet nets[MAX_SCAN_NETS];
      uint8_t count = 0;

      // Déduplication par SSID en conservant le point d'accès ayant le RSSI le plus élevé
      for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;

        int32_t rssi = WiFi.RSSI(i);
        bool enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);

        int existing = -1;
        for (uint8_t k = 0; k < count; k++) {
          if (strcmp(nets[k].ssid, s.c_str()) == 0) { existing = (int)k; break; }
        }
        if (existing >= 0) {
          if (rssi > nets[existing].rssi) { nets[existing].rssi = rssi; nets[existing].enc = enc; }
        } else if (count < MAX_SCAN_NETS) {
          strlcpy(nets[count].ssid, s.c_str(), sizeof(nets[count].ssid));
          nets[count].rssi = rssi;
          nets[count].enc = enc;
          count++;
        }
      }

      // Tri par puissance de signal décroissante (RSSI le plus proche de 0 en tête)
      for (uint8_t i = 0; i < count; i++) {
        for (uint8_t j = i + 1; j < count; j++) {
          if (nets[j].rssi > nets[i].rssi) {
            ScannedNet tmp = nets[i]; nets[i] = nets[j]; nets[j] = tmp;
          }
        }
      }

      for (uint8_t i = 0; i < count; i++) {
        if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"ssid\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, nets[i].ssid);
        char tail[48];
        snprintf(tail, sizeof(tail), ",\"rssi\":%ld,\"enc\":%s}",
                 (long)nets[i].rssi, nets[i].enc ? "true" : "false");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tail);
      }
    }

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /save` — Enregistre les nouveaux identifiants Wi-Fi (`s`, `p`) en NVS puis redémarre l'ESP32.
   */
  void handleSave() {
    markWebActivity();
    String s = server->arg("s");
    String p = server->arg("p");
    if (s.length() == 0) {
      server->send(400, "text/html; charset=utf-8",
                   "<!DOCTYPE html><html lang='fr'><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
                   "<body style='font-family:sans-serif;background:#0d1017;color:#f1f5f9;text-align:center;padding:40px 16px'>"
                   "<h3>SSID vide</h3><p><a href='/' style='color:#ff2b2b'>Retour</a></p></body></html>");
      return;
    }

    SysLog::logf(SysLog::Level::OK, "Nouveau Wi-Fi enregistre: %s", s.c_str());
    WifiManager::saveCredentials(s.c_str(), p.c_str());

    String resp =
      "<!DOCTYPE html><html lang='fr'><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>TrainBoard — Enregistr&eacute;</title></head>"
      "<body style='font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0d1017;color:#f1f5f9;display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:18px'>"
      "<div style='background:#161b26;border:1px solid #2b3447;border-radius:14px;padding:24px;max-width:380px;width:100%;text-align:center'>"
      "<div style='width:48px;height:48px;margin:0 auto 14px;border-radius:50%;background:rgba(34,197,94,.16);color:#22c55e;display:flex;align-items:center;justify-content:center;font-size:26px'>&#10003;</div>"
      "<h2 style='margin:0 0 8px;font-size:1.15rem'>Wi-Fi enregistr&eacute;</h2>"
      "<p style='margin:0 0 10px;color:#94a3b8;font-size:.9rem'>R&eacute;seau : <strong style='color:#f1f5f9'>" + escapeHtml(s) + "</strong></p>"
      "<p style='margin:0;color:#94a3b8;font-size:.85rem'>Le TrainBoard red&eacute;marre et va se connecter...</p>"
      "</div></body></html>";

    server->send(200, "text/html; charset=utf-8", resp);
    delay(1200); // Laisse le temps au client HTTP de recevoir la page de confirmation avant le reboot
    ESP.restart();
  }

  /**
   * @brief `GET /api/state` — Retourne la télémétrie globale du TrainBoard en JSON.
   *
   * Agrège l'état Wi-Fi (STA/AP/RSSI), la synchronisation NTP, l'uptime, la mémoire heap libre,
   * le mode actif, les luminosités LED/14-segments, les compteurs de santé API `search.ch`,
   * les détails du dernier appel API (`SysLog::getLastApiCall`) et tous les réglages `g_settings`.
   */
  void handleApiState() {
    markWebActivity();
    bool conn = (WiFi.status() == WL_CONNECTED);
    String staIp = conn ? WiFi.localIP().toString() : String("");
    String apIp  = WiFi.softAPIP().toString();
    int32_t rssi = conn ? WiFi.RSSI() : 0;

    bool ntpOk = NtpTime::isSynced();
    char hm[6] = "--:--";
    if (ntpOk) NtpTime::formatHM(hm);

    bool apiOk = false;
    uint32_t pOk = 0, pFail = 0;
    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      apiOk = g_sharedData.apiHealthy;
      pOk   = g_sharedData.totalPollsOk;
      pFail = g_sharedData.totalPollsFail;
      xSemaphoreGive(g_dataMutex);
    }

    SysLog::LastApiInfo la;
    SysLog::getLastApiCall(la);
    uint32_t nowMs = millis();
    uint32_t laAgeSec = la.uptimeMs ? ((nowMs - la.uptimeMs) / 1000) : 0;

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    char tmp[384];

    snprintf(tmp, sizeof(tmp),
             "{\"connected\":%s,\"state\":\"%s\",\"rssi\":%ld,\"ntpSynced\":%s,\"time\":\"%s\","
             "\"uptimeSec\":%lu,\"freeHeap\":%lu,\"mode\":%u,\"ledBright\":%u,\"dispBright\":%u,\"carouselSec\":%u,"
             "\"apiHealthy\":%s,\"pollsOk\":%lu,\"pollsFail\":%lu,\"ssid\":",
             conn ? "true" : "false", stateLabel(currentState), (long)rssi,
             ntpOk ? "true" : "false", hm,
             (unsigned long)(nowMs / 1000), (unsigned long)ESP.getFreeHeap(),
             (unsigned)g_currentMode.load(),
             (unsigned)LedDriver::getBrightnessPercent(),
             (unsigned)DisplayDriver::getBrightness(),
             (unsigned)ModeExplore::getCarouselIntervalSec(),
             apiOk ? "true" : "false", (unsigned long)pOk, (unsigned long)pFail);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, ssid);

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"staIp\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, staIp.c_str());
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"apIp\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, apIp.c_str());
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"build\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, __DATE__ " " __TIME__);

    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"lastApi\":{\"station\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, la.station);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"url\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, la.url);
    snprintf(tmp, sizeof(tmp),
             ",\"httpCode\":%d,\"ms\":%u,\"count\":%u,\"ok\":%s,\"ageSec\":%lu},\"settings\":{"
             "\"pollFastMs\":%u,\"pollNormalMs\":%u,\"apiLimit\":%u,\"stationWindowSec\":%u,"
             "\"gareLookaheadSec\":%u,\"gareNoTrainMode\":%u,\"blinkBaseHalfMs\":%u,"
             "\"blinkStepPerMinMs\":%u,\"scrollSpeedMs\":%u,\"travelScalePct\":%u}}",
             (int)la.httpCode, (unsigned)la.durationMs, (unsigned)la.count,
             la.ok ? "true" : "false", (unsigned long)laAgeSec,
             (unsigned)g_settings.pollFastMs, (unsigned)g_settings.pollNormalMs,
             (unsigned)g_settings.apiLimit, (unsigned)g_settings.stationWindowSec,
             (unsigned)g_settings.gareLookaheadSec, (unsigned)g_settings.gareNoTrainMode,
             (unsigned)g_settings.blinkBaseHalfMs, (unsigned)g_settings.blinkStepPerMinMs,
             (unsigned)g_settings.scrollSpeedMs, (unsigned)g_settings.travelScalePct);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);

    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/mode` — Poste une demande atomique de changement de mode (`m=0..Mode::EXPLORE`) vers Core 1.
   */
  void handleApiMode() {
    markWebActivity();
    if (!server->hasArg("m")) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    int m = server->arg("m").toInt();
    if (m < 0 || m > (int)Mode::EXPLORE) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    g_requestedMode.store((int8_t)m);
    sendJson(200, "{\"ok\":true}");
  }

  /**
   * @brief `POST /api/settings` — Met à jour les réglages visuels et avancés (avec bornage sécurisé)
   *        et sauvegarde optionnellement en NVS (`save=1`) ou réinitialise par défaut (`reset=1`).
   */
  void handleApiSettings() {
    markWebActivity();
    if (server->hasArg("reset")) {
      SharedState::resetSettings();
      ModeExplore::setCarouselIntervalSec(3, true);
      SysLog::logf(SysLog::Level::WARN, "Reglages reinitialises par defaut (Web)");
      sendJson(200, "{\"ok\":true}");
      return;
    }

    // Les luminosités LED et 14 segments sont transmises par atomiques pour être appliquées sur Core 1
    if (server->hasArg("ledBright")) {
      int v = constrain(server->arg("ledBright").toInt(), 0, 100);
      g_pendingLedBright.store((int16_t)v);
    }
    if (server->hasArg("dispBright")) {
      int v = constrain(server->arg("dispBright").toInt(), 0, 15);
      g_pendingDispBright.store((int8_t)v);
    }
    if (server->hasArg("carouselSec")) {
      int v = constrain(server->arg("carouselSec").toInt(), 1, 60);
      ModeExplore::setCarouselIntervalSec((uint8_t)v, true);
    }
    if (server->hasArg("pollFastMs"))
      g_settings.pollFastMs = (uint16_t)constrain(server->arg("pollFastMs").toInt(), 10, 5000);
    if (server->hasArg("pollNormalMs"))
      g_settings.pollNormalMs = (uint16_t)constrain(server->arg("pollNormalMs").toInt(), 20, 10000);
    if (server->hasArg("apiLimit"))
      g_settings.apiLimit = (uint8_t)constrain(server->arg("apiLimit").toInt(), 5, 20);
    if (server->hasArg("stationWindowSec"))
      g_settings.stationWindowSec = (uint16_t)constrain(server->arg("stationWindowSec").toInt(), 10, 300);
    if (server->hasArg("gareLookaheadSec"))
      g_settings.gareLookaheadSec = (uint16_t)constrain(server->arg("gareLookaheadSec").toInt(), 60, 7200);
    if (server->hasArg("gareNoTrainMode"))
      g_settings.gareNoTrainMode = (uint8_t)constrain(server->arg("gareNoTrainMode").toInt(), 0, 1);
    if (server->hasArg("blinkBaseHalfMs"))
      g_settings.blinkBaseHalfMs = (uint16_t)constrain(server->arg("blinkBaseHalfMs").toInt(), 150, 2000);
    if (server->hasArg("blinkStepPerMinMs"))
      g_settings.blinkStepPerMinMs = (uint16_t)constrain(server->arg("blinkStepPerMinMs").toInt(), 10, 400);
    if (server->hasArg("scrollSpeedMs"))
      g_settings.scrollSpeedMs = (uint16_t)constrain(server->arg("scrollSpeedMs").toInt(), 60, 1000);
    if (server->hasArg("travelScalePct"))
      g_settings.travelScalePct = (uint16_t)constrain(server->arg("travelScalePct").toInt(), 25, 300);

    if (server->hasArg("save")) {
      SharedState::saveSettings();
      SysLog::logf(SysLog::Level::OK, "Reglages sauvegardes en NVS (Web)");
    }
    sendJson(200, "{\"ok\":true}");
  }

  /** @brief `GET /api/logs` — Sérialise le tampon circulaire de logs système (`SysLog`). */
  void handleApiLogs() {
    markWebActivity();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"logs\":");
    pos += SysLog::writeJson(g_jsonBuf + pos, sizeof(g_jsonBuf) - pos - 2);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
    sendJson(200, g_jsonBuf);
  }

  /** @brief `POST /api/logs/clear` — Efface le tampon circulaire de logs système. */
  void handleApiLogsClear() {
    markWebActivity();
    SysLog::clear();
    sendJson(200, "{\"ok\":true}");
  }

  /**
   * @brief `GET /api/stations` — Liste toutes les gares pivots avec le nombre de courses RER Vaud
   *        actuellement en cache passant par chacune d'elles.
   */
  void handleApiStations() {
    markWebActivity();
    uint8_t cnt[NB_GARES_PIVOT] = {};
    bool polled[NB_GARES_PIVOT] = {};
    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      uint8_t nt = g_sharedData.nbTrips;
      if (nt > MAX_LIVE_TRIPS) nt = MAX_LIVE_TRIPS;
      for (uint8_t t = 0; t < nt; t++) {
        const LiveTrip& tr = g_sharedData.trips[t];
        for (uint8_t s = 0; s < tr.nbStops && s < MAX_TRIP_STOPS; s++) {
          uint8_t g = tr.stops[s].gareIdx;
          if (g < NB_GARES_PIVOT && cnt[g] < 250) cnt[g]++;
        }
      }
      memcpy(polled, g_sharedData.stationPolled, sizeof(polled));
      xSemaphoreGive(g_dataMutex);
    }

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "[");
    bool first = true;
    for (uint8_t i = 0; i < NB_GARES && i < NB_GARES_PIVOT; i++) {
      if (!GARES[i].pivotAPI) continue;
      if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
      first = false;
      char hdr[64];
      snprintf(hdr, sizeof(hdr), "{\"idx\":%u,\"polled\":%s,\"count\":%u,\"code\":",
               (unsigned)i, (polled[i] || cnt[i] > 0) ? "true" : "false", (unsigned)cnt[i]);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, hdr);
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
    }
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `GET /api/station?idx=N` — Retourne jusqu'à 16 départs triés chronologiquement
   *        en cache pour la gare `idx` (utilisé par le tableau de diagnostic de l'onglet Avancé).
   */
  void handleApiStationDetail() {
    markWebActivity();
    int idx = server->hasArg("idx") ? server->arg("idx").toInt() : -1;
    if (idx < 0 || idx >= (int)NB_GARES || idx >= NB_GARES_PIVOT || !GARES[idx].pivotAPI) {
      sendJson(400, "{\"error\":\"bad idx\"}");
      return;
    }

    struct StationDepRow {
      uint8_t ligne;
      char tripName[12];
      char dest[24];
      uint32_t epoch;
      int16_t delayMin;
    };
    StationDepRow rows[16];
    uint8_t cnt = 0;
    uint8_t totalTrips = 0;

    if (g_dataMutex && xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      totalTrips = g_sharedData.nbTrips;
      if (totalTrips > MAX_LIVE_TRIPS) totalTrips = MAX_LIVE_TRIPS;
      for (uint8_t t = 0; t < totalTrips && cnt < 16; t++) {
        const LiveTrip& tr = g_sharedData.trips[t];
        for (uint8_t s = 0; s < tr.nbStops && s < MAX_TRIP_STOPS; s++) {
          if (tr.stops[s].gareIdx == (uint8_t)idx) {
            uint32_t ep = tr.stops[s].departure ? tr.stops[s].departure : tr.stops[s].arrival;
            rows[cnt].ligne    = tr.ligne;
            rows[cnt].epoch    = ep;
            rows[cnt].delayMin = tr.stops[s].delayMin;
            strlcpy(rows[cnt].tripName, tr.tripName, sizeof(rows[cnt].tripName));
            strlcpy(rows[cnt].dest, tr.destination, sizeof(rows[cnt].dest));
            cnt++;
            break;
          }
        }
      }
      xSemaphoreGive(g_dataMutex);
    }

    // Tri chronologique par horaire
    for (uint8_t i = 0; i < cnt; i++) {
      for (uint8_t j = i + 1; j < cnt; j++) {
        if (rows[j].epoch < rows[i].epoch) {
          StationDepRow tmp = rows[i]; rows[i] = rows[j]; rows[j] = tmp;
        }
      }
    }

    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"polled\":");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, (totalTrips > 0) ? "true" : "false");
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
    appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[idx].nomAPI);
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"departures\":[");

    for (uint8_t i = 0; i < cnt; i++) {
      if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
      char depStr[8] = "--:--";
      if (rows[i].epoch > 0) {
        time_t t = (time_t)rows[i].epoch;
        struct tm tmS;
        localtime_r(&t, &tmS);
        snprintf(depStr, sizeof(depStr), "%02d:%02d", tmS.tm_hour, tmS.tm_min);
      }
      const char* lName = (rows[i].ligne < (uint8_t)LigneId::COUNT) ? LIGNE_NOMS[rows[i].ligne] : "?";
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "{\"line\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, lName);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"dest\":");
      appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, rows[i].dest);
      char tail[64];
      snprintf(tail, sizeof(tail), ",\"dep\":\"%s\",\"delay\":%d}", depStr, (int)rows[i].delayMin);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tail);
    }
    appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");
    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/poll` — Force immédiatement un appel `search.ch` sur toutes les gares (`all=1`)
   *        ou sur une gare précise (`idx=N`) via l'atomique `g_forcePollGare`.
   */
  void handleApiPoll() {
    markWebActivity();
    if (server->hasArg("all")) {
      g_forcePollGare.store(99);
      sendJson(200, "{\"ok\":true}");
      return;
    }
    int idx = server->hasArg("idx") ? server->arg("idx").toInt() : -1;
    if (idx < 0 || idx >= (int)NB_GARES || !GARES[idx].pivotAPI) {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    g_forcePollGare.store((int8_t)idx);
    sendJson(200, "{\"ok\":true}");
  }

  /** @brief `POST /api/reboot` — Redémarre proprement l'ESP32-S3 après avoir accusé réception au navigateur. */
  void handleApiReboot() {
    markWebActivity();
    SysLog::logf(SysLog::Level::WARN, "Redemarrage demande depuis le Web");
    sendJson(200, "{\"ok\":true}");
    delay(400);
    ESP.restart();
  }

  /**
   * @brief Sérialise le catalogue des 14 lignes RER Vaud (`idx`, `name`, couleur primaire hex `#rrggbb`).
   */
  void appendLinesJson(char* dst, size_t dstSize, size_t& pos) {
    appendRaw(dst, dstSize, pos, "[");
    for (uint8_t i = 0; i < (uint8_t)LigneId::COUNT; i++) {
      if (i > 0) appendRaw(dst, dstSize, pos, ",");
      const LineColor& c = specForLigne((LigneId)i).primaire;
      char item[64];
      snprintf(item, sizeof(item), "{\"idx\":%u,\"name\":\"%s\",\"col\":\"#%02x%02x%02x\"}",
               (unsigned)i, LIGNE_NOMS[i], (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
      appendRaw(dst, dstSize, pos, item);
    }
    appendRaw(dst, dstSize, pos, "]");
  }

  /**
   * @brief `GET /api/mode_ctrl` — Retourne le contexte interactif spécifique au mode actuellement actif.
   *
   * Permet à la télécommande Web (onglet Réglages) de s'adapter dynamiquement au mode affiché :
   * - `EXPLORE` : état Carrousel/Serpentin, liste des lignes et gares de la ligne active.
   * - `LIVE` / `LIVE_TRAINS` : filtre actif, train sélectionné et liste des trains en circulation.
   * - `PAX` : gare focalisée et liste des gares avec leur pourcentage d'affluence.
   * - `PMR` : gare focalisée et liste des gares avec leur couleur de conformité LHand.
   */
  void handleApiModeCtrlGet() {
    markWebActivity();
    Mode cur = (Mode)g_currentMode.load();
    size_t pos = 0;
    g_jsonBuf[0] = '\0';
    char tmp[224];

    if (cur == Mode::EXPLORE) {
      ModeExplore::WebState st;
      ModeExplore::getWebState(st);
      const char* activeName = (st.activeLigneIdx < (uint8_t)LigneId::COUNT)
                               ? LIGNE_NOMS[st.activeLigneIdx] : "?";
      snprintf(tmp, sizeof(tmp),
               "{\"mode\":4,\"isCarousel\":%s,\"isAllLines\":%s,\"activeLigne\":%u,\"activeName\":\"%s\","
               "\"selectedGare\":%d,\"carouselSec\":%u,\"serpentin\":%s,\"serpentinLoop\":%s,\"serpentinMs\":%u,\"lines\":",
               st.isCarousel ? "true" : "false",
               st.isAllLines ? "true" : "false",
               (unsigned)st.activeLigneIdx, activeName,
               (int)st.selectedGareIdx, (unsigned)st.carouselSec,
               st.serpentinEnabled ? "true" : "false",
               st.serpentinLoop ? "true" : "false",
               (unsigned)st.serpentinMs);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      appendLinesJson(g_jsonBuf, sizeof(g_jsonBuf), pos);

      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"gares\":[");
      if (st.activeLigneIdx < (uint8_t)LigneId::COUNT) {
        uint8_t gares[20];
        uint8_t ng = ModeExplore::getGaresForLigne((LigneId)st.activeLigneIdx, gares, 20);
        for (uint8_t i = 0; i < ng; i++) {
          if (i > 0) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
          uint8_t gi = gares[i];
          snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"code\":", (unsigned)gi);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
          appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[gi].nomCourt);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
          appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[gi].nomAPI);
          appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
        }
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::LIVE || cur == Mode::LIVE_TRAINS) {
      ModeLive::LiveTrainInfo trs[36];
      int8_t selIdx = -1;
      uint8_t fltIdx = 0;
      uint8_t cnt = ModeLive::getActiveTrains(trs, 36, &selIdx, &fltIdx);
      snprintf(tmp, sizeof(tmp),
               "{\"mode\":0,\"selectedTrain\":%d,\"filterIdx\":%u,\"lines\":",
               (int)selIdx, (unsigned)fltIdx);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      appendLinesJson(g_jsonBuf, sizeof(g_jsonBuf), pos);
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"trains\":[");

      bool first = true;
      for (uint8_t i = 0; i < cnt; i++) {
        // Garde une marge de sécurité de 200 octets pour ne jamais tronquer le JSON
        if (pos + 200 >= sizeof(g_jsonBuf)) break;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        const LineColor& c = (trs[i].ligne < (uint8_t)LigneId::COUNT)
                             ? specForLigne((LigneId)trs[i].ligne).primaire
                             : LineColor{230, 0, 0};
        const char* lName = (trs[i].ligne < (uint8_t)LigneId::COUNT)
                            ? LIGNE_NOMS[trs[i].ligne] : "?";
        const char* fromN = (trs[i].gareAmont < NB_GARES) ? GARES[trs[i].gareAmont].nomCourt : "?";
        const char* toN   = (trs[i].gareAval  < NB_GARES) ? GARES[trs[i].gareAval].nomCourt  : "?";

        snprintf(tmp, sizeof(tmp),
                 "{\"idx\":%u,\"ligne\":%u,\"code\":\"%s\",\"col\":\"#%02x%02x%02x\",\"from\":",
                 (unsigned)i, (unsigned)trs[i].ligne, lName,
                 (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, fromN);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"to\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, toN);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"dest\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, trs[i].destination);
        snprintf(tmp, sizeof(tmp), ",\"delay\":%d,\"cancelled\":%s,\"hasRt\":%s}",
                 (int)trs[i].delayMin, trs[i].cancelled ? "true" : "false",
                 trs[i].hasRealtime ? "true" : "false");
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::PAX) {
      snprintf(tmp, sizeof(tmp), "{\"mode\":2,\"selectedGare\":%d,\"gares\":[",
               (int)ModePax::getSelectedGare());
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      bool first = true;
      for (uint8_t i = 0; i < NB_GARES; i++) {
        if (!GARES[i].pivotAPI) continue;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"pct\":%u,\"code\":",
                 (unsigned)i, (unsigned)affluencePercentForGare(GARES[i]));
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else if (cur == Mode::PMR) {
      snprintf(tmp, sizeof(tmp), "{\"mode\":3,\"selectedGare\":%d,\"gares\":[",
               (int)ModePmr::getSelectedGare());
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
      bool first = true;
      for (uint8_t i = 0; i < NB_GARES; i++) {
        if (!GARES[i].pivotAPI) continue;
        if (!first) appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",");
        first = false;
        LineColor c = colorForLHand(GARES[i].lhand);
        snprintf(tmp, sizeof(tmp), "{\"idx\":%u,\"col\":\"#%02x%02x%02x\",\"code\":",
                 (unsigned)i, (unsigned)c.r, (unsigned)c.g, (unsigned)c.b);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, tmp);
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomCourt);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, ",\"name\":");
        appendJsonStr(g_jsonBuf, sizeof(g_jsonBuf), pos, GARES[i].nomAPI);
        appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "}");
      }
      appendRaw(g_jsonBuf, sizeof(g_jsonBuf), pos, "]}");

    } else {
      snprintf(g_jsonBuf, sizeof(g_jsonBuf), "{\"mode\":%u}", (unsigned)cur);
    }

    sendJson(200, g_jsonBuf);
  }

  /**
   * @brief `POST /api/mode_ctrl` — Route les commandes de la télécommande Web vers le mode cible sur Core 1.
   *
   * Actions supportées : `explore_ligne`, `explore_carousel`, `explore_gare`, `explore_serpentin`,
   * `live_train`, `live_filter`, `live_sync`, `pax_gare`, `pmr_gare`. Si le mode demandé diffère
   * du mode actif, déclenche aussi la bascule de mode via `g_requestedMode`.
   */
  void handleApiModeCtrlPost() {
    markWebActivity();
    String act = server->arg("action");
    if (act == "explore_ligne") {
      int idx = server->arg("idx").toInt();
      if (idx >= 0 && idx < (int)LigneId::COUNT) {
        if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
        ModeExplore::requestSelectLigne((uint8_t)idx);
        SysLog::logf(SysLog::Level::INFO, "Mode Ligne (Web) -> %s", LIGNE_NOMS[idx]);
      }
    } else if (act == "explore_carousel") {
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestStartCarousel();
      SysLog::logf(SysLog::Level::INFO, "Mode Ligne (Web) -> Carrousel AUTO (%us)",
                   (unsigned)ModeExplore::getCarouselIntervalSec());
    } else if (act == "explore_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestSelectGare((int8_t)idx);
    } else if (act == "explore_serpentin") {
      int8_t en = server->hasArg("enabled") ? (int8_t)(server->arg("enabled").toInt() ? 1 : 0) : -1;
      int8_t lp = server->hasArg("loop") ? (int8_t)(server->arg("loop").toInt() ? 1 : 0) : -1;
      int16_t ms = server->hasArg("ms") ? (int16_t)server->arg("ms").toInt() : -1;
      bool rep = server->hasArg("replay") && (server->arg("replay").toInt() != 0);
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestSetSerpentin(en, ms, rep, lp);
      SysLog::logf(SysLog::Level::INFO, "Mode Ligne Serpentin (Web) -> en=%d loop=%d ms=%d", (int)en, (int)lp, (int)ms);
    } else if (act == "explore_all") {
      if ((Mode)g_currentMode.load() != Mode::EXPLORE) g_requestedMode.store((int8_t)Mode::EXPLORE);
      ModeExplore::requestAllLines();
      SysLog::logf(SysLog::Level::INFO, "Mode Ligne reseau TOUS 30s (Web)");
    } else if (act == "live_train") {
      int idx = server->arg("idx").toInt();
      Mode cur = (Mode)g_currentMode.load();
      if (cur != Mode::LIVE && cur != Mode::LIVE_TRAINS) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSelectTrain((int8_t)idx);
    } else if (act == "live_filter") {
      int fi = server->arg("idx").toInt();
      if (fi < 0) fi = 0;
      if (fi >= 4 + (int)LigneId::COUNT) fi = 0;
      Mode cur = (Mode)g_currentMode.load();
      if (cur != Mode::LIVE && cur != Mode::LIVE_TRAINS) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSetFilterIdx((uint8_t)fi);
      SysLog::logf(SysLog::Level::INFO, "LIVE filtre (Web) -> #%d", fi);
    } else if (act == "live_sync") {
      Mode cur = (Mode)g_currentMode.load();
      if (cur != Mode::LIVE && cur != Mode::LIVE_TRAINS) g_requestedMode.store((int8_t)Mode::LIVE);
      ModeLive::requestSync();
      SysLog::logf(SysLog::Level::INFO, "LIVE SYNC demande (Web)");
    } else if (act == "pax_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::PAX) g_requestedMode.store((int8_t)Mode::PAX);
      ModePax::requestSelectGare((int8_t)idx);
    } else if (act == "pmr_gare") {
      int idx = server->arg("idx").toInt();
      if ((Mode)g_currentMode.load() != Mode::PMR) g_requestedMode.store((int8_t)Mode::PMR);
      ModePmr::requestSelectGare((int8_t)idx);
    } else {
      sendJson(400, "{\"ok\":false}");
      return;
    }
    sendJson(200, "{\"ok\":true}");
  }

  // =========================================================================
  // Infrastructure AP+STA permanent, Portail Captif DNS & Serveur Web
  // =========================================================================

  /**
   * @brief Redirige en HTTP 302 vers le portail principal (supporte à la fois le portail captif
   *        sur l'AP `192.168.4.1` et l'accès direct LAN via IP STA ou `trainboard.local`).
   */
  void sendCaptiveRedirect() {
    String host = server->hostHeader();
    String staIp = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("");
    server->sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    if ((staIp.length() > 0 && host == staIp) || host.equalsIgnoreCase("trainboard.local")) {
      server->sendHeader("Location", "/", true);
    } else {
      // Déclenche le portail captif iOS / Android / Windows lorsqu'on se connecte à TrainBoard-Setup
      server->sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    }
    server->send(302, "text/plain", "");
  }

  /**
   * @brief Initialise (de façon idempotente) le mode dual `WIFI_AP_STA`, le point d'accès
   *        `TrainBoard-Setup` (`192.168.4.1`), le serveur DNS wildcard et toutes les routes HTTP.
   */
  void ensureApAndServer() {
    WiFi.mode(WIFI_AP_STA);
    WiFi.setSleep(false); // Désactive le modem sleep : évite les pertes de paquets/DHCP sur l'AP en mode AP+STA
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
    WiFi.softAP("TrainBoard-Setup");

    // Serveur DNS captif : répond 192.168.4.1 à toute résolution de nom ("*") reçue sur l'AP
    if (!dns) {
      DNSServer* d = new DNSServer();
      d->start(53, "*", WiFi.softAPIP());
      dns = d;
    }
    // Serveur HTTP embarqué (port 80) : portail, API REST et sondes de détection portail captif OS
    if (!server) {
      WebServer* s = new WebServer(80);
      s->on("/", HTTP_GET, sendPortalPage);
      s->on("/scan", HTTP_GET, handleScan);
      s->on("/save", HTTP_POST, handleSave);
      s->on("/api/state", HTTP_GET, handleApiState);
      s->on("/api/mode", HTTP_POST, handleApiMode);
      s->on("/api/mode_ctrl", HTTP_GET, handleApiModeCtrlGet);
      s->on("/api/mode_ctrl", HTTP_POST, handleApiModeCtrlPost);
      s->on("/api/settings", HTTP_POST, handleApiSettings);
      s->on("/api/logs", HTTP_GET, handleApiLogs);
      s->on("/api/logs/clear", HTTP_POST, handleApiLogsClear);
      s->on("/api/stations", HTTP_GET, handleApiStations);
      s->on("/api/station", HTTP_GET, handleApiStationDetail);
      s->on("/api/poll", HTTP_POST, handleApiPoll);
      s->on("/api/reboot", HTTP_POST, handleApiReboot);
      s->on("/favicon.ico", HTTP_GET, []() { server->send(204); });
      // Sondes portail captif explicites Android / iOS / Windows / Firefox
      s->on("/generate_204", HTTP_GET, sendCaptiveRedirect);
      s->on("/gen_204", HTTP_GET, sendCaptiveRedirect);
      s->on("/hotspot-detect.html", HTTP_GET, sendCaptiveRedirect);
      s->on("/library/test/success.html", HTTP_GET, sendCaptiveRedirect);
      s->on("/connecttest.txt", HTTP_GET, sendCaptiveRedirect);
      s->on("/redirect", HTTP_GET, sendCaptiveRedirect);
      s->on("/ncsi.txt", HTTP_GET, sendCaptiveRedirect);
      s->on("/canonical.html", HTTP_GET, sendCaptiveRedirect);
      s->onNotFound(sendCaptiveRedirect);
      s->begin();
      server = s;
    }
  }

  /** @brief Lance une tentative de connexion STA vers le réseau configuré tout en maintenant l'AP actif. */
  void startConnect() {
    ensureApAndServer();
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, pass);
    connectStart = millis();
    currentState = WifiManager::State::CONNECTING;
    SysLog::logf(SysLog::Level::INFO, "Connexion Wi-Fi vers %s...", ssid);
  }

  /**
   * @brief Bascule en mode portail captif autonome (AP actif, reconnexion STA en pause)
   *        et pré-lance optionnellement un scan asynchrone pour peupler immédiatement la liste Wi-Fi.
   */
  void enterPortalOnly(bool triggerScan) {
    ensureApAndServer();
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false);
    delay(50);
    if (triggerScan) {
      WiFi.scanDelete();
      WiFi.scanNetworks(true, false);
    }
    lastReconnect = millis();
    currentState = WifiManager::State::PORTAL_ACTIVE;
    SysLog::logf(SysLog::Level::WARN, "Mode AP actif (TrainBoard-Setup / %s)",
                 WiFi.softAPIP().toString().c_str());
  }
}

// ===========================================================================
// Interface publique WifiManager
// ===========================================================================
namespace WifiManager {
  /**
   * @brief Initialise le sous-système Wi-Fi au démarrage de `taskCore0Network`.
   *
   * Lit les identifiants `ssid` / `pass` en NVS (`"trainboard"`), puis démarre soit directement
   * le portail captif (`enterPortalOnly`) si aucun SSID n'est configuré, soit une connexion STA
   * (`startConnect`) en parallèle de l'AP permanent.
   */
  void begin() {
    Preferences prefs;
    prefs.begin("trainboard", true);
    String s = prefs.getString("ssid", "");
    String p = prefs.getString("pass", "");
    prefs.end();
    strlcpy(ssid, s.c_str(), sizeof(ssid));
    strlcpy(pass, p.c_str(), sizeof(pass));

    SysLog::logf(SysLog::Level::INFO, "TrainBoard demarre (AP TrainBoard-Setup / 192.168.4.1, Heap %lu Ko)",
                 (unsigned long)(ESP.getFreeHeap() / 1024));
    if (ssid[0] == '\0') {
      enterPortalOnly(true);
    } else {
      startConnect();
    }
  }

  /** @brief Retourne `true` si la machine d'états est en `CONNECTED` et la couche Wi-Fi associée. */
  bool isConnected() {
    return currentState == State::CONNECTED && WiFi.status() == WL_CONNECTED;
  }

  /** @brief Retourne `true` si le serveur Web a traité une requête dans les `WEB_ACTIVE_WINDOW_MS` dernières ms. */
  bool isWebActive() {
    return (lastWebActivityMs != 0) && (millis() - lastWebActivityMs < WEB_ACTIVE_WINDOW_MS);
  }

  /** @brief Retourne l'état courant de la machine d'états Wi-Fi. */
  State state() {
    return currentState;
  }

  /** @brief Pompe les requêtes DNS (portail captif) et HTTP du serveur Web (non bloqué par `search.ch`). */
  void handleWeb() {
    if (dns)    dns->processNextRequest();
    if (server) server->handleClient();
  }

  /**
   * @brief Exécute un pas de la machine d'états Wi-Fi STA (appelé périodiquement par `taskCore0Network`).
   *
   * - `CONNECTING` : valide l'association, publie `trainboard.local` via mDNS (`MDNS.begin`),
   *   ou bascule sur `PORTAL_ACTIVE` après `CONNECT_TIMEOUT_MS` (15 s).
   * - `CONNECTED` : surveille la liaison et relance `WiFi.reconnect()` toutes les 30 s en cas de perte.
   * - `PORTAL_ACTIVE` : retente silencieusement la connexion STA toutes les 60 s si un SSID existe
   *   et qu'aucun utilisateur n'interagit avec le portail ni ne scanne.
   */
  void loop() {
    uint32_t now = millis();
    switch (currentState) {
      case State::CONNECTING:
        if (WiFi.status() == WL_CONNECTED) {
          currentState = State::CONNECTED;
          // Démarre le répondeur mDNS une seule fois pour l'accès http://trainboard.local
          if (!mdnsStarted) {
            MDNS.end();
            if (MDNS.begin("trainboard")) {
              MDNS.addService("http", "tcp", 80);
              mdnsStarted = true;
            }
          }
          SysLog::logf(SysLog::Level::OK, "Wi-Fi connecte: %s (IP %s, %d dBm, Heap %lu Ko)",
                       ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(),
                       (unsigned long)(ESP.getFreeHeap() / 1024));
        } else if (now - connectStart > CONNECT_TIMEOUT_MS) {
          SysLog::logf(SysLog::Level::ERR, "Timeout connexion Wi-Fi (%s)", ssid);
          enterPortalOnly(true);
        }
        break;

      case State::CONNECTED:
        if (WiFi.status() != WL_CONNECTED && now - lastReconnect > RECONNECT_PERIOD_MS) {
          lastReconnect = now;
          SysLog::logf(SysLog::Level::WARN, "Wi-Fi perdu, reconnexion...");
          WiFi.reconnect();
          connectStart = now;
          currentState = State::CONNECTING;
        }
        break;

      case State::PORTAL_ACTIVE:
        // Si un SSID est connu et que personne ne manipule le portail ni ne scanne,
        // on retente discrètement la connexion toutes les 60 s (ex. après coupure routeur).
        if (ssid[0] != '\0' && !isWebActive() &&
            WiFi.scanComplete() != WIFI_SCAN_RUNNING &&
            (now - lastReconnect > PORTAL_RETRY_MS)) {
          lastReconnect = now;
          startConnect();
        }
        break;

      default:
        break;
    }
  }

  /** @brief Persiste les identifiants Wi-Fi STA dans la partition NVS (namespace `"trainboard"`). */
  void saveCredentials(const char* newSsid, const char* newPass) {
    Preferences prefs;
    prefs.begin("trainboard", false);
    prefs.putString("ssid", newSsid);
    prefs.putString("pass", newPass);
    prefs.end();
  }
}
