/* Copyright (C) 2026 MaxHEN
 *
 * Lightweight HTTP server (:9080) for Remote PKG Upload/Install and Web UI
 * customization from any phone or PC browser on the local network.
 */
#include "remote_pkg_http.hpp"

#include "daemon_gdrive.hpp"
#include "daemon_klog.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "game_profiles.hpp"
#include "daemon_ops.hpp"
#include "elfldr_remote.h"
#include "globalconf.hpp"
#include "miniz.h"
#include "max_cjson.hpp"
#include "plugin_manager_runtime.hpp"
#include "plugin_ui_bridge_server.hpp"
#include "remote_audio.hpp"
#include "sprx_plugin_manager_runtime.hpp"
#include "webui_qr.hpp"

#include <max/fps_sample.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/net.h>
#include <max/notify.h>
#include <max/settings.hpp>
#include <max/version.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
extern "C" int sceUserServiceGetForegroundUser(int *userId);
struct WebUiLncAppParam {
  uint32_t sz;
  int user_id;
  uint32_t app_opt;
  uint64_t crash_report;
  uint32_t check_flag;
};
extern "C" int sceLncUtilLaunchApp(const char *tid, const char *argv[],
                                   WebUiLncAppParam *param);

int launch_app_by_tid(const char *tid) {
  int uid = 0;
  if (sceUserServiceGetForegroundUser(&uid) != 0)
    return -1;
  WebUiLncAppParam param{sizeof(WebUiLncAppParam), uid, 0, 0, 0};
  return sceLncUtilLaunchApp(tid, nullptr, &param);
}

namespace max::daemon::remote_pkg_http {
namespace {

constexpr const char *kPkgStageDir = "/data/MaxHEN/pkgs";
constexpr size_t kIoBufBytes = 2 * 1024 * 1024;
constexpr size_t kCopyBufBytes = 4 * 1024 * 1024;
constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxApiBodyBytes = 1024 * 1024;
constexpr size_t kMaxTextEditBytes = 512 * 1024;
constexpr int kMaxActiveConns = 16;

std::atomic<bool> g_running{false};
std::atomic<int> g_listen_fd{-1};
std::atomic<int> g_active_conns{0};
std::time_t g_start_time = 0;
pthread_t g_thread{};
bool g_thread_started = false;

void tune_socket(int s) {
  int yes = 1;
  (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
  (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
  int buf_sz = static_cast<int>(kIoBufBytes);
  (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
  (void)setsockopt(s, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
  struct timeval tv {};
  tv.tv_sec = 30;
  tv.tv_usec = 0;
  (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

const char kIndexHtmlHead[] = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<meta name="theme-color" content="#070b14">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-title" content="MaxHEN Studio">
<link rel="manifest" href="/manifest.json">
<link rel="icon" type="image/png" href="/icon.png">
<link rel="apple-touch-icon" href="/icon.png">
<title>MaxHEN Studio • Remote PKG &amp; Control</title>
<style>
:root{
  --bg:#070b14;--panel:rgba(16,22,36,.84);--panel2:rgba(24,33,54,.72);--input:rgba(8,12,20,.8);
  --border:rgba(255,255,255,.10);--text:#eef2ff;--muted:#94a3b8;
  --accent:#38bdf8;--accent2:#818cf8;--glow1:rgba(56,189,248,.18);--glow2:rgba(129,140,248,.15);
  --ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--pad:18px;--gap:16px;--rad:16px;
}
[data-theme="ps5"]{--bg:#040919;--panel:rgba(10,20,46,.86);--panel2:rgba(17,32,68,.75);--accent:#0099ff;--accent2:#60a5fa;--glow1:rgba(0,153,255,.22);--glow2:rgba(96,165,250,.18);}
[data-theme="crimson"]{--bg:#12070d;--panel:rgba(32,14,24,.86);--panel2:rgba(48,20,36,.74);--accent:#fb7185;--accent2:#f43f5e;--glow1:rgba(251,113,133,.20);--glow2:rgba(244,63,94,.16);}
[data-theme="emerald"]{--bg:#05110d;--panel:rgba(12,30,24,.86);--panel2:rgba(18,44,35,.74);--accent:#34d399;--accent2:#10b981;--glow1:rgba(52,211,153,.20);--glow2:rgba(16,185,129,.16);}
[data-theme="amber"]{--bg:#120d05;--panel:rgba(32,22,10,.86);--panel2:rgba(46,32,14,.74);--accent:#fbbf24;--accent2:#f97316;--glow1:rgba(251,191,36,.20);--glow2:rgba(249,115,22,.16);}
[data-theme="violet"]{--bg:#0d0816;--panel:rgba(24,16,42,.86);--panel2:rgba(36,24,62,.74);--accent:#c084fc;--accent2:#8b5cf6;--glow1:rgba(192,132,252,.20);--glow2:rgba(139,92,246,.16);}
[data-theme="light"]{
  --bg:#f1f5f9;--panel:rgba(255,255,255,.92);--panel2:rgba(241,245,249,.9);--input:#ffffff;
  --border:rgba(15,23,42,.12);--text:#0f172a;--muted:#475569;
  --accent:#0284c7;--accent2:#6366f1;--glow1:rgba(2,132,199,.12);--glow2:rgba(99,102,241,.10);
}
[data-density="compact"]{--pad:12px;--gap:10px;--rad:12px;}
*{box-sizing:border-box}
::-webkit-scrollbar{width:7px;height:7px}
::-webkit-scrollbar-thumb{background:rgba(148,163,184,.28);border-radius:999px}
@keyframes fadeSlideUp{from{opacity:0;transform:translateY(8px)}to{opacity:1;transform:none}}
@keyframes shimmer{0%{background-position:0% 0%}100%{background-position:200% 0%}}
@keyframes pulseGlow{0%,100%{box-shadow:0 0 14px var(--glow1)}50%{box-shadow:0 0 26px var(--glow1),0 0 10px var(--glow2)}}
body{
  margin:0;min-height:100vh;color:var(--text);transition:background .3s ease,color .25s ease;
  font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;
  background:radial-gradient(1200px 600px at 10% -10%,var(--glow1),transparent 60%),
             radial-gradient(900px 500px at 95% 0%,var(--glow2),transparent 55%),
             linear-gradient(rgba(255,255,255,.02) 1px,transparent 1px),
             linear-gradient(90deg,rgba(255,255,255,.02) 1px,transparent 1px),
             var(--bg);
  background-size:auto,auto,36px 36px,36px 36px,auto;
}
.wrap{max-width:1200px;margin:0 auto;padding:20px 16px 52px}
.top{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px;margin-bottom:20px}
.brand{display:flex;align-items:center;gap:12px}
.logo{
  width:44px;height:44px;border-radius:14px;display:grid;place-items:center;font-weight:800;
  background:linear-gradient(135deg,var(--accent),var(--accent2));color:#06101c;font-size:20px;
  animation:pulseGlow 3.2s ease-in-out infinite;transition:transform .25s ease;
}
.logo:hover{transform:rotate(-6deg) scale(1.06)}
.title{font-size:20px;font-weight:700;letter-spacing:-.2px}
.sub{font-size:12px;color:var(--muted)}
.pills{display:flex;gap:8px;flex-wrap:wrap;align-items:center}
.pill{
  font-size:12px;padding:6px 11px;border-radius:999px;background:var(--panel);
  border:1px solid var(--border);color:var(--muted);backdrop-filter:blur(10px);
  font-variant-numeric:tabular-nums;transition:.2s;
}
.pill b{color:var(--text)}
.tabs{display:flex;gap:8px;margin-bottom:18px;flex-wrap:wrap}
.tab{
  border:1px solid var(--border);background:var(--panel);color:var(--muted);
  padding:9px 14px;border-radius:12px;cursor:pointer;font-weight:600;font-size:13px;
  transition:transform .16s ease,background .2s ease,color .2s ease,box-shadow .2s ease;
}
.tab:hover{transform:translateY(-1px);border-color:var(--accent);color:var(--text)}
.tab.active{
  background:linear-gradient(135deg,var(--accent),var(--accent2));color:#07111e;border-color:transparent;
  box-shadow:0 6px 20px var(--glow1);
}
.grid{display:grid;grid-template-columns:1fr;gap:var(--gap);animation:fadeSlideUp .22s ease}
@media(min-width:760px){.grid.two{grid-template-columns:1.15fr .85fr}}
.card{
  background:var(--panel);backdrop-filter:blur(16px);border:1px solid var(--border);
  border-radius:var(--rad);padding:var(--pad);
  box-shadow:0 12px 32px rgba(0,0,0,.24),inset 0 1px 0 rgba(255,255,255,.07);
  transition:border-color .2s ease,box-shadow .2s ease;
}
.card:hover{border-color:rgba(56,189,248,.24)}
.card h2{margin:0 0 12px;font-size:15px;display:flex;align-items:center;justify-content:space-between;gap:8px;flex-wrap:wrap}
.drop{
  border:2px dashed var(--border);border-radius:14px;padding:28px 16px;text-align:center;
  cursor:pointer;transition:.2s ease;background:var(--panel2);
}
.drop:hover,.drop.over{border-color:var(--accent);transform:translateY(-2px);box-shadow:0 8px 24px var(--glow1)}
.drop p{margin:6px 0 0;font-size:12px;color:var(--muted)}
.btn{
  border:0;border-radius:10px;padding:10px 14px;font-weight:600;font-size:13px;cursor:pointer;
  background:linear-gradient(135deg,var(--accent),var(--accent2));color:#07111e;
  transition:transform .14s ease,filter .18s ease,box-shadow .18s ease;
}
.btn:hover:not(:disabled){transform:translateY(-1px);filter:brightness(1.06);box-shadow:0 4px 14px var(--glow1)}
.btn:active:not(:disabled){transform:scale(.97)}
.btn:disabled{opacity:.42;cursor:not-allowed}
.btn.sec{background:rgba(148,163,184,.14);color:var(--text);border:1px solid var(--border)}
.btn.danger{background:rgba(239,68,68,.16);color:#fca5a5;border:1px solid rgba(239,68,68,.35)}
[data-theme="light"] .btn.danger{color:#dc2626}
.row{display:flex;gap:10px;align-items:center;flex-wrap:wrap}
input[type=text],input[type=url],select,textarea{
  background:var(--input);color:var(--text);border:1px solid var(--border);border-radius:10px;
}
input[type=text],input[type=url]{width:100%;padding:10px 12px;font-size:13px;outline:none;transition:border-color .18s}
input[type=text]:focus,input[type=url]:focus{border-color:var(--accent);box-shadow:0 0 0 3px var(--glow1)}
.bar{height:10px;border-radius:999px;background:rgba(148,163,184,.16);overflow:hidden;margin:10px 0 6px}
.bar>i{
  display:block;height:100%;width:0%;transition:width .2s ease;
  background:linear-gradient(90deg,var(--accent),var(--accent2),var(--accent));background-size:200% 100%;
  animation:shimmer 1.8s linear infinite;
}
.list{display:flex;flex-direction:column;gap:8px;max-height:380px;overflow:auto}
.item{
  display:flex;align-items:center;justify-content:space-between;gap:10px;
  padding:10px 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--border);
  transition:transform .14s ease,border-color .16s ease,background .16s ease;
}
.item:hover{border-color:var(--accent);transform:translateX(2px)}
.item .name{font-size:13px;font-weight:600;word-break:break-all}
.item .meta{font-size:11px;color:var(--muted)}
.theme-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(130px,1fr));gap:10px;margin-top:8px;width:100%}
.theme-card{
  padding:10px 12px;border-radius:12px;border:2px solid var(--border);background:var(--panel2);
  cursor:pointer;display:flex;align-items:center;gap:10px;font-size:12px;font-weight:600;transition:.18s ease;
}
.theme-card:hover{transform:translateY(-2px);border-color:var(--accent)}
.theme-card.active{border-color:var(--accent);box-shadow:0 4px 16px var(--glow1)}
.theme-dot{width:22px;height:22px;border-radius:999px;flex-shrink:0}
.switch{display:flex;align-items:center;justify-content:space-between;padding:9px 0;border-bottom:1px solid var(--border);font-size:13px}
.switch:last-child{border-bottom:0}
.swatches{display:flex;gap:10px;flex-wrap:wrap}
.swatch{
  width:30px;height:30px;border-radius:999px;cursor:pointer;border:2px solid transparent;
}
.swatch.active{border-color:#fff;transform:scale(1.1)}
.toast{
  position:fixed;right:16px;bottom:16px;background:#111827;border:1px solid var(--border);
  padding:11px 14px;border-radius:12px;font-size:13px;box-shadow:0 10px 30px rgba(0,0,0,.45);
  display:none;z-index:50;max-width:340px;
}
.fm-panes{display:grid;grid-template-columns:1fr;gap:14px}
.fm-panes.dual{grid-template-columns:repeat(auto-fit,minmax(380px,1fr))}
.fm-pane{border:1px solid var(--border);border-radius:14px;padding:12px;background:rgba(8,12,20,.45)}
.fm-pane.active{border-color:var(--accent)}
.fm-pane.dropover{border-color:var(--accent);background:rgba(56,189,248,.08)}
.chip{
  display:inline-flex;align-items:center;gap:6px;padding:5px 10px;border-radius:999px;
  font-size:11px;font-weight:600;background:rgba(255,255,255,.07);border:1px solid var(--border);
  color:var(--text);cursor:pointer;
}
.chip.usb{border-color:rgba(52,211,153,.45);color:#6ee7b7}
.chip.cur{border-color:var(--accent);background:rgba(56,189,248,.16)}
.item.sel{border-color:var(--accent);background:rgba(56,189,248,.10)}
.crumbs{display:flex;align-items:center;gap:4px;flex-wrap:wrap;margin-bottom:8px;font-size:12px}
.crumb{
  padding:3px 8px;border-radius:7px;background:rgba(255,255,255,.06);border:1px solid var(--border);
  color:var(--text);cursor:pointer;font-weight:600;
}
.crumb:hover{border-color:var(--accent)}
.crumb-sep{color:var(--muted);font-size:11px}
.hidden{display:none!important}
.ggrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(145px,1fr));gap:10px}
.gcard{background:var(--panel2);border:1px solid var(--border);border-radius:12px;padding:10px;display:flex;flex-direction:column;gap:6px;transition:transform .15s,border-color .15s}
.gcard:hover{transform:translateY(-2px);border-color:var(--accent)}
.mgrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(160px,1fr));gap:10px}
.mcard{background:var(--panel2);border:1px solid var(--border);border-radius:12px;overflow:hidden;cursor:pointer;transition:transform .15s,border-color .15s}
.mcard:hover{transform:translateY(-2px);border-color:var(--accent)}
.mob-bar{display:none;position:fixed;bottom:0;left:0;right:0;z-index:75;background:var(--panel);backdrop-filter:blur(16px);border-top:1px solid var(--border);padding:6px 8px;justify-content:space-around}
.mob-bar button{background:none;border:none;color:var(--muted);font-size:11px;display:flex;flex-direction:column;align-items:center;gap:2px;cursor:pointer}
.mob-bar button.active{color:var(--accent);font-weight:700}
@media(max-width:720px){.mob-bar{display:flex}body{padding-bottom:66px}}
</style>
</head>
<body>
<div class="wrap">
  <div class="top">
    <div class="brand">
      <div class="logo">M</div>
      <div>
        <div class="title">MaxHEN Studio</div>
        <div class="sub" id="subInfo">PS5 Remote PKG Installer &amp; Live Customizer</div>
      </div>
    </div>
    <div class="pills">
      <div class="pill">🎮 <b id="gameState">Home</b></div>
      <div class="pill">🌡️ <b id="tempState">--</b></div>
      <div class="pill">💾 <b id="freeSpace">--</b></div>
      <div class="pill">🧩 <b id="bridgeState">--</b></div>
      <a id="ps4mPill" class="pill hidden" href="#" target="_blank" style="text-decoration:none;border-color:var(--accent);color:var(--accent)">🔗 PS4Mount :8770</a>
      <a id="pldMgrPill" class="pill hidden" href="#" target="_blank" style="text-decoration:none;border-color:var(--accent);color:var(--accent)">🚀 Payload Manager :8084</a>
      <a id="cheatRunPill" class="pill hidden" href="#" target="_blank" style="text-decoration:none;border-color:var(--accent2);color:var(--accent2)">🎯 CheatRunner :9999</a>
      <button id="safetyPill" class="pill hidden" style="cursor:pointer;border-color:#ef4444;color:#fca5a5"></button>
      <button id="qrBtn" class="pill" style="cursor:pointer" title="Mobile QR Quick Connect">📱 QR</button>
      <button id="guideBtn" class="pill" style="cursor:pointer" title="1-Minute Quick Start Guide">❓ Guide</button>
      <button id="cmdBtn" class="pill" style="cursor:pointer" title="Command Palette (Ctrl+K)">⌘</button>
      <select id="langSel" title="Language" style="padding:5px 8px;font-size:12px;border-radius:999px;cursor:pointer">
        <option value="en">🌐 EN</option>
        <option value="zh">🌐 中文</option>
        <option value="es">🌐 ES</option>
      </select>
      <select id="quickTheme" title="Switch Theme" style="padding:5px 9px;font-size:12px;border-radius:999px;cursor:pointer">
        <option value="cyan">🎨 Cyber Cyan</option>
        <option value="ps5">💙 PS5 Cobalt</option>
        <option value="crimson">❤️ Crimson</option>
        <option value="emerald">💚 Emerald</option>
        <option value="amber">🧡 Sunset</option>
        <option value="violet">💜 Violet</option>
        <option value="light">☀️ Light Frost</option>
      </select>
      <button class="btn sec" style="padding:6px 10px;font-size:12px" id="installShortcutBtn" title="Create Desktop/Phone App Shortcut">📌 Shortcut</button>
    </div>
  </div>

  <div class="tabs">
    <button class="tab active" data-tab="pkg">📦 Remote PKG</button>
    <button class="tab" data-tab="fm">📂 File Manager</button>
    <button class="tab" data-tab="bridge">🌉 Bridge</button>
    <button class="tab" data-tab="games">🕹️ Games</button>
    <button class="tab" data-tab="saves">💾 Saves</button>
    <button class="tab" data-tab="media">📸 Media</button>
    <button class="tab" data-tab="music">🎵 Remote Music</button>
    <button class="tab" data-tab="cheats">🎮 Cheats &amp; Patches</button>
    <button class="tab" data-tab="tools">🔌 Payloads &amp; Plugins</button>
    <button class="tab" data-tab="logs">📜 Logs</button>
    <button class="tab" data-tab="cfg">⚙️ Console Settings</button>
    <button class="tab" data-tab="ui">🎨 Themes &amp; UI</button>
    <button class="tab" data-tab="screen">📺 Screen</button>
    <button class="tab" data-tab="browser">🌐 Browser</button>
  </div>

  <div id="tab-pkg" class="grid two">
    <div class="card">
      <h2>Upload &amp; Install PKG</h2>
      <div class="drop" id="dropZone">
        <strong>Tap to choose .pkg or drag &amp; drop here</strong>
        <p>Streams directly to your selected PS5 or USB folder</p>
        <input id="fileInput" type="file" accept=".pkg" class="hidden">
      </div>
      <div class="row" style="margin-top:10px;justify-content:space-between">
        <label style="font-size:12px;display:flex;align-items:center;gap:6px">
          Save to:
          <select id="pkgTargetDir" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:5px 8px;border-radius:8px;font-size:12px">
            <option value="/data/MaxHEN/pkgs">/data/MaxHEN/pkgs</option>
          </select>
        </label>
        <label style="font-size:13px;display:flex;align-items:center;gap:6px">
          <input type="checkbox" id="autoInstall" checked> Auto-install
        </label>
        <button class="btn" id="uploadBtn" disabled>Upload PKG</button>
        <button class="btn sec" id="streamBtn" disabled title="Stream PKG directly from PC/Phone browser to PS5 installer (0 GB temp copy)">⚡ Direct Stream Install</button>
        <button class="btn danger hidden" id="streamStopBtn">⏹ Stop Stream</button>
      </div>
      <div class="bar"><i id="upBar"></i></div>
      <div class="sub" id="upStat">Idle</div>

      <h2 style="margin-top:20px">Install from HTTP URL</h2>
      <div class="row">
        <input id="urlInput" type="url" placeholder="http://192.168.x.x:8000/game.pkg">
        <button class="btn" id="urlBtn">Fetch &amp; Install</button>
      </div>
      <h2 style="margin-top:20px">📥 Background Download Queue</h2>
      <textarea id="dlqUrls" rows="2" placeholder="Paste one or more http:// PKG URLs (one per line)..." style="width:100%;background:#0b0f17;color:#eef2ff;border:1px solid var(--border);border-radius:8px;padding:7px 9px;font-size:12px;margin-bottom:6px"></textarea>
      <div class="row" style="margin-bottom:8px">
        <label class="row" style="gap:4px;font-size:11px"><input type="checkbox" id="dlqAutoInstall" checked> Auto-Install PKGs</label>
        <button class="btn sec" style="padding:5px 10px;font-size:11px" id="dlqAddBtn">Add to Queue</button>
        <button class="btn sec" style="padding:5px 10px;font-size:11px" id="dlqClearBtn">Clear Done</button>
      </div>
      <div class="list" id="dlqList" style="max-height:130px;margin-bottom:8px"></div>
      <h2 style="margin-top:20px">🏪 Custom Homebrew Feed (LAN JSON)</h2>
      <div class="row" style="margin-bottom:8px">
        <input id="feedUrlInput" type="url" placeholder="http://192.168.x.x:8000/feed.json">
        <button class="btn sec" id="feedFetchBtn">Load Feed</button>
      </div>
      <div class="list" id="feedList" style="max-height:170px"></div>
    </div>

    <div class="card">
      <h2>
        <span>Staged PKGs</span>
        <span class="row">
          <label class="row" style="gap:4px;font-size:11px"><input type="checkbox" id="pkgAutoDel"> Auto-del</label>
          <select id="afterTaskSel" title="Power action after background task finishes" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:4px 7px;border-radius:8px;font-size:11px">
            <option value="none">⏻ After: Stay On</option>
            <option value="rest">😴 After: Rest Mode</option>
            <option value="shutdown">⏻ After: Shutdown</option>
          </select>
          <button class="btn sec" style="padding:5px 9px;font-size:11px" id="pkgAutoRenameBtn" title="Rename PKGs by Title &amp; Version">🏷️ Rename</button>
          <button class="btn" style="padding:5px 10px;font-size:12px" id="pkgInstallSelBtn" disabled>Install Selected</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="refreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="bar" style="height:7px"><i id="diskBar"></i></div>
      <div class="sub" id="diskLabel" style="margin-bottom:4px">/data storage</div>
      <div class="sub" id="storageBreakdown" style="margin-bottom:10px"></div>
      <div class="list" id="pkgList"></div>
    </div>
  </div>

  <div id="tab-fm" class="grid hidden">
    <div class="card hidden" id="fmTaskCard">
      <h2>
        <span id="fmTaskTitle">Transferring...</span>
        <button class="btn danger" style="padding:5px 10px;font-size:12px" id="fmTaskCancelBtn">Cancel</button>
      </h2>
      <div class="bar"><i id="fmTaskBar"></i></div>
      <div class="sub" id="fmTaskStat">Preparing...</div>
    </div>

    <div class="card">
      <h2>
        <span>📂 PS5 File Manager <span class="sub" id="fmClipStat">Clipboard empty</span></span>
        <span class="row">
          <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmBackupSavesBtn" title="Copy PS5 savedata folders to USB">💾 Saves → USB</button>
          <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmBackupLocalBtn" title="Backup PS5 savedata to /data/MaxHEN/backups/savedata">📁 Saves → Local</button>
          <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmRefreshDrivesBtn" title="Rescan USB & internal drives">🔄 Refresh Drives</button>
          <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmScanNtfsBtn" title="Scan & mount NTFS USB drives">💽 Scan NTFS</button>
          <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmDualBtn" title="Show two folders side-by-side for easy USB transfers">⇄ Dual Pane (USB ↔ PS5)</button>
        </span>
      </h2>
      <div class="row" style="margin-bottom:8px;padding:7px 10px;border-radius:10px;background:rgba(56,189,248,.07);border:1px solid var(--border);flex-wrap:wrap">
        <span style="font-size:12px;font-weight:600">🌉 Console Bridge (PS4 ↔ PS5):</span>
        <input id="bridgeIpIn" type="text" placeholder="Peer PS4/PS5 IP (e.g. 192.168.1.55)" style="max-width:210px;padding:5px 9px;font-size:12px">
        <button class="btn" style="padding:5px 10px;font-size:12px" id="bridgeConnBtn">🔗 Connect</button>
        <button class="btn sec hidden" style="padding:5px 10px;font-size:12px" id="bridgeDiscBtn">Disconnect</button>
        <span class="sub" id="bridgeStat">Access internal &amp; external drives on another PS4/PS5 directly</span>
      </div>
      <div class="row" id="fmRoots" style="margin-bottom:10px"></div>
      <div class="row" style="margin-bottom:8px">
        <input id="fmGlobalQ" type="text" placeholder="Global search in active drive (e.g. .pkg, param.sfo)..." style="flex:1;padding:6px 10px;font-size:12px">
        <button class="btn sec" style="padding:5px 10px;font-size:12px" id="fmGlobalGoBtn">🔍 Search</button>
        <button class="btn sec" style="padding:5px 10px;font-size:12px" id="fmBigFilesBtn">🐘 &gt;100MB</button>
      </div>
      <div class="list hidden" id="fmSearchRes" style="max-height:180px;margin-bottom:10px"></div>
      <div class="row" style="margin-bottom:10px;padding:8px 10px;border-radius:10px;background:rgba(255,255,255,.04);border:1px solid var(--border)">
        <label class="row" style="gap:6px;font-size:12px;cursor:pointer" title="Select or deselect all visible items"><input type="checkbox" id="fmSelAll"> All</label>
        <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmCopySelBtn" disabled title="Copy selected items to clipboard">📋 Copy</button>
        <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmCutSelBtn" disabled title="Cut (move) selected items to clipboard">✂️ Move</button>
        <button class="btn sec" style="padding:6px 10px;font-size:12px" id="fmPasteBtn" disabled title="Paste clipboard items into active folder">📌 Paste Here</button>
        <button class="btn danger" style="padding:6px 10px;font-size:12px" id="fmDelSelBtn" disabled title="Delete selected items">🗑️ Delete</button>
        <button class="btn hidden" style="padding:6px 10px;font-size:12px" id="fmInstallPkgsBtn" title="Install selected .pkg files">📦 Install PKGs</button>
        <button class="btn hidden" style="padding:6px 10px;font-size:12px" id="fmCopyOtherBtn" disabled title="Copy selected items directly to the other pane">📋 Copy → Other</button>
        <button class="btn sec hidden" style="padding:6px 10px;font-size:12px" id="fmMoveOtherBtn" disabled title="Move selected items directly to the other pane">✂️ Move → Other</button>
        <button class="btn hidden" style="padding:6px 10px;font-size:12px" id="fmBridgeBatchBtn" disabled title="Transfer all checked items between this console and peer">🌉 Transfer Selected</button>
        <label class="row" style="gap:6px;font-size:12px;margin-left:auto;cursor:pointer" title="Overwrite existing files without asking">
          <input type="checkbox" id="fmOverwrite"> Overwrite
        </label>
        <select id="fmSort" title="Sort order" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:5px 8px;border-radius:8px;font-size:12px">
          <option value="az">🔤 Name A–Z</option>
          <option value="za">🔤 Name Z–A</option>
          <option value="szd">📊 Size ↓</option>
          <option value="sza">📊 Size ↑</option>
        </select>
      </div>
      <div class="fm-panes" id="fmPanes">
        <div class="fm-pane active" id="fmPane0">
          <div class="crumbs" id="fmCrumbs0"></div>
          <div class="row" style="margin-bottom:8px">
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmUp0" title="Go to parent folder">⬆️ Up</button>
            <input id="fmPath0" type="text" value="/data" style="flex:1;min-width:140px">
            <button class="btn" style="padding:7px 11px;font-size:12px" id="fmGo0" title="Open path">➡️ Go</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmMkdir0" title="Create new folder">📁+ Folder</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmTouch0" title="Create new empty file">📄+ File</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmUpFile0" title="Upload files from PC/phone">📤 Upload</button>
            <input id="fmFileInput0" type="file" multiple class="hidden">
          </div>
          <div class="row" style="margin-bottom:8px;justify-content:space-between">
            <input id="fmSearch0" type="text" placeholder="🔍 Filter files in folder..." style="flex:1">
            <span class="sub" id="fmDisk0">--</span>
          </div>
          <div class="list" id="fmList0" style="max-height:430px"></div>
        </div>
        <div class="fm-pane hidden" id="fmPane1">
          <div class="row hidden" id="bridgeRoots1" style="margin-bottom:6px;flex-wrap:wrap"></div>
          <div class="crumbs" id="fmCrumbs1"></div>
          <div class="row" style="margin-bottom:8px">
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmUp1" title="Go to parent folder">⬆️ Up</button>
            <input id="fmPath1" type="text" value="/mnt/usb0" style="flex:1;min-width:140px">
            <button class="btn" style="padding:7px 11px;font-size:12px" id="fmGo1" title="Open path">➡️ Go</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmMkdir1" title="Create new folder">📁+ Folder</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmTouch1" title="Create new empty file">📄+ File</button>
            <button class="btn sec" style="padding:7px 10px;font-size:12px" id="fmUpFile1" title="Upload files from PC/phone">📤 Upload</button>
            <input id="fmFileInput1" type="file" multiple class="hidden">
          </div>
          <div class="row" style="margin-bottom:8px;justify-content:space-between">
            <input id="fmSearch1" type="text" placeholder="🔍 Filter files in folder..." style="flex:1">
            <span class="sub" id="fmDisk1">--</span>
          </div>
          <div class="list" id="fmList1" style="max-height:430px"></div>
        </div>
      </div>
    </div>
    <div class="card hidden" id="fmEditorCard">
      <h2>Text Editor <span class="sub" id="fmEditPath"></span></h2>
      <textarea id="fmEditArea" style="width:100%;min-height:240px;background:#070b12;color:#eef2ff;border:1px solid var(--border);border-radius:10px;padding:10px;font-family:monospace;font-size:12px"></textarea>
      <div class="row" style="margin-top:10px;justify-content:flex-end">
        <button class="btn sec" id="fmEditClose">Close</button>
        <button class="btn" id="fmEditSave">Save File</button>
      </div>
    </div>
    <div class="grid two">
      <div class="card">
        <h2>
          <span>💾 Save Restore &amp; Profile Copy</span>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="savRefreshBtn">Refresh</button>
        </h2>
        <div class="row" style="margin-bottom:8px">
          <input id="savTid" type="text" placeholder="Title ID (e.g. CUSA00001)" style="max-width:160px">
          <select id="savSrcUid" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:7px;border-radius:8px;font-size:12px"></select>
          <span>→</span>
          <select id="savDstUid" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:7px;border-radius:8px;font-size:12px"></select>
          <button class="btn" style="padding:7px 11px;font-size:12px" id="savCopyProfBtn">Copy Profile</button>
        </div>
        <div class="list" id="savBackupList" style="max-height:200px"></div>
      </div>
      <div class="card">
        <h2>🌐 Remote LAN Share Browser</h2>
        <div class="row" style="margin-bottom:8px">
          <input id="remUrl" type="text" placeholder="http://192.168.1.10:8000/">
          <button class="btn" style="padding:8px 12px;font-size:12px" id="remBrowseBtn">Browse</button>
        </div>
        <div class="list" id="remList" style="max-height:200px"></div>
      </div>
    </div>
  </div>

  <div id="tab-games" class="grid two hidden">
    <div class="card">
      <h2>
        <span>🕹️ Installed Games</span>
        <span class="row">
          <input id="gameSearch" type="text" placeholder="Filter Title / ID..." style="width:150px;padding:6px 10px;font-size:12px">
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="gameViewBtn">▦ Grid</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="gamesRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="list" id="gamesList" style="max-height:460px"></div>
    </div>
    <div class="grid">
      <div class="card">
        <h2>
          <span>💾 Save Backups &amp; ☁️ Auto Save Vault</span>
          <span class="row">
            <button class="btn sec" style="padding:5px 10px;font-size:12px" id="vaultSyncBtn">☁️ Sync Vault Now</button>
            <button class="btn sec" style="padding:5px 10px;font-size:12px" id="saveBackupsRefreshBtn">Refresh</button>
          </span>
        </h2>
        <div class="sub" style="margin-bottom:6px">Auto-snapshots saves on game exit &amp; auto-restores on PKG reinstall or ps4mount/folder mount</div>
        <div class="list" id="saveVaultList" style="max-height:110px;margin-bottom:8px"></div>
        <div class="list" id="saveBackupsList" style="max-height:130px"></div>
      </div>
      <div class="card">
        <h2>
          <span>🏆 Trophies <span class="sub" id="trophySub"></span></span>
          <span class="row">
            <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="backupTrophies('usb')">💾 →USB</button>
            <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="backupTrophies('local')">📁 →Local</button>
            <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="restoreTrophies()">♻️ Restore</button>
          </span>
        </h2>
        <div class="list" id="trophyList" style="max-height:140px"></div>
      </div>
      <div class="card">
        <h2>
          <span>💿 ps4mount Games <span class="sub" id="ps4mStatusSub">(:8770)</span></span>
          <span class="row">
            <button class="btn sec" style="padding:5px 10px;font-size:12px" id="ps4mRescanBtn">Rescan</button>
            <button class="btn sec" style="padding:5px 10px;font-size:12px" id="ps4mRefreshBtn">Refresh</button>
          </span>
        </h2>
        <div class="list" id="ps4mGamesList" style="max-height:210px"></div>
      </div>
    </div>
  </div>
)HTML";

const char kIndexHtmlBody2[] = R"HTML(
  <div id="tab-bridge" class="grid two hidden">
    <div class="card" style="grid-column:1/-1;background:linear-gradient(135deg,rgba(14,165,233,.12),rgba(168,85,247,.10))">
      <h2>
        <span>🌉 PS4 ↔ PS5 Console Bridge</span>
        <span class="row">
          <button class="btn sec" style="padding:5px 11px;font-size:12px" id="brgScanLanBtn">🔍 Auto-Scan LAN</button>
          <button class="btn" style="padding:5px 11px;font-size:12px" id="brgOpenFmBtn">📂 Side-by-Side File Bridge</button>
        </span>
      </h2>
      <div style="display:grid;grid-template-columns:1fr auto 1fr;gap:12px;align-items:center;margin:10px 0">
        <div style="padding:12px;border-radius:12px;background:rgba(15,23,42,.72);border:1px solid var(--border)">
          <div style="font-size:13px;font-weight:700" id="brgLocalTitle">💻 This Console</div>
          <div class="sub" id="brgLocalMeta">Detecting...</div>
        </div>
        <div style="text-align:center">
          <div id="brgLinkBadge" class="sub" style="padding:5px 12px;border-radius:999px;border:1px solid var(--border);background:rgba(15,23,42,.8)">⚪ Not Connected</div>
        </div>
        <div style="padding:12px;border-radius:12px;background:rgba(15,23,42,.72);border:1px solid var(--border)">
          <div style="font-size:13px;font-weight:700" id="brgPeerTitle">🌉 Peer Console</div>
          <div class="sub" id="brgPeerMeta">Enter IP or click Auto-Scan LAN</div>
        </div>
      </div>
      <div class="row" style="flex-wrap:wrap;gap:8px">
        <input id="brgPageIp" type="text" placeholder="Peer Console IP (e.g. 192.168.1.55)" style="max-width:220px;padding:6px 10px;font-size:12px">
        <input id="brgNickIn" type="text" placeholder="Nickname (e.g. PS4 Pro)" style="max-width:160px;padding:6px 10px;font-size:12px">
        <button class="btn" style="padding:6px 12px;font-size:12px" id="brgPageConnBtn">🔗 Connect &amp; Save</button>
      </div>
      <div class="row" id="brgSavedPills" style="margin-top:8px;flex-wrap:wrap;gap:6px"></div>
      <div class="list hidden" id="brgLanList" style="max-height:140px;margin-top:10px"></div>
    </div>
    <div class="card">
      <h2>⚡ 1-Click Console Sync &amp; Screen Peek</h2>
      <div class="row" style="margin-bottom:10px;flex-wrap:wrap;gap:6px">
        <button class="btn sec" style="font-size:12px" onclick="brgQuickSync('cheats')">🎮 Sync Cheats</button>
        <button class="btn sec" style="font-size:12px" onclick="brgQuickSync('profiles')">⚙️ Sync Profiles</button>
        <button class="btn sec" style="font-size:12px" id="brgPeekBtn">📺 Peek Peer Screen</button>
        <button class="btn sec" style="font-size:12px" id="brgLoadPkgsBtn">📦 Find Peer PKGs</button>
      </div>
      <img id="brgPeerImg" class="hidden" style="width:100%;border-radius:10px;border:1px solid var(--border)" alt="Peer Screen">
      <div class="sub" id="brgSyncStat">Connect a peer console to enable 1-click transfers</div>
    </div>
    <div class="card">
      <h2>📦 Peer Console PKGs (Direct LAN Install)</h2>
      <div class="list" id="brgPkgList" style="max-height:220px"></div>
    </div>
  </div>

  <div id="tab-browser" class="grid hidden">
    <div class="card">
      <div class="row" style="margin-bottom:8px;flex-wrap:wrap;gap:6px">
        <div id="brTabs" class="row" style="flex:1;overflow-x:auto;gap:4px"></div>
        <button class="btn sec" style="padding:4px 9px;font-size:11px" id="brNewTabBtn">+ Tab</button>
        <button class="btn sec" style="padding:4px 9px;font-size:11px" id="brPs5OpenBtn" title="Launch Browser on PS5/PS4 TV">🖥️ Open on PS5</button>
      </div>
      <div class="row" style="margin-bottom:8px;flex-wrap:wrap;gap:6px">
        <button class="btn sec" style="padding:5px 9px;font-size:12px" id="brBackBtn">◀</button>
        <button class="btn sec" style="padding:5px 9px;font-size:12px" id="brReloadBtn">↻</button>
        <button class="btn sec" style="padding:5px 9px;font-size:12px" id="brHomeBtn">🏠</button>
        <input id="brUrlInput" type="text" placeholder="Enter http:// URL or pick a Speed-Dial bookmark..." style="flex:1;min-width:200px;padding:6px 10px;font-size:12px">
        <button class="btn" style="padding:6px 12px;font-size:12px" id="brGoBtn">Go</button>
        <button class="btn sec" style="padding:6px 10px;font-size:12px" id="brShieldBtn" title="Brave-Style Built-in Ad &amp; Tracker Blocker">🛡️ Shields ON (<span id="brAdsBlocked">0</span>)</button>
        <button class="btn sec" style="padding:6px 9px;font-size:12px" id="brBmAddBtn" title="Bookmark current URL">⭐</button>
      </div>
      <div id="brSpeedDial" class="row" style="margin-bottom:8px;flex-wrap:wrap;gap:6px"></div>
      <iframe id="brFrame" sandbox="allow-forms allow-same-origin allow-scripts" style="width:100%;height:520px;border:1px solid var(--border);border-radius:10px;background:#fff"></iframe>
    </div>
  </div>

  <div id="tab-saves" class="grid two hidden">
    <div class="card">
      <h2>
        <span>🎮 Console Save Data</span>
        <span class="row">
          <select id="savUidSel" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:5px 8px;border-radius:8px;font-size:12px"><option value="">All Users</option></select>
          <input id="savSearch" type="text" placeholder="Filter CUSA / PPSA..." style="width:140px;padding:5px 9px;font-size:12px">
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="savPageRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="list" id="savLiveList" style="max-height:360px"></div>
    </div>
    <div class="card">
      <h2>
        <span>🔄 PS4 → PS5 Save Restore &amp; Import</span>
        <button class="btn sec" style="padding:5px 10px;font-size:12px" id="savScanUsbBtn">🔍 Scan USB PS4 Saves</button>
      </h2>
      <div class="sub" style="margin-bottom:8px">Import a PS4 save (<b>CUSA*</b>) from USB or a <b>.zip</b> directly onto PS5 for PS4 games.</div>
      <div class="row" style="margin-bottom:8px;flex-wrap:wrap">
        <select id="savTargetUid" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:6px 8px;border-radius:8px;font-size:12px"></select>
        <input id="savImportTid" type="text" placeholder="Title ID (e.g. CUSA00001)" style="max-width:170px;padding:6px 9px;font-size:12px">
        <button class="btn" style="padding:6px 11px;font-size:12px" id="savZipUpBtn">📤 Import .zip</button>
        <input id="savZipUpIn" type="file" accept=".zip" class="hidden">
      </div>
      <div class="list" id="savUsbList" style="max-height:260px"></div>
    </div>
    <div class="card" style="grid-column:1/-1">
      <h2>
        <span>☁️ Auto Save Vault &amp; Backups (Cloud-Style Reinstall Protection)</span>
        <span class="row">
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="savMirrorUsbBtn">💾 Mirror Vault → USB</button>
          <button class="btn" style="padding:5px 10px;font-size:12px" id="savVaultAllBtn">☁️ Backup All Saves Now</button>
        </span>
      </h2>
      <div class="sub" style="margin-bottom:8px">Saves are auto-backed up when games exit and auto-restored if you delete &amp; reinstall via PKG or ps4mount/folder mount.</div>
      <div class="list" id="savPageVaultList" style="max-height:240px"></div>
    </div>
    <div class="card" style="grid-column:1/-1">
      <h2>
        <span>🔐 Google Drive Cloud Save Backup (Single Sign-In)</span>
        <span class="row">
          <span class="pill" id="gdStatePill">Not Connected</span>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="gdRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="sub" style="margin-bottom:10px">
        1-click Google Sign-In using restricted <code>drive.file</code> scope (MaxHEN can only access files it creates in <code>MaxHEN_Saves/</code>, never your personal Drive). Tokens stay locally on your PS5.
      </div>
      <div class="row" style="flex-wrap:wrap;gap:8px;margin-bottom:10px;align-items:center">
        <button class="btn" style="padding:8px 16px;font-size:13px;font-weight:700" id="gdConnectBtn">G &nbsp;Sign in with Google</button>
        <button class="btn hidden" style="padding:7px 13px;font-size:12px" id="gdBackupAllBtn">☁️ Backup All Saves → Drive</button>
        <button class="btn sec hidden" style="padding:7px 13px;font-size:12px" id="gdLoadFilesBtn">☁️↓ Refresh / Restore from Drive</button>
        <label id="gdAutoSyncLbl" class="hidden" style="display:inline-flex;align-items:center;gap:6px;font-size:12px;cursor:pointer">
          <input type="checkbox" id="gdAutoSyncChk"> Auto-Sync All Saves Every 10 Min
        </label>
        <button class="btn danger hidden" style="padding:7px 13px;font-size:12px" id="gdDisconnectBtn">Sign Out</button>
      </div>
      <div id="gdCloudHeader" class="hidden" style="font-size:12px;font-weight:700;margin-bottom:6px;color:var(--accent)">☁️ Google Drive Cloud Backups (Click 📥 Restore to restore any save to PS5)</div>
      <details id="gdSetupDetails" style="margin-bottom:10px;font-size:12px;color:var(--muted)">
        <summary style="cursor:pointer;color:var(--accent);font-weight:600">⚙️ OAuth Credentials (Optional — Use Your Own Google Cloud App)</summary>
        <div style="margin-top:6px;line-height:1.5;margin-bottom:8px">
          1. Go to <b>console.cloud.google.com</b> → Enable <b>Google Drive API</b> → <b>Credentials → Create OAuth client ID</b> (type: <b>TVs and Limited Input devices</b>).<br>
          2. Paste your Client ID &amp; Secret once below (or set <code>MAXHEN_GDRIVE_CLIENT_ID</code> / <code>MAXHEN_GDRIVE_CLIENT_SECRET</code> in GitHub Secrets for zero-config builds).
        </div>
        <div class="row" style="flex-wrap:wrap;gap:8px">
          <input id="gdClientId" type="text" placeholder="Google OAuth Client ID (...apps.googleusercontent.com)" style="flex:2;min-width:220px;padding:6px 9px;font-size:12px">
          <input id="gdClientSecret" type="password" placeholder="Google OAuth Client Secret" style="flex:1;min-width:160px;padding:6px 9px;font-size:12px">
          <button class="btn sec" style="padding:6px 11px;font-size:12px" id="gdSaveCfgBtn">Save Credentials</button>
        </div>
      </details>
      <div id="gdAuthBox" class="hidden" style="margin-bottom:10px;padding:10px;border-radius:10px;background:var(--panel2);border:1px solid var(--border);font-size:13px">
        <div>1. Open <a id="gdAuthUrl" href="https://www.google.com/device" target="_blank" style="color:var(--accent);font-weight:700">https://www.google.com/device</a> on your phone/PC</div>
        <div>2. Enter code: <span id="gdAuthCode" style="font-size:20px;font-weight:800;letter-spacing:3px;color:#fff">----</span></div>
        <div class="sub" style="margin-top:4px">Waiting for Google approval... (auto-connects once approved)</div>
      </div>
      <div class="list" id="gdFilesList" style="max-height:240px"></div>
    </div>
  </div>

  <div id="tab-cheats" class="grid two hidden">
    <div class="card">
      <h2>
        <span>Running Game Cheats <span class="sub" id="cheatTidSub">--</span></span>
        <span class="row">
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="cheatSyncBtn">Sync Cheats Repo</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="patchSyncBtn">Sync XML Patches</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="cheatRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="row" style="margin-bottom:8px">
        <input id="cheatImportUrl" type="url" placeholder="http://192.168.x.x:8000/cheats.zip (LAN HTTP)">
        <button class="btn sec" id="cheatImportBtn">Import URL</button>
      </div>
      <div class="list" id="cheatList"></div>
    </div>
    <div class="card">
      <h2>XML Game Patches</h2>
      <div class="list" id="patchList" style="margin-bottom:14px"></div>
      <h2>
        <span>📁 Local Cheat Files <span class="sub">(/data/MaxHEN/cheats)</span></span>
        <span class="row">
          <button class="btn sec" style="padding:4px 9px;font-size:11px" id="cheatFileUpBtn">📤 Upload</button>
          <input id="cheatFileUpIn" type="file" accept=".json,.shn,.mc4,.zip" multiple class="hidden">
        </span>
      </h2>
      <div class="list" id="cheatFilesList" style="max-height:220px"></div>
    </div>
    <div class="card" style="grid-column:1/-1">
      <h2>
        <span>🔬 Live Memory Scanner / Cheat Maker</span>
        <span class="sub" id="memStatus">Idle</span>
      </h2>
      <div class="row" style="margin-bottom:10px;flex-wrap:wrap">
        <select id="memType" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:7px 9px;border-radius:8px;font-size:12px">
          <option value="u32">u32</option><option value="u16">u16</option><option value="u8">u8</option>
          <option value="u64">u64</option><option value="f32">f32</option><option value="f64">f64</option>
        </select>
        <input id="memVal" type="text" placeholder="Value (e.g. 100 or 0x64)" style="max-width:190px">
        <button class="btn" style="padding:7px 11px;font-size:12px" id="memScanBtn">Initial Scan</button>
        <button class="btn sec" style="padding:7px 11px;font-size:12px" onclick="memNext('exact')">Next Exact</button>
        <button class="btn sec" style="padding:7px 11px;font-size:12px" onclick="memNext('changed')">Changed</button>
        <button class="btn sec" style="padding:7px 11px;font-size:12px" onclick="memNext('unchanged')">Unchanged</button>
        <button class="btn sec" style="padding:7px 11px;font-size:12px" onclick="memNext('increased')">Increased</button>
        <button class="btn sec" style="padding:7px 11px;font-size:12px" onclick="memNext('decreased')">Decreased</button>
      </div>
      <div class="row" style="margin-bottom:10px;flex-wrap:wrap">
        <input id="memAobPat" type="text" placeholder="AOB Pattern (e.g. 48 8B ?? ?? 89 43 10)" style="flex:1;min-width:220px">
        <button class="btn sec" style="padding:7px 11px;font-size:12px" id="memAobBtn">🧬 AOB Scan</button>
      </div>
      <div class="list" id="memHitsList" style="max-height:220px"></div>
    </div>
  </div>

  <div id="tab-music" class="grid two hidden">
    <div class="card">
      <h2>
        <span>🎵 Remote Music Player (HiBy / Poweramp Mode)</span>
        <span class="sub" id="rmState">Idle</span>
      </h2>
      <div class="drop" id="rmDrop" style="padding:14px;margin-bottom:12px">
        <div style="font-size:20px">🎧</div>
        <div><b>Scan Music Folder</b> or pick/drop audio files (Zero Copy)</div>
        <div class="sub">MP3, FLAC, WAV, M4A/AAC, OGG, OPUS, ALAC, AIFF — streams live to PS5</div>
        <div class="row" style="justify-content:center;gap:8px;margin-top:8px">
          <button type="button" class="btn" style="padding:6px 12px;font-size:12px" id="rmPickFolderBtn">📁 Scan Folder</button>
          <button type="button" class="btn sec" style="padding:6px 12px;font-size:12px" id="rmPickFilesBtn">🎵 Select Files</button>
        </div>
      </div>
      <input id="rmFileIn" type="file" accept="audio/*" multiple style="position:fixed;left:-9999px;width:1px;height:1px;opacity:0">
      <input id="rmFolderIn" type="file" webkitdirectory style="position:fixed;left:-9999px;width:1px;height:1px;opacity:0">
      <div style="padding:12px;border-radius:12px;background:rgba(255,255,255,.04);border:1px solid var(--border);margin-bottom:10px">
        <div class="row" style="justify-content:space-between;align-items:center;gap:12px;margin-bottom:6px">
          <div id="rmArtBox" style="width:64px;height:64px;flex-shrink:0;border-radius:12px;background:linear-gradient(135deg,var(--panel2),rgba(56,189,248,.14));border:1px solid var(--border);box-shadow:0 6px 20px var(--glow1);display:grid;place-items:center;overflow:hidden;font-size:26px">
            <img id="rmArtImg" alt="" style="width:100%;height:100%;object-fit:cover;display:none">
            <span id="rmArtFallback">🎵</span>
          </div>
          <div style="min-width:0;flex:1">
            <div style="font-weight:700;font-size:15px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis" id="rmTitle">No track selected</div>
            <div class="sub" id="rmMeta" style="white-space:nowrap;overflow:hidden;text-overflow:ellipsis">Select a folder or songs to begin</div>
          </div>
          <button type="button" class="btn sec" id="rmFavNowBtn" title="Favorite" style="padding:4px 9px;font-size:13px">🤍</button>
        </div>
        <canvas id="rmViz" width="420" height="44" style="width:100%;height:44px;border-radius:8px;background:rgba(0,0,0,.22);margin:6px 0;display:block"></canvas>
        <div class="row" style="justify-content:space-between;margin-bottom:6px">
          <span class="sub" id="rmTime">0:00 / 0:00</span>
          <span class="sub" id="rmBuf">Buffer: 0.0s</span>
        </div>
        <input id="rmSeek" type="range" min="0" max="1000" value="0" style="width:100%;margin-bottom:10px">
        <div class="row" style="justify-content:center;gap:6px;margin-bottom:10px;flex-wrap:wrap">
          <button class="btn sec" id="rmPrevBtn">⏮️ Prev</button>
          <button class="btn" id="rmPlayBtn">▶️ Play</button>
          <button class="btn sec" id="rmStopBtn">⏹️ Stop</button>
          <button class="btn sec" id="rmNextBtn">⏭️ Next</button>
          <button class="btn sec" id="rmLoopBtn" title="Repeat">🔁 Off</button>
          <button class="btn sec" id="rmShufBtn" title="Shuffle">🔀 Off</button>
          <button class="btn sec" id="rmEqToggleBtn" title="Equalizer">🎛️ EQ</button>
          <button class="btn sec" id="rmSleepBtn" title="Sleep Timer">⏲️ Off</button>
          <button class="btn sec" id="rmMuteBtn" title="Mute / Unmute Music">🔊</button>
          <button class="btn sec" id="rmBgmMuteBtn" title="Mute / Unmute PS5/PS4 Home &amp; Game BGM">🔇 Mute BGM</button>
        </div>
        <div class="row" style="gap:10px">
          <span class="sub">🔊 PS5 Vol</span>
          <input id="rmVol" type="range" min="0" max="100" value="85" style="flex:1">
          <span class="sub" id="rmVolTxt">85%</span>
        </div>
        <div id="rmEqPanel" class="hidden" style="margin-top:10px;padding-top:10px;border-top:1px solid var(--border)">
          <div class="row" style="justify-content:space-between;margin-bottom:8px;gap:8px">
            <span style="font-weight:600;font-size:12px">🎛️ 10-Band Equalizer</span>
            <select id="rmEqPreset" style="padding:4px 8px;font-size:12px;border-radius:8px;background:var(--bg);color:var(--text);border:1px solid var(--border)">
              <option value="flat">Flat</option>
              <option value="bass">Bass Boost</option>
              <option value="rock">Rock</option>
              <option value="pop">Pop</option>
              <option value="jazz">Jazz</option>
              <option value="classical">Classical</option>
              <option value="vocal">Vocal</option>
              <option value="hires">Hi-Res V-Shape</option>
            </select>
          </div>
          <div id="rmEqSliders" style="display:grid;grid-template-columns:repeat(10,1fr);gap:4px;text-align:center;font-size:10px"></div>
        </div>
      </div>
    </div>
    <div class="card">
      <h2>
        <span>🎼 Music Library <span class="sub" id="rmCount">(0)</span></span>
        <span class="row" style="gap:6px">
          <button type="button" class="btn sec" style="padding:5px 10px;font-size:12px" id="rmAddDirBtn">📁 Folder</button>
          <button type="button" class="btn sec" style="padding:5px 10px;font-size:12px" id="rmAddBtn">+ Songs</button>
          <button class="btn danger" style="padding:5px 10px;font-size:12px" id="rmClrBtn">Clear</button>
        </span>
      </h2>
      <div class="row" style="gap:6px;margin-bottom:8px;flex-wrap:wrap">
        <button type="button" class="btn" style="padding:4px 10px;font-size:11px" id="rmTabAll">All</button>
        <button type="button" class="btn sec" style="padding:4px 10px;font-size:11px" id="rmTabAlbums">Albums</button>
        <button type="button" class="btn sec" style="padding:4px 10px;font-size:11px" id="rmTabFolders">Folders</button>
        <button type="button" class="btn sec" style="padding:4px 10px;font-size:11px" id="rmTabFormats">Formats</button>
        <button type="button" class="btn sec" style="padding:4px 10px;font-size:11px" id="rmTabFavs">♥ Favs</button>
        <select id="rmSort" style="margin-left:auto;padding:4px 8px;font-size:11px;border-radius:8px;background:var(--bg);color:var(--text);border:1px solid var(--border)">
          <option value="name">Sort: Name</option>
          <option value="folder">Sort: Folder</option>
          <option value="format">Sort: Format</option>
          <option value="size">Sort: Size</option>
        </select>
      </div>
      <div class="row" style="gap:6px;margin-bottom:8px">
        <input id="rmSearch" type="text" placeholder="🔍 Search tracks, albums, folders..." style="flex:1;padding:6px 10px;border-radius:8px;background:rgba(255,255,255,.05);color:var(--text);border:1px solid var(--border);font-size:12px">
        <button type="button" class="btn sec hidden" style="padding:5px 9px;font-size:11px" id="rmFolderBack">⬅ All Folders</button>
      </div>
      <div class="list" id="rmQueue" style="max-height:420px"></div>
    </div>
  </div>

  <div id="tab-tools" class="grid two hidden">
    <div class="card">
      <h2>
        <span>Plugins</span>
        <span class="row">
          <button class="btn danger" style="padding:5px 10px;font-size:12px" id="killGameBtn">Kill Game</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="restartUiBtn">Restart ShellUI</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="toolsRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="list" id="pluginList"></div>
    </div>
    <div class="card">
      <h2>
        <span>🌡️ Telemetry &amp; Safety</span>
        <span class="row">
          <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="setFanPreset(80)">Silent</button>
          <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="setFanPreset(72)">Balanced</button>
          <button class="btn sec" style="padding:4px 8px;font-size:11px" onclick="setFanPreset(62)">Cool</button>
        </span>
      </h2>
      <svg id="tempSvg" viewBox="0 0 300 54" style="width:100%;height:54px;background:var(--panel2);border:1px solid var(--border);border-radius:10px;margin-bottom:8px"></svg>
      <div class="sub" id="procMetaLine" style="margin-bottom:10px">Active Game: --</div>
      <div class="row" style="margin-bottom:10px">
        <button class="btn sec" style="font-size:11px" onclick="backupDb('usb')">🛡️ Backup DB→USB</button>
        <button class="btn sec" style="font-size:11px" onclick="backupDb('local')">🛡️ Backup DB→Local</button>
        <button class="btn sec" style="font-size:11px" onclick="restoreDb()">♻️ Restore DB</button>
        <button class="btn sec" style="font-size:11px" onclick="cleanTmp()">🧹 Clean Temp</button>
        <button class="btn sec" style="font-size:11px" onclick="syncClock()">🕒 Sync Clock</button>
        <button class="btn sec" style="font-size:11px" onclick="ejectDisc()">⏏️ Eject Disc</button>
        <button class="btn" style="font-size:11px" onclick="location.href='/api/system/diag_zip'">📦 Export Diag .zip</button>
      </div>
      <div class="row" style="margin-bottom:14px">
        <input id="notifyMsgInput" type="text" placeholder="Send PS5 on-screen notification..." style="padding:6px 10px;font-size:12px">
        <button class="btn sec" style="font-size:12px" id="notifySendBtn">🔔 Notify TV</button>
        <button class="btn danger" style="font-size:12px" id="shutdownStackBtn">⏻ Stop MaxHEN</button>
        <button class="btn danger" style="font-size:12px" id="emergencyRebootBtn">🔄 Emergency Clean Reboot</button>
        <button class="btn danger" style="font-size:12px" id="emergencyPoweroffBtn">⏻ Emergency Power Off</button>
      </div>
      <div id="elfDropZone" class="drop" style="padding:14px;margin-bottom:8px">
        ⚡ Drop any <b>.elf</b> / <b>.bin</b> payload here to upload &amp; inject immediately
        <input id="elfDropInput" type="file" accept=".elf,.bin" multiple class="hidden">
        <div id="elfDropProg" class="hidden" style="margin-top:8px">
          <div class="bar"><i id="elfDropBar"></i></div>
          <div class="sub" id="elfDropStat"></div>
        </div>
      </div>
      <div class="row" id="elfRecentList" style="margin-bottom:14px"></div>
      <h2>
        <span>⚡ LAN Speedtest &amp; 📋 Mounts</span>
        <span class="row">
          <a class="btn sec" style="padding:4px 8px;font-size:11px;text-decoration:none" href="/metrics" target="_blank">📡 /metrics</a>
          <button class="btn" style="padding:4px 9px;font-size:11px" id="spdBtn">Run Speedtest</button>
        </span>
      </h2>
      <div class="sub" id="spdRes" style="margin-bottom:8px">Idle — measures PS5 ↔ Browser throughput</div>
      <div class="list" id="mountsList" style="max-height:130px;margin-bottom:14px"></div>
      <h2>User Payloads (.elf)</h2>
      <div class="list" id="payloadList"></div>
      <h2 style="margin-top:16px">🏪 Payload Store (Latest GitHub Releases)</h2>
      <div class="row" style="margin-bottom:8px;flex-wrap:wrap">
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('ps5-payload-dev/ftpsrv','ftpsrv-ps5.elf')">ftpsrv</button>
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('ps5-payload-dev/klogsrv','klogsrv-ps5.elf')">klogsrv</button>
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('ps5-payload-dev/websrv','websrv-ps5.elf')">websrv</button>
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('ps5-payload-dev/shsrv','shsrv-ps5.elf')">shsrv</button>
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('ps5-payload-dev/elfldr','elfldr-ps5.elf')">elfldr</button>
        <button class="btn sec" style="font-size:11px" onclick="storeInstall('EchoStretch/kstuff-ng','kstuff.elf')">kstuff-ng</button>
      </div>
      <h2 style="margin-top:16px">SPRX Plugins</h2>
      <div class="list" id="sprxList"></div>
      <h2 style="margin-top:16px">🎮 Mobile Remote &amp; Quick Actions</h2>
      <div class="row" style="margin-bottom:12px;flex-wrap:wrap">
        <button class="btn sec" style="font-size:11px" onclick="remoteAudio('toggle')">⏯️ Play/Pause</button>
        <button class="btn sec" style="font-size:11px" onclick="remoteAudio('next')">⏭️ Next</button>
        <button class="btn sec" style="font-size:11px" onclick="remoteAudio('mute')">🔇 Mute</button>
        <button class="btn sec" style="font-size:11px" onclick="remoteKillGame()">🛑 Kill Game</button>
        <button class="btn sec" style="font-size:11px" onclick="remoteRestartShell()">🔄 Restart ShellUI</button>
        <button class="btn sec" style="font-size:11px" onclick="ejectDisc()">⏏️ Eject</button>
      </div>
      <h2>
        <span>💾 Storage Analyzer &amp; Benchmark</span>
        <span class="row">
          <button class="btn sec" style="padding:4px 8px;font-size:11px" id="storScanBtn">Analyze</button>
          <button class="btn sec" style="padding:4px 8px;font-size:11px" id="storCleanBtn">🧹 Clean Orphans</button>
          <button class="btn" style="padding:4px 8px;font-size:11px" id="storBenchBtn">⚡ Disk Bench</button>
        </span>
      </h2>
      <div class="sub" id="storBenchRes" style="margin-bottom:6px">Click Analyze to inspect free space &amp; orphan temp files</div>
      <div class="list" id="storList" style="max-height:140px;margin-bottom:14px"></div>
      <h2>🔗 LAN Console-to-Console Sync</h2>
      <div class="row" style="margin-bottom:8px;flex-wrap:wrap">
        <input id="peerIpInput" type="text" placeholder="Peer MaxHEN IP (e.g. 192.168.1.55)" style="max-width:210px">
        <button class="btn sec" style="font-size:11px" onclick="syncPeer('ping')">Ping Peer</button>
        <button class="btn sec" style="font-size:11px" onclick="syncPeer('cheats')">Sync Cheats</button>
        <button class="btn sec" style="font-size:11px" onclick="syncPeer('profiles')">Sync Profiles</button>
      </div>
      <div class="sub" id="peerStatus">Enter another PS4/PS5 IP running MaxHEN :9080</div>
    </div>
  </div>

  <div id="tab-logs" class="grid hidden">
    <div class="card">
      <h2>
        <span>Console &amp; Daemon Logs</span>
        <span class="row">
          <select id="logSel" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:5px 8px;border-radius:8px;font-size:12px"></select>
          <label class="row" style="gap:5px;font-size:12px"><input type="checkbox" id="logAuto"> Auto-refresh</label>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="logRefreshBtn">Refresh</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="logDlBtn">Download</button>
        </span>
      </h2>
      <div class="row" style="margin-bottom:8px">
        <input id="logFilter" type="text" placeholder="Filter log lines...">
      </div>
      <textarea id="logView" readonly style="width:100%;min-height:380px;background:#070b12;color:#cbd5e1;border:1px solid var(--border);border-radius:10px;padding:10px;font-family:monospace;font-size:11px"></textarea>
    </div>
    <div class="card">
      <h2>
        <span>⚡ Live Kernel Log (/dev/klog &amp; TCP :3232)</span>
        <span class="row">
          <select id="klogSevSel" style="background:#0b0f17;color:#eef2ff;border:1px solid var(--border);padding:4px 7px;border-radius:8px;font-size:11px">
            <option value="all">All Lines</option>
            <option value="err">Errors &amp; Panics</option>
            <option value="kstuff">kstuff</option>
            <option value="shell">ShellCore/UI</option>
          </select>
          <label class="row" style="gap:5px;font-size:12px"><input type="checkbox" id="klogTcpEn"> TCP :3232 Server</label>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="klogToggleBtn">Start Stream</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="klogClearBtn">Clear</button>
        </span>
      </h2>
      <textarea id="klogView" readonly style="width:100%;min-height:220px;background:#070b12;color:#a7f3d0;border:1px solid var(--border);border-radius:10px;padding:10px;font-family:monospace;font-size:11px;margin-bottom:14px"></textarea>
      <h2>
        <span>💥 Crash Blackbox Logs</span>
        <span class="row">
          <button class="btn sec" style="padding:4px 9px;font-size:11px" id="crashSnapBtn">📸 Snapshot Now</button>
          <button class="btn sec" style="padding:4px 9px;font-size:11px" id="crashRefBtn">Refresh</button>
        </span>
      </h2>
      <div class="list" id="crashList" style="max-height:140px"></div>
    </div>
  </div>

  <div id="tab-cfg" class="grid hidden">
    <div class="card">
      <h2>Live MaxHEN Settings (config.ini)</h2>
      <div class="switch">
        <span>Manual Fan Control</span>
        <input type="checkbox" id="cfgFanEn">
      </div>
      <div class="switch">
        <span>Auto Clean Power Off on Freeze</span>
        <input type="checkbox" id="cfgAutoPoweroffFreeze">
      </div>
      <div class="switch">
        <span>Fan Target Temp: <b id="fanVal">65</b>&deg;C</span>
        <input type="range" id="cfgFanTemp" min="45" max="85" value="65">
      </div>
      <div class="switch">
        <span>Dynamic Fan Curve</span>
        <input type="checkbox" id="cfgFanCurveEn">
      </div>
      <div class="row" style="margin-bottom:8px">
        <input id="cfgFanCurve" type="text" placeholder="55:75,65:68,75:60,82:52" style="font-family:monospace;font-size:12px">
      </div>
      <div class="switch"><span>In-Game Quick Menu (L1+R1+Options)</span><input type="checkbox" id="cfgQuickMenu"></div>
      <div class="switch"><span>Force 120Hz Output</span><input type="checkbox" id="cfg120"></div>
      <div class="switch"><span>Unlock HFR / VRR Attributes</span><input type="checkbox" id="cfgHfrVrr"></div>
      <div class="switch"><span>Display Title IDs on Home</span><input type="checkbox" id="cfgTids"></div>
      <div class="switch"><span>Game Monitor Overlay</span><input type="checkbox" id="cfgOverlay"></div>
      <div class="switch">
        <span>Overlay X Offset: <b id="ovXVal">0</b> px</span>
        <input type="range" id="cfgOvX" min="-300" max="300" step="5" value="0">
      </div>
      <div class="switch">
        <span>Overlay Y Offset: <b id="ovYVal">0</b> px</span>
        <input type="range" id="cfgOvY" min="-300" max="300" step="5" value="0">
      </div>
      <div style="margin:10px 0;padding:10px;border-radius:10px;background:var(--panel2);border:1px solid var(--border)">
        <div class="row" style="justify-content:space-between;margin-bottom:6px">
          <span class="sub">📺 TV Safe-Zone Preview (16:9)</span>
          <span class="row">
            <button type="button" class="btn sec" style="padding:3px 7px;font-size:11px" onclick="setOvPreset(-240,-140)">Top-Left</button>
            <button type="button" class="btn sec" style="padding:3px 7px;font-size:11px" onclick="setOvPreset(0,-140)">Top-Center</button>
            <button type="button" class="btn sec" style="padding:3px 7px;font-size:11px" onclick="setOvPreset(220,-140)">Top-Right</button>
          </span>
        </div>
        <div id="ovPreviewBox" style="position:relative;width:100%;max-width:320px;aspect-ratio:16/9;background:#050811;border:1px dashed var(--border);border-radius:8px;overflow:hidden">
          <div id="ovPreviewBadge" style="position:absolute;padding:3px 7px;border-radius:6px;background:rgba(56,189,248,.24);border:1px solid var(--accent);font-size:10px;font-weight:700;white-space:nowrap">FPS 60 • 62°C</div>
        </div>
      </div>
      <div class="switch"><span>App Jailbreak Listener</span><input type="checkbox" id="cfgAppJb"></div>
      <div style="margin:10px 0;padding:10px;border-radius:10px;background:var(--panel2);border:1px solid var(--border)">
        <div style="font-weight:700;font-size:13px;margin-bottom:6px">🎨 Overlay Customization</div>
        <div class="row" style="flex-wrap:wrap;gap:10px;margin-bottom:8px;font-size:12px">
          <label><input type="checkbox" id="cfgOvFps"> FPS</label>
          <label><input type="checkbox" id="cfgOvCpu"> CPU</label>
          <label><input type="checkbox" id="cfgOvGpu"> GPU/SoC</label>
          <label><input type="checkbox" id="cfgOvRam"> RAM</label>
          <label><input type="checkbox" id="cfgOvFan"> Fan %</label>
          <label><input type="checkbox" id="cfgOvIp"> IP</label>
          <label><input type="checkbox" id="cfgOvUptime"> Uptime</label>
          <label><input type="checkbox" id="cfgOvFahr"> °F</label>
          <label><input type="checkbox" id="cfgOvBg"> Background</label>
        </div>
        <div class="row" style="flex-wrap:wrap;gap:10px;align-items:center;font-size:12px">
          <label>Label <input type="color" id="cfgOvLblCol" value="#ff00ff"></label>
          <label>Value <input type="color" id="cfgOvValCol" value="#ffffff"></label>
          <label>BG <input type="color" id="cfgOvBgCol" value="#000000"></label>
          <label>Alpha <input type="range" id="cfgOvBgA" min="0" max="255" value="140" style="width:80px"></label>
          <label>Size <select id="cfgOvFont" style="width:auto"><option value="0">Small</option><option value="1">Medium</option><option value="2">Large</option></select></label>
          <label>Pos <select id="cfgOvPos" style="width:auto"><option value="0">Top</option><option value="2">Bottom</option></select></label>
          <label>Align <select id="cfgOvAlign" style="width:auto"><option value="0">Left</option><option value="1">Center</option><option value="2">Right</option></select></label>
        </div>
      </div>
      <div style="margin:10px 0;padding:10px;border-radius:10px;background:var(--panel2);border:1px solid var(--border)">
        <div style="font-weight:700;font-size:13px;margin-bottom:6px">🧰 Services &amp; QoL (PS4 &amp; PS5)</div>
        <div class="switch"><span>Auto-Delete Staged PKG After Install</span><input type="checkbox" id="cfgPkgDelAfter"></div>
        <div class="switch"><span>Auto-Close Disc Player</span><input type="checkbox" id="cfgDiscClose"></div>
        <div class="switch"><span>Auto-Eject Disc</span><input type="checkbox" id="cfgDiscEject"></div>
        <div class="switch"><span>Auto NTP Clock Sync</span><input type="checkbox" id="cfgNtpSync"></div>
        <div class="row" style="flex-wrap:wrap;gap:10px;margin-top:6px;font-size:12px">
          <label><input type="checkbox" id="cfgSvcBin"> binsrv (:9090)</label>
          <label><input type="checkbox" id="cfgSvcFtp"> ftpsrv (:2121)</label>
          <label><input type="checkbox" id="cfgSvcSh"> shsrv (:2323)</label>
          <label><input type="checkbox" id="cfgSvcGdb"> gdbsrv (:2159)</label>
          <label><input type="checkbox" id="cfgSvcRpc"> rpcsrv (:733)</label>
        </div>
      </div>
      <div style="margin:10px 0;padding:10px;border-radius:10px;background:var(--panel2);border:1px solid var(--border);font-size:11px;line-height:1.5;color:var(--muted)">
        <div style="font-weight:700;font-size:12px;color:var(--text);margin-bottom:4px">★ Credits &amp; Open-Source References</div>
        <div><b>MaxHEN (PS5 &amp; PS4)</b> by <b>Ezio/Ramesh</b></div>
        <div><b>Credits:</b> ItsJokerZz (nexHEN), LightningMods (etaHEN), SiSTRo (GoldHEN), John Tornblom, EchoStretch, Specter, Sleirsgoevy, earthonion, OSM (Master Odin), Flatz, qwertyoruiopz, fail0verflow, Kiwidog, ChendoChap, Drakmor, Buzzer-re, Znullptr, Al-Azif, BestPig, Sonic-Iso, zecoxao, SocraticBliss, Biorn1950, idc, Joonie, Vortex, red_prig, Kernel Panic, TheMagicalBlob, illusionyy, Bucanero &amp; community testers.</div>
        <div><b>References:</b> nexHEN, etaHEN (+ forks), OpenGoldHEN / GoldHEN, PS4-HEN, Orbis Toolbox, kstuff, NineS, OpenOrbis, PS4/PS5 Payload SDK, elfldr, MinHook, cJSON, TinyXML-2, psdevwiki.com.</div>
      </div>
      <div class="row" style="margin-top:14px;justify-content:space-between;flex-wrap:wrap">
        <div class="row">
          <button class="btn sec" id="updCheckBtn">🔄 Check MaxHEN Update</button>
          <span class="sub" id="updStatus"></span>
        </div>
        <button class="btn" id="saveCfgBtn">Save Settings</button>
      </div>
    </div>
    <div class="card">
      <h2>
        <span>Advanced config.ini Raw Editor</span>
        <span class="row">
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="rawCfgLoadBtn">Load</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="rawCfgDlBtn">Download Backup</button>
          <button class="btn" style="padding:5px 10px;font-size:12px" id="rawCfgSaveBtn">Save &amp; Reload</button>
        </span>
      </h2>
      <textarea id="rawCfgArea" style="width:100%;min-height:220px;padding:10px;font-family:monospace;font-size:12px"></textarea>
    </div>
  </div>

  <div id="tab-ui" class="grid hidden">
    <div class="card">
      <h2>🎨 Web UI Themes &amp; Appearance</h2>
      <div style="margin-bottom:14px">
        <div style="font-size:13px;font-weight:600;margin-bottom:6px">Select Theme</div>
        <div class="theme-grid" id="swatches">
          <div class="theme-card" data-t="cyan"><span class="theme-dot" style="background:linear-gradient(135deg,#38bdf8,#818cf8)"></span>Cyber Cyan</div>
          <div class="theme-card" data-t="ps5"><span class="theme-dot" style="background:linear-gradient(135deg,#0099ff,#60a5fa)"></span>PS5 Cobalt</div>
          <div class="theme-card" data-t="crimson"><span class="theme-dot" style="background:linear-gradient(135deg,#fb7185,#f43f5e)"></span>Crimson Neon</div>
          <div class="theme-card" data-t="emerald"><span class="theme-dot" style="background:linear-gradient(135deg,#34d399,#10b981)"></span>Emerald</div>
          <div class="theme-card" data-t="amber"><span class="theme-dot" style="background:linear-gradient(135deg,#fbbf24,#f97316)"></span>Sunset Amber</div>
          <div class="theme-card" data-t="violet"><span class="theme-dot" style="background:linear-gradient(135deg,#c084fc,#8b5cf6)"></span>Royal Violet</div>
          <div class="theme-card" data-t="light"><span class="theme-dot" style="background:linear-gradient(135deg,#e2e8f0,#0284c7)"></span>Light Frost</div>
        </div>
      </div>
      <div class="switch">
        <span>Card Density</span>
        <select id="densitySel" style="padding:6px 10px;border-radius:8px">
          <option value="comfortable">Comfortable</option>
          <option value="compact">Compact</option>
        </select>
      </div>
    </div>
  </div>
  <div id="tab-screen" class="grid hidden">
    <div class="card">
      <h2>
        <span>📺 Live Screen View <span class="sub">Latest PS5 Capture (No App Needed)</span></span>
        <span class="row">
          <select id="screenRateSel" style="padding:5px 8px;border-radius:8px;font-size:12px">
            <option value="1500">Auto (1.5s)</option>
            <option value="3000">Auto (3s)</option>
            <option value="0" selected>Manual</option>
          </select>
          <button class="btn" style="padding:5px 10px;font-size:12px" id="screenRefreshBtn">🔄 Refresh</button>
        </span>
      </h2>
      <div style="text-align:center;background:#050811;border-radius:12px;padding:10px;border:1px solid var(--border)">
        <img id="screenImg" src="" alt="Latest PS5 capture will appear here" style="max-width:100%;max-height:70vh;border-radius:8px">
      </div>
      <div class="row" style="margin-top:12px;justify-content:space-between">
        <span class="sub">📱 Scan QR on phone to open MaxHEN Studio:</span>
        <img src="/api/qr.png" alt="WebUI QR" style="width:72px;height:72px;border-radius:8px;background:#fff;padding:3px">
      </div>
    </div>
  </div>
  <div id="tab-media" class="grid hidden">
    <div class="card">
      <h2>
        <span>📸 PS5 Screenshots &amp; Captures <span class="sub" id="mediaCount"></span></span>
        <span class="row">
          <input id="mediaSearch" type="text" placeholder="Filter filename..." style="width:140px;padding:5px 9px;font-size:12px">
          <select id="mediaTypeSel" style="padding:5px 8px;border-radius:8px;font-size:12px">
            <option value="all">All</option>
            <option value="photo">🖼️ Photos</option>
            <option value="video">🎬 Videos</option>
          </select>
          <label class="row" style="gap:4px;font-size:12px"><input type="checkbox" id="mediaSelAll"> All</label>
          <button class="btn" style="padding:5px 10px;font-size:12px" id="mediaZipBtn" disabled>📦 Zip Selected</button>
          <button class="btn danger" style="padding:5px 10px;font-size:12px" id="mediaDelBtn" disabled>🗑️ Delete</button>
          <button class="btn sec" style="padding:5px 10px;font-size:12px" id="mediaRefreshBtn">Refresh</button>
        </span>
      </h2>
      <div class="mgrid" id="mediaGrid"></div>
    </div>
  </div>
</div>
<div class="toast" id="toast"></div>
<div id="imgModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.88);display:grid;place-items:center;z-index:80;padding:18px" onclick="if(event.target===this)closeMediaModal()">
  <div class="card" style="max-width:92vw;max-height:92vh;display:flex;flex-direction:column;gap:10px;padding:12px">
    <div class="row" style="justify-content:space-between">
      <span id="imgModalCap" class="sub" style="font-weight:600">--</span>
      <span class="row">
        <button class="btn sec" style="padding:4px 9px;font-size:12px" id="imgPrevBtn">◀ Prev</button>
        <button class="btn sec" style="padding:4px 9px;font-size:12px" id="imgNextBtn">▶ Next</button>
        <button class="btn" style="padding:4px 9px;font-size:12px" id="imgDlBtn">⬇️ Download</button>
        <button class="btn danger" style="padding:4px 9px;font-size:12px" id="imgDelBtn">🗑️</button>
        <button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="closeMediaModal()">✕</button>
      </span>
    </div>
    <img id="imgModalPic" style="max-width:88vw;max-height:76vh;border-radius:10px;object-fit:contain">
    <video id="imgModalVid" controls class="hidden" style="max-width:88vw;max-height:76vh;border-radius:10px;background:#000"></video>
    <audio id="imgModalAud" controls class="hidden" style="width:min(76vw,560px);margin:14px 0"></audio>
    <iframe id="imgModalFrame" class="hidden" style="width:82vw;height:74vh;border:0;border-radius:10px;background:#fff"></iframe>
    <pre id="imgModalTxt" class="hidden" style="width:82vw;max-height:74vh;overflow:auto;margin:0;padding:14px;border-radius:10px;background:#0b101b;color:#e5e7eb;font-size:12px;line-height:1.5;white-space:pre-wrap;word-break:break-word"></pre>
  </div>
</div>
<div id="qrModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.78);display:grid;place-items:center;z-index:84;padding:18px" onclick="if(event.target===this)this.classList.add('hidden')">
  <div class="card" style="max-width:340px;width:100%;text-align:center">
    <h2><span>📱 Mobile Quick Connect</span><button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="$('qrModal').classList.add('hidden')">✕</button></h2>
    <div id="qrBox" style="background:#fff;padding:12px;border-radius:12px;display:inline-block;margin:8px auto"></div>
    <div class="sub" id="qrUrlText" style="word-break:break-all;margin-top:6px"></div>
  </div>
</div>
<div id="hexModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.78);display:grid;place-items:center;z-index:86;padding:18px" onclick="if(event.target===this)this.classList.add('hidden')">
  <div class="card" style="max-width:780px;width:100%">
    <h2>
      <span id="hexTitle">🔍 Hex Viewer</span>
      <span class="row">
        <button class="btn sec" style="padding:4px 8px;font-size:11px" id="hexPrevBtn">◀ -4KB</button>
        <button class="btn sec" style="padding:4px 8px;font-size:11px" id="hexNextBtn">▶ +4KB</button>
        <input id="hexOffInput" type="text" placeholder="0x0" style="width:82px;padding:4px 7px;font-size:11px">
        <button class="btn sec" style="padding:4px 8px;font-size:11px" id="hexGoBtn">Go</button>
        <input id="hexFilterInput" type="text" placeholder="Filter..." style="width:95px;padding:4px 7px;font-size:11px">
        <button class="btn sec" style="padding:4px 8px;font-size:11px" id="hexDlBtn">⬇️</button>
        <button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="$('hexModal').classList.add('hidden')">✕</button>
      </span>
    </h2>
    <div class="sub" id="hexPageInfo" style="margin-bottom:6px"></div>
    <pre id="hexBody" style="background:#070b12;color:#cbd5e1;border:1px solid var(--border);border-radius:10px;padding:12px;font-size:11px;max-height:420px;overflow:auto;margin:0;white-space:pre"></pre>
  </div>
</div>
<div id="pkgModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.78);display:grid;place-items:center;z-index:85;padding:18px" onclick="if(event.target===this)this.classList.add('hidden')">
  <div class="card" style="max-width:520px;width:100%;animation:fadeSlideUp .18s ease">
    <h2><span>📦 PKG Preview</span><button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="$('pkgModal').classList.add('hidden')">✕</button></h2>
    <div class="row" style="align-items:flex-start;gap:14px;margin-bottom:12px">
      <img id="pkgPrevIcon" style="width:88px;height:88px;border-radius:12px;object-fit:cover;background:var(--panel2);border:1px solid var(--border)">
      <div style="flex:1;min-width:0">
        <div id="pkgPrevTitle" style="font-size:15px;font-weight:700;margin-bottom:4px">--</div>
        <div id="pkgPrevMeta" class="sub" style="line-height:1.6"></div>
      </div>
    </div>
    <div id="pkgPrevEntries" class="list" style="max-height:150px;margin-bottom:12px"></div>
    <div class="row" style="justify-content:flex-end">
      <button class="btn sec" onclick="$('pkgModal').classList.add('hidden')">Close</button>
      <button class="btn sec hidden" id="pkgPrevMountBtn">💿 Mount (ps4mount)</button>
      <button class="btn" id="pkgPrevInstallBtn">📦 Install on PS5</button>
    </div>
  </div>
</div>
<div id="artModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.78);display:grid;place-items:center;z-index:87;padding:18px" onclick="if(event.target===this)this.classList.add('hidden')">
  <div class="card" style="max-width:400px;width:100%">
    <h2><span id="artTitle">🎨 Game Art</span><button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="$('artModal').classList.add('hidden')">✕</button></h2>
    <div class="sub" style="margin-bottom:10px">Upload PNG to replace cover (icon0.png) or background (pic1.png). Originals are auto-backed up as .bak.</div>
    <div class="row" style="margin-bottom:10px">
      <select id="artKindSel" style="padding:6px 10px;border-radius:8px;flex:1">
        <option value="icon0">Cover Icon (icon0.png)</option>
        <option value="pic1">Background (pic1.png)</option>
      </select>
      <input id="artFileIn" type="file" accept="image/png" style="flex:2;font-size:12px">
    </div>
    <div class="row" style="justify-content:flex-end">
      <button class="btn" id="artSaveBtn">Upload &amp; Apply</button>
    </div>
  </div>
</div>
<div id="cmdModal" class="hidden" style="position:fixed;inset:0;background:rgba(0,0,0,.76);display:grid;place-items:center;z-index:90;padding:18px" onclick="if(event.target===this)this.classList.add('hidden')">
  <div class="card" style="max-width:460px;width:100%">
    <h2><span>⌘ Command Palette</span><button class="btn sec" style="padding:4px 9px;font-size:12px" onclick="$('cmdModal').classList.add('hidden')">✕</button></h2>
    <input id="cmdInput" type="text" placeholder="Type tab, game, or action (e.g. speedtest, cool, media)..." style="margin-bottom:10px">
    <div class="list" id="cmdList" style="max-height:260px"></div>
  </div>
</div>
<nav class="mob-bar" id="mobBar">
  <button data-mt="pkg" class="active"><span>📦</span>PKG</button>
  <button data-mt="fm"><span>📂</span>Files</button>
  <button data-mt="games"><span>🕹️</span>Games</button>
  <button data-mt="media"><span>📸</span>Media</button>
  <button data-mt="tools"><span>🔌</span>Tools</button>
</nav>
)HTML";

const char kIndexHtmlScript[] = R"HTML(<script>
const $=id=>document.getElementById(id);
const escHtml=s=>String(s||"").replace(/&/g,"&amp;").replace(/</g,"&lt;").replace(/>/g,"&gt;");
function toast(msg){const t=$("toast");t.textContent=msg;t.style.display="block";clearTimeout(t._tm);t._tm=setTimeout(()=>t.style.display="none",3500);}
function fmtBytes(b){if(!b)return"0 B";const u=["B","KB","MB","GB","TB"];const i=Math.min(u.length-1,Math.floor(Math.log(b)/Math.log(1024)));return(b/Math.pow(1024,i)).toFixed(i>1?2:0)+" "+u[i];}
function applyPrefs(){
  const th=localStorage.getItem("oh_theme")||"cyan";
  const dn=localStorage.getItem("oh_density")||"comfortable";
  document.documentElement.dataset.theme=th;
  document.documentElement.dataset.density=dn;
  $("densitySel").value=dn;
  $("quickTheme").value=th;
  document.querySelectorAll(".theme-card").forEach(s=>s.classList.toggle("active",s.dataset.t===th));
}
$("quickTheme").onchange=()=>{localStorage.setItem("oh_theme",$("quickTheme").value);applyPrefs();};
let screenTm=null;
function screenLoad(){$("screenImg").src="/api/screen/latest?t="+Date.now();}
$("screenRefreshBtn").onclick=screenLoad;
$("screenRateSel").onchange=()=>{
  if(screenTm){clearInterval(screenTm);screenTm=null;}
  const ms=Number($("screenRateSel").value)||0;
  if(ms>0){screenLoad();screenTm=setInterval(()=>{if(!$("tab-screen").classList.contains("hidden"))screenLoad();},ms);}
};
document.querySelectorAll(".tab").forEach(btn=>btn.onclick=()=>{
  document.querySelectorAll(".tab").forEach(b=>b.classList.toggle("active",b===btn));
  ["pkg","fm","bridge","games","saves","media","music","cheats","tools","logs","cfg","ui","screen","browser"].forEach(k=>$("tab-"+k).classList.toggle("hidden",btn.dataset.tab!==k));
  if(btn.dataset.tab==="screen")screenLoad();
  if(btn.dataset.tab==="saves")savesPageLoad();
  if(btn.dataset.tab==="browser")brRender();
  if(btn.dataset.tab==="bridge")brgPageInit();
  if(btn.dataset.tab==="fm"){
    fmLoad(0,fmPanes[0].cur);if(fmDual)fmLoad(1,fmPanes[1].cur);
    fetch("/api/fs/task").then(r=>r.json()).then(t=>{if(t.active)fmStartTaskPoll();}).catch(()=>{});
  }
  if(btn.dataset.tab==="games")gamesLoad();
  if(btn.dataset.tab==="media")mediaLoad();
  if(btn.dataset.tab==="cheats")cheatsLoad();
  if(btn.dataset.tab==="tools")toolsLoad();
  if(btn.dataset.tab==="logs")logsLoadList();
  if(btn.dataset.tab==="cfg")rawCfgLoad();
});
document.querySelectorAll(".theme-card").forEach(s=>s.onclick=()=>{const t=s.dataset.t;localStorage.setItem("oh_theme",t);applyPrefs();fetch("/api/hero-theme",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({accent:t})}).catch(()=>{});});
$("densitySel").onchange=()=>{localStorage.setItem("oh_density",$("densitySel").value);applyPrefs();};
$("cfgFanTemp").oninput=()=>$("fanVal").textContent=$("cfgFanTemp").value;
$("cfgOvX").oninput=()=>$("ovXVal").textContent=$("cfgOvX").value;
$("cfgOvY").oninput=()=>$("ovYVal").textContent=$("cfgOvY").value;

let chosenFile=null,bgWakeLock=null;
async function bgTransferStart(){
  try{if("wakeLock" in navigator&&!bgWakeLock)bgWakeLock=await navigator.wakeLock.request("screen");}catch{}
  try{if(typeof rmKeepAliveStart==="function")rmKeepAliveStart();}catch{}
}
function bgTransferStop(){
  try{if(bgWakeLock){bgWakeLock.release().catch(()=>{});bgWakeLock=null;}}catch{}
  try{if(typeof rmKeepAliveStop==="function"&&typeof rmIdx!=="undefined"&&(rmIdx<0||rmPaused))rmKeepAliveStop();}catch{}
}
$("dropZone").onclick=()=>$("fileInput").click();
$("fileInput").onchange=e=>{if(e.target.files[0]){chosenFile=e.target.files[0];$("uploadBtn").disabled=false;$("streamBtn").disabled=false;$("upStat").textContent="Selected: "+chosenFile.name+" ("+fmtBytes(chosenFile.size)+")";}};
$("dropZone").ondragover=e=>{e.preventDefault();$("dropZone").classList.add("over");};
$("dropZone").ondragleave=()=>$("dropZone").classList.remove("over");
$("dropZone").ondrop=e=>{e.preventDefault();$("dropZone").classList.remove("over");if(e.dataTransfer.files[0]){chosenFile=e.dataTransfer.files[0];$("uploadBtn").disabled=false;$("streamBtn").disabled=false;$("upStat").textContent="Selected: "+chosenFile.name+" ("+fmtBytes(chosenFile.size)+")";}};

let streamActiveId=null;
$("streamStopBtn").onclick=async()=>{
  const id=streamActiveId;streamActiveId=null;
  $("streamStopBtn").classList.add("hidden");$("streamBtn").disabled=!chosenFile;$("uploadBtn").disabled=!chosenFile;
  bgTransferStop();
  if(id)fetch("/api/pkg/stream_stop?id="+encodeURIComponent(id),{method:"POST"}).catch(()=>{});
  $("upStat").textContent="Stream stopped";
};
$("streamBtn").onclick=async()=>{
  if(!chosenFile)return;
  if(!chosenFile.name.toLowerCase().endsWith(".pkg"))return toast("Select a .pkg file");
  $("streamBtn").disabled=true;$("uploadBtn").disabled=true;$("streamStopBtn").classList.remove("hidden");
  bgTransferStart();
  const f=chosenFile,t0=Date.now();
  let streamed=0;
  try{
    let content_id="";
    try{
      const hdr=new Uint8Array(await f.slice(0x40,0x64).arrayBuffer());
      const cid=Array.from(hdr,b=>String.fromCharCode(b)).join("");
      if(/^[A-Za-z0-9_-]{36}$/.test(cid))content_id=cid;
    }catch{}
    const ir=await fetch("/api/pkg/stream_init",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({name:f.name,size:f.size,content_id})});
    const idata=await ir.json();
    if(!idata.ok||!idata.id){toast(idata.message||"Stream init failed");throw new Error("init");}
    const sid=idata.id;streamActiveId=sid;
    toast("Direct Stream Install started — keep tab open!");
    $("upStat").textContent="Waiting for PS5 installer...";
    const pump=async()=>{
      while(streamActiveId===sid){
        const nr=await fetch("/api/pkg/stream_next?id="+encodeURIComponent(sid));
        const nd=await nr.json();
        if(!nd.ok){if(nd.stopped)break;await new Promise(r=>setTimeout(r,200));continue;}
        if(nd.idle)continue;
        const blob=f.slice(nd.offset,nd.offset+nd.length);
        const dr=await fetch("/api/pkg/stream_data?id="+encodeURIComponent(sid)+"&req_id="+nd.req_id,{method:"POST",body:blob});
        if(!dr.ok)break;
        streamed+=nd.length;
        const pct=f.size>0?Math.min(100,(streamed*100/f.size)):0;
        const sec=Math.max(.1,(Date.now()-t0)/1000);
        $("upBar").style.width=pct.toFixed(1)+"%";
        $("upStat").textContent=`Streaming ${pct.toFixed(1)}% • ${fmtBytes(streamed)} / ${fmtBytes(f.size)} (${fmtBytes(streamed/sec)}/s) • 0 GB temp`;
      }
    };
    await Promise.all([pump(),pump()]);
  }catch(e){
    if(streamActiveId)toast("Direct stream ended");
  }
  streamActiveId=null;bgTransferStop();
  $("streamStopBtn").classList.add("hidden");$("streamBtn").disabled=!chosenFile;$("uploadBtn").disabled=!chosenFile;
};

$("uploadBtn").onclick=()=>{
  if(!chosenFile)return;
  const xhr=new XMLHttpRequest();
  const auto=$("autoInstall").checked?1:0;
  const dir=$("pkgTargetDir").value||"/data/MaxHEN/pkgs";
  const t0=Date.now();
  xhr.open("POST","/api/upload?name="+encodeURIComponent(chosenFile.name)+"&dir="+encodeURIComponent(dir)+"&install="+auto);
  xhr.upload.onprogress=e=>{
    if(e.lengthComputable){
      const pct=(e.loaded*100/e.total).toFixed(1);
      const sec=Math.max(.1,(Date.now()-t0)/1000);
      const spd=fmtBytes(e.loaded/sec)+"/s";
      $("upBar").style.width=pct+"%";
      $("upStat").textContent=`Uploading ${pct}% • ${fmtBytes(e.loaded)} / ${fmtBytes(e.total)} (${spd})`;
    }
  };
  xhr.onload=()=>{
    bgTransferStop();
    try{const r=JSON.parse(xhr.responseText);toast(r.message||(r.ok?"Done":"Failed"));}catch{toast("HTTP "+xhr.status);}
    $("upStat").textContent="Complete";refresh();
  };
  xhr.onerror=()=>{bgTransferStop();toast("Upload failed");$("upStat").textContent="Error";};
  $("uploadBtn").disabled=true;
  bgTransferStart();
  xhr.send(chosenFile);
};

$("urlBtn").onclick=async()=>{
  const url=$("urlInput").value.trim();
  if(!url)return toast("Enter an http:// PKG URL");
  $("urlBtn").disabled=true;
  try{
    const res=await fetch("/api/install-url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url,install:true})});
    const d=await res.json();toast(d.message||(d.ok?"Started":"Failed"));
    if(d.async){
      const tm=setInterval(async()=>{
        const tr=await fetch("/api/fs/task");const t=await tr.json();
        const pct=t.total_bytes>0?Math.min(100,(t.done_bytes*100/t.total_bytes)):(t.active?0:100);
        $("upBar").style.width=pct.toFixed(1)+"%";
        const spd=t.speed_bps>0?(" ("+fmtBytes(t.speed_bps)+"/s)"):"";
        $("upStat").textContent=t.active?(`URL Download ${pct.toFixed(1)}% • ${fmtBytes(t.done_bytes)}${t.total_bytes?" / "+fmtBytes(t.total_bytes):""}${spd}`):(t.ok?"Downloaded & install started!":(t.error||"Failed"));
        if(!t.active){clearInterval(tm);refresh();}
      },400);
    }else{refresh();}
  }catch{toast("Request failed");}
  $("urlBtn").disabled=false;
};

function hexToRgb(h){const v=parseInt((h||"#000000").replace("#",""),16)||0;return[(v>>16)&255,(v>>8)&255,v&255];}
function rgbToHex(r,g,b){return"#"+[r,g,b].map(x=>Math.max(0,Math.min(255,Number(x)||0)).toString(16).padStart(2,"0")).join("");}
$("saveCfgBtn").onclick=async()=>{
  const lc=hexToRgb($("cfgOvLblCol").value),vc=hexToRgb($("cfgOvValCol").value),bc=hexToRgb($("cfgOvBgCol").value);
  const body={
    enable_fan_speed:$("cfgFanEn").checked,
    auto_poweroff_on_freeze:$("cfgAutoPoweroffFreeze").checked,
    fan_threshold:Number($("cfgFanTemp").value),
    force_120hz:$("cfg120").checked,
    unlock_hfr_vrr:$("cfgHfrVrr").checked,
    display_tids:$("cfgTids").checked,
    overlay_enabled:$("cfgOverlay").checked,
    overlay_offset_x:Number($("cfgOvX").value),
    overlay_offset_y:Number($("cfgOvY").value),
    overlay_fps:$("cfgOvFps").checked,
    overlay_cpu:$("cfgOvCpu").checked,
    overlay_gpu:$("cfgOvGpu").checked,
    overlay_ram:$("cfgOvRam").checked,
    overlay_fan:$("cfgOvFan").checked,
    overlay_ip:$("cfgOvIp").checked,
    overlay_uptime:$("cfgOvUptime").checked,
    overlay_fahrenheit:$("cfgOvFahr").checked,
    overlay_background:$("cfgOvBg").checked,
    overlay_font_size:Number($("cfgOvFont").value),
    overlay_pos:Number($("cfgOvPos").value),
    overlay_align:Number($("cfgOvAlign").value),
    overlay_label_r:lc[0],overlay_label_g:lc[1],overlay_label_b:lc[2],
    overlay_value_r:vc[0],overlay_value_g:vc[1],overlay_value_b:vc[2],
    overlay_bg_r:bc[0],overlay_bg_g:bc[1],overlay_bg_b:bc[2],
    overlay_bg_a:Number($("cfgOvBgA").value),
    pkg_delete_after:$("cfgPkgDelAfter").checked,
    disc_close_player:$("cfgDiscClose").checked,
    disc_eject:$("cfgDiscEject").checked,
    ntp_auto_sync:$("cfgNtpSync").checked,
    svc_binsrv:$("cfgSvcBin").checked,
    svc_ftpsrv:$("cfgSvcFtp").checked,
    svc_shsrv:$("cfgSvcSh").checked,
    svc_gdbsrv:$("cfgSvcGdb").checked,
    svc_rpcsrv:$("cfgSvcRpc").checked,
    app_jailbreak_enabled:$("cfgAppJb").checked,
    fan_curve_enabled:$("cfgFanCurveEn").checked,
    fan_curve:$("cfgFanCurve").value.trim(),
    quick_menu_shortcut_opt:$("cfgQuickMenu").checked?1:0
  };
  const res=await fetch("/api/config",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(body)});
  const d=await res.json();toast(d.ok?"Settings saved":"Failed to save");refresh();
};

async function installPkg(path){
  const res=await fetch("/api/pkgs/install",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path})});
  const d=await res.json();toast(d.message||(d.ok?"Install started":"Install failed"));
  if(d.ok && $("pkgAutoDel") && $("pkgAutoDel").checked && path.startsWith("/data/MaxHEN/pkgs/")){
    setTimeout(async()=>{await fetch("/api/pkgs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path})});refresh();},1500);
  }
}
async function deletePkg(path){
  const res=await fetch("/api/pkgs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path})});
  const d=await res.json();toast(d.ok?"Deleted":"Delete failed");refresh();
}

const tempHist=[];
function renderTempSpark(){
  const svg=$("tempSvg");if(!svg||tempHist.length<2)return;
  const pts=tempHist.map((v,i)=>{
    const x=Math.round((i/(Math.max(1,tempHist.length-1)))*292)+4;
    const y=Math.max(4,Math.min(50,50-Math.round(((v-40)/55)*44)));
    return x+","+y;
  }).join(" ");
  svg.innerHTML=`<polyline fill="none" stroke="var(--accent)" stroke-width="2" points="${pts}"/>`;
}

async function refresh(){
  try{
    const res=await fetch("/api/info");const d=await res.json();
    const up=d.uptimeSec||0;const upStr=Math.floor(up/3600)+"h "+Math.floor((up%3600)/60)+"m";
    $("subInfo").textContent=`MaxHEN ${d.version} • FW ${d.fw} • Up ${upStr} • PID ${d.daemonPid||"--"}`;
    $("gameState").textContent=d.gameTid?(d.gameTid+(d.fpsValid?` • ${d.fps} FPS`:"")):"Home";
    $("procMetaLine").textContent=d.gameTid?`Active Game: ${d.gameTid} (PID ${d.gamePid})`:"Active Game: Home / None";
    $("tempState").textContent=(d.cpuTemp||d.socTemp)?`${d.cpuTemp}°C / ${d.socTemp}°C`:"--";
    if(d.cpuTemp){tempHist.push(d.cpuTemp);if(tempHist.length>30)tempHist.shift();renderTempSpark();}
    window._ps4mActive=!!d.ps4mountActive;
    $("ps4mPill").classList.toggle("hidden",!d.ps4mountActive);
    if(d.ps4mountActive)$("ps4mPill").href="http://"+location.hostname+":8770/";
    $("pldMgrPill").classList.toggle("hidden",!d.pldMgrActive);
    if(d.pldMgrActive)$("pldMgrPill").href="http://"+location.hostname+":8084/";
    $("cheatRunPill").classList.toggle("hidden",!d.cheatRunnerActive);
    if(d.cheatRunnerActive)$("cheatRunPill").href="http://"+location.hostname+":9999/";
    $("freeSpace").textContent=fmtBytes(d.diskFree);
    $("bridgeState").textContent=d.shelluiConnected?"Ready":"Offline";
    const used=Math.max(0,d.diskTotal-d.diskFree);
    const pct=d.diskTotal?Math.round(used*100/d.diskTotal):0;
    $("diskBar").style.width=pct+"%";
    $("diskLabel").textContent=`/data: ${fmtBytes(used)} used / ${fmtBytes(d.diskTotal)} total`;
    const sb=[];
    if(d.userTotal)sb.push(`/user: ${fmtBytes(d.userFree)} free`);
    if(d.usbTotal)sb.push(`USB: ${fmtBytes(d.usbFree)} free`);
    $("storageBreakdown").textContent=sb.join(" • ");
    $("cfgFanEn").checked=!!d.cfg.enable_fan_speed;
    if($("cfgAutoPoweroffFreeze"))$("cfgAutoPoweroffFreeze").checked=(d.autoPoweroffOnFreeze!==false);
    $("cfgFanTemp").value=d.cfg.fan_threshold||65;
    $("fanVal").textContent=$("cfgFanTemp").value;
    $("cfg120").checked=!!d.cfg.force_120hz;
    $("cfgHfrVrr").checked=!!d.cfg.unlock_hfr_vrr;
    $("cfgTids").checked=!!d.cfg.display_tids;
    $("cfgOverlay").checked=!!d.cfg.overlay_enabled;
    $("cfgOvX").value=d.cfg.overlay_offset_x||0;$("ovXVal").textContent=$("cfgOvX").value;
    $("cfgOvY").value=d.cfg.overlay_offset_y||0;$("ovYVal").textContent=$("cfgOvY").value;
    $("cfgAppJb").checked=!!d.cfg.app_jailbreak_enabled;
    $("cfgFanCurveEn").checked=!!d.cfg.fan_curve_enabled;
    if(!$("cfgFanCurve").matches(":focus"))$("cfgFanCurve").value=d.cfg.fan_curve||"55:75,65:68,75:60,82:52";
    $("cfgQuickMenu").checked=!!d.cfg.quick_menu_shortcut_opt;
    $("cfgOvFps").checked=!!d.cfg.overlay_fps;
    $("cfgOvCpu").checked=!!d.cfg.overlay_cpu;
    $("cfgOvGpu").checked=!!d.cfg.overlay_gpu;
    $("cfgOvRam").checked=!!d.cfg.overlay_ram;
    $("cfgOvFan").checked=!!d.cfg.overlay_fan;
    $("cfgOvIp").checked=!!d.cfg.overlay_ip;
    $("cfgOvUptime").checked=!!d.cfg.overlay_uptime;
    $("cfgOvFahr").checked=!!d.cfg.overlay_fahrenheit;
    $("cfgOvBg").checked=!!d.cfg.overlay_background;
    $("cfgOvFont").value=String(d.cfg.overlay_font_size??1);
    $("cfgOvPos").value=String((d.cfg.overlay_pos??0)>=2?2:0);
    $("cfgOvAlign").value=String(d.cfg.overlay_align??1);
    $("cfgOvLblCol").value=rgbToHex(d.cfg.overlay_label_r??255,d.cfg.overlay_label_g??0,d.cfg.overlay_label_b??255);
    $("cfgOvValCol").value=rgbToHex(d.cfg.overlay_value_r??255,d.cfg.overlay_value_g??255,d.cfg.overlay_value_b??255);
    $("cfgOvBgCol").value=rgbToHex(d.cfg.overlay_bg_r??0,d.cfg.overlay_bg_g??0,d.cfg.overlay_bg_b??0);
    $("cfgOvBgA").value=d.cfg.overlay_bg_a??140;
    $("cfgPkgDelAfter").checked=!!d.cfg.pkg_delete_after;
    $("cfgDiscClose").checked=!!d.cfg.disc_close_player;
    $("cfgDiscEject").checked=!!d.cfg.disc_eject;
    $("cfgNtpSync").checked=!!d.cfg.ntp_auto_sync;
    $("cfgSvcBin").checked=d.cfg.svc_binsrv!==false;
    $("cfgSvcFtp").checked=d.cfg.svc_ftpsrv!==false;
    $("cfgSvcSh").checked=!!d.cfg.svc_shsrv;
    $("cfgSvcGdb").checked=!!d.cfg.svc_gdbsrv;
    $("cfgSvcRpc").checked=!!d.cfg.svc_rpcsrv;
    $("klogTcpEn").checked=!!d.cfg.klog_server_enabled;
    const list=$("pkgList");list.innerHTML="";
    pkgSel.clear();$("pkgInstallSelBtn").disabled=true;
    fetch("/api/fs/list?path=%2Fdata").then(r=>r.json()).then(fd=>{
      const sel=$("pkgTargetDir"),prev=sel.value;
      sel.innerHTML='<option value="/data/MaxHEN/pkgs">/data/MaxHEN/pkgs</option>';
      for(const rt of (fd.root_info||[])){
        if(rt.path.startsWith("/mnt/usb")||rt.path.startsWith("/mnt/ext")){
          const opt=document.createElement("option");opt.value=rt.path;
          opt.textContent=rt.path+" ("+fmtBytes(rt.free_bytes)+" free)";
          sel.appendChild(opt);
        }
      }
      if([...sel.options].some(o=>o.value===prev))sel.value=prev;
    }).catch(()=>{});
    if(!d.pkgs.length){list.innerHTML='<div class="sub">No staged .pkg files in /data/MaxHEN/pkgs</div>';return;}
    for(const p of d.pkgs){
      const el=document.createElement("div");el.className="item";
      const chk=document.createElement("input");chk.type="checkbox";
      chk.onchange=()=>{if(chk.checked)pkgSel.add(p.path);else pkgSel.delete(p.path);$("pkgInstallSelBtn").disabled=pkgSel.size===0;};
      const info=document.createElement("div");info.style.flex="1";
      const nm=document.createElement("div");nm.className="name";nm.textContent=p.name;
      const mt=document.createElement("div");mt.className="meta";mt.textContent=fmtBytes(p.size)+" • "+p.path;
      info.append(nm,mt);
      const act=document.createElement("div");act.className="row";
      const pb=document.createElement("button");pb.className="btn sec";pb.style.cssText="padding:7px 10px;font-size:12px";pb.textContent="👁️";pb.title="Preview PKG";pb.onclick=()=>pkgPreview(p.path);
      const ib=document.createElement("button");ib.className="btn";ib.style.cssText="padding:7px 11px;font-size:12px";ib.textContent="Install";ib.onclick=()=>installPkg(p.path);
      const db=document.createElement("button");db.className="btn danger";db.style.cssText="padding:7px 11px;font-size:12px";db.textContent="Del";db.onclick=()=>deletePkg(p.path);
      act.append(pb,ib,db);el.append(chk,info,act);
      list.appendChild(el);
    }
  }catch(e){$("bridgeState").textContent="Err";}
}
const pkgSel=new Set();
$("pkgInstallSelBtn").onclick=async()=>{
  const arr=Array.from(pkgSel);if(!arr.length)return;
  for(const p of arr){await installPkg(p);await new Promise(r=>setTimeout(r,400));}
  toast("Queued "+arr.length+" PKG(s)");
};
$("refreshBtn").onclick=refresh;

const fmPanes=[{cur:"/data",entries:[],sel:new Set()},{cur:"/mnt/usb0",entries:[],sel:new Set()}];
let fmActive=0,fmDual=false,fmClip=null,fmEditTarget="",fmRootsInfo=[],fmPollTm=null;
function fmJoin(d,n){if(d.endsWith(":/"))return d+n;return d==="/"?"/"+n:d+"/"+n;}
function isNtfsPath(p){return /^ntfs[0-9]+:\//.test(p||"");}
function parseNtfsPath(p){const i=p.indexOf(":/");return{vol:p.slice(0,i),sub:p.slice(i+1)||"/"};}
function fmSetActive(p){
  fmActive=p;
  $("fmPane0").classList.toggle("active",p===0);
  $("fmPane1").classList.toggle("active",p===1);
  fmUpdateToolbar();
}
function fmSorted(entries){
  const mode=$("fmSort").value||"az";
  const arr=entries.slice();
  arr.sort((a,b)=>{
    if(a.dir!==b.dir)return a.dir?-1:1;
    if(mode==="za")return b.name.localeCompare(a.name);
    if(mode==="szd")return b.size-a.size||a.name.localeCompare(b.name);
    if(mode==="sza")return a.size-b.size||a.name.localeCompare(b.name);
    return a.name.localeCompare(b.name);
  });
  return arr;
}
function fmUpdateToolbar(){
  const pn=fmPanes[fmActive];
  const n=pn.sel.size;
  $("fmCopySelBtn").disabled=n===0;
  $("fmCutSelBtn").disabled=n===0;
  $("fmDelSelBtn").disabled=n===0;
  const selPkgs=Array.from(pn.sel).filter(x=>x.toLowerCase().endsWith(".pkg"));
  $("fmInstallPkgsBtn").classList.toggle("hidden",selPkgs.length===0);
  $("fmCopyOtherBtn").disabled=n===0||!fmDual;
  $("fmMoveOtherBtn").disabled=n===0||!fmDual;
  $("fmPasteBtn").disabled=!fmClip||!fmClip.items.length;
  const vis=pn.entries.filter(e=>{
    const q=($("fmSearch"+fmActive).value||"").toLowerCase();
    return !q||e.name.toLowerCase().includes(q);
  });
  $("fmSelAll").checked=vis.length>0&&vis.every(e=>pn.sel.has(e.name));
}
function fmIcon(e){
  if(e.dir)return"📁 ";
  const n=e.name.toLowerCase();
  if(n.endsWith(".pkg"))return"📦 ";
  if(/\.(ini|json|xml|cfg|yaml|yml)$/.test(n))return"⚙️ ";
  if(/\.(txt|log|md|sh)$/.test(n))return"📝 ";
  if(/\.(elf|prx|sprx|bin)$/.test(n))return"🧩 ";
  if(/\.(zip|7z|rar|tar|gz)$/.test(n))return"🗜️ ";
  if(/\.(png|jpg|jpeg|dds|webp)$/.test(n))return"🖼️ ";
  return"📄 ";
}
function fmRenderCrumbs(p){
  const box=$("fmCrumbs"+p);box.innerHTML="";
  const cur=fmPanes[p].cur||"/";
  const addC=(txt,target)=>{
    const b=document.createElement("button");b.className="crumb";b.textContent=txt;
    b.onclick=ev=>{ev.stopPropagation();fmSetActive(p);fmLoad(p,target);};
    box.appendChild(b);
  };
  addC("🏠 /","/");
  if(cur!=="/"){
    const parts=cur.split("/").filter(Boolean);
    let acc="";
    for(const seg of parts){
      acc+="/"+seg;
      const sep=document.createElement("span");sep.className="crumb-sep";sep.textContent="›";
      box.appendChild(sep);
      addC(seg,acc);
    }
  }
}
function fmRenderRoots(){
  const rb=$("fmRoots");rb.innerHTML="";
  const cur=fmPanes[fmActive].cur;
  for(const rt of fmRootsInfo){
    const b=document.createElement("button");
    const isUsb=rt.path.startsWith("/mnt/usb");
    const isExt=rt.path.startsWith("/mnt/ext");
    b.className="chip"+((isUsb||isExt)?" usb":"")+(cur===rt.path?" cur":"");
    const ico=isUsb?"🔌 ":isExt?"💿 ":rt.path==="/data"||rt.path==="/data/MaxHEN"?"💾 ":rt.path==="/user"?"🗂️ ":"🖥️ ";
    const freeTxt=rt.total_bytes?(" • "+fmtBytes(rt.free_bytes)+" free"):"";
    b.textContent=ico+rt.label+freeTxt;
    b.onclick=()=>fmLoad(fmActive,rt.path);
    rb.appendChild(b);
  }
}
function closeMediaModal(){
  const v=$("imgModalVid"),a=$("imgModalAud"),f=$("imgModalFrame");
  if(v){v.pause();v.removeAttribute("src");v.load();}
  if(a){a.pause();a.removeAttribute("src");a.load();}
  if(f)f.src="about:blank";
  $("imgModal").classList.add("hidden");
}
)HTML";

const char kIndexHtmlScript1b[] = R"HTML(
function fmMediaKind(name){
  const n=(name||"").toLowerCase();
  if(/\.(png|jpe?g|webp|gif|bmp|svg|ico|avif)$/.test(n))return "image";
  if(/\.(mp4|webm|mkv|mov|m4v|avi|ogv)$/.test(n))return "video";
  if(/\.(mp3|wav|ogg|flac|m4a|aac|opus)$/.test(n))return "audio";
  if(/\.pdf$/.test(n))return "pdf";
  if(/\.(txt|log|json|ini|xml|cfg|conf|sh|md|ya?ml|csv|js|css|html?|c|cpp|h|hpp|py|sfo)$/.test(n))return "text";
  return "";
}
function fmHideModalViews(){
  const v=$("imgModalVid"),a=$("imgModalAud");
  v.pause();v.classList.add("hidden");
  a.pause();a.classList.add("hidden");
  $("imgModalPic").classList.add("hidden");
  $("imgModalFrame").classList.add("hidden");
  $("imgModalTxt").classList.add("hidden");
}
async function fmPreviewList(items,idx,p){
  if(idx<0||idx>=items.length)return;
  const it=items[idx],kind=fmMediaKind(it.name);
  if(!kind)return;
  const url="/api/fs/download?path="+encodeURIComponent(it.full)+"&inline=1";
  fmHideModalViews();
  $("imgModalCap").textContent=`${it.name} (${fmtBytes(it.size)}) • ${idx+1}/${items.length}`;
  $("imgPrevBtn").disabled=idx<=0;$("imgNextBtn").disabled=idx>=items.length-1;
  $("imgPrevBtn").onclick=()=>fmPreviewList(items,idx-1,p);
  $("imgNextBtn").onclick=()=>fmPreviewList(items,idx+1,p);
  $("imgDlBtn").onclick=()=>location.href="/api/fs/download?path="+encodeURIComponent(it.full);
  $("imgDelBtn").onclick=async()=>{
    if(!confirm("Delete "+it.name+"?"))return;
    const r=await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:it.full})});
    const d=await r.json();if(!d.ok)return toast(d.message||"Delete failed");
    closeMediaModal();fmLoad(p,fmPanes[p].cur);
  };
  if(kind==="image"){
    $("imgModalPic").classList.remove("hidden");$("imgModalPic").src=url;
  }else if(kind==="video"){
    $("imgModalVid").classList.remove("hidden");$("imgModalVid").src=url;$("imgModalVid").play().catch(()=>{});
  }else if(kind==="audio"){
    $("imgModalAud").classList.remove("hidden");$("imgModalAud").src=url;$("imgModalAud").play().catch(()=>{});
  }else if(kind==="pdf"){
    $("imgModalFrame").classList.remove("hidden");$("imgModalFrame").src=url;
  }else if(kind==="text"){
    $("imgModalTxt").classList.remove("hidden");
    if(it.size>2097152){$("imgModalTxt").textContent="File too large for inline text preview (>2 MB). Use Hex preview or Download.";}
    else{
      $("imgModalTxt").textContent="Loading...";
      try{const r=await fetch(url);$("imgModalTxt").textContent=await r.text();}
      catch(_){$("imgModalTxt").textContent="Failed to load text preview.";}
    }
  }
  $("imgModal").classList.remove("hidden");
}
function fmRender(p){
  fmRenderCrumbs(p);
  const pn=fmPanes[p];
  const q=($("fmSearch"+p).value||"").toLowerCase();
  const list=$("fmList"+p);list.innerHTML="";
  const filtered=fmSorted(pn.entries).filter(e=>!q||e.name.toLowerCase().includes(q));
  if(!filtered.length){list.innerHTML='<div class="sub" style="padding:14px;text-align:center">Empty folder — drop files here to upload</div>';fmUpdateToolbar();return;}
  const previewables=filtered.filter(e=>!e.dir&&fmMediaKind(e.name)!=="").map(e=>({name:e.name,size:e.size,full:fmJoin(pn.cur,e.name)}));
  for(const e of filtered){
    const full=fmJoin(pn.cur,e.name);
    const kind=!e.dir?fmMediaKind(e.name):"";
    const pIdx=kind?previewables.findIndex(x=>x.full===full):-1;
    const el=document.createElement("div");
    el.className="item"+(pn.sel.has(e.name)?" sel":"");
    const chk=document.createElement("input");
    chk.type="checkbox";chk.checked=pn.sel.has(e.name);
    chk.onclick=ev=>{
      ev.stopPropagation();fmSetActive(p);
      if(chk.checked)pn.sel.add(e.name);else pn.sel.delete(e.name);
      el.classList.toggle("sel",chk.checked);fmUpdateToolbar();
    };
    const left=document.createElement("div");left.style.cssText="flex:1;min-width:0;cursor:"+((e.dir||kind)?"pointer":"default");
    const nm=document.createElement("div");nm.className="name";nm.textContent=fmIcon(e)+e.name;
    const mt=document.createElement("div");mt.className="meta";mt.textContent=e.dir?"Folder":fmtBytes(e.size);
    left.append(nm,mt);
    if(e.dir)left.onclick=()=>{fmSetActive(p);fmLoad(p,full);};
    else if(kind)left.onclick=()=>{fmSetActive(p);fmPreviewList(previewables,pIdx,p);};
    else left.onclick=()=>fmSetActive(p);
    const act=document.createElement("div");act.className="row";
    const mkBtn=(txt,cls,title,fn)=>{const b=document.createElement("button");b.className=cls;b.style.cssText="padding:5px 8px;font-size:11px";b.textContent=txt;b.title=title;b.onclick=ev=>{ev.stopPropagation();fmSetActive(p);fn();};return b;};
    if(bridgePeerIp&&p===0){
      act.appendChild(mkBtn("🌉 → Peer","btn","Send directly to peer console",()=>bridgePush(full,e.dir)));
    }
    if(bridgePeerIp&&p===1){
      act.appendChild(mkBtn("🌉 ← Pull","btn","Pull directly to this console",()=>bridgePull(full,e.dir)));
      if(!e.dir && e.name.toLowerCase().endsWith(".pkg")){
        act.appendChild(mkBtn("📦 Install","btn sec","Install PKG directly from peer",async()=>{
          const u="http://"+bridgePeerIp+":9080/api/fs/download?path="+encodeURIComponent(full);
          const r=await fetch("/api/install-url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:u,install:true})});
          const d=await r.json();toast(d.message||(d.ok?"Installing from peer...":"Failed"));
        }));
      }
      if(!e.dir)act.appendChild(mkBtn("⬇️","btn sec","Download from peer",()=>location.href="http://"+bridgePeerIp+":9080/api/fs/download?path="+encodeURIComponent(full)));
      el.append(chk,left,act);list.appendChild(el);continue;
    }
    if(!e.dir && e.name.toLowerCase().endsWith(".pkg")){
      if(isNtfsPath(full)){
        act.appendChild(mkBtn("📦 Install","btn","Install PKG from NTFS to internal",async()=>{
          const np=parseNtfsPath(full);
          const r=await fetch("/api/ntfs/install",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({vol:np.vol,path:np.sub})});
          const d=await r.json();toast(d.message||(d.ok?"Installing PKG from NTFS...":"Install failed"));
        }));
      }else{
        act.appendChild(mkBtn("👁️","btn sec","Preview PKG metadata & icon",()=>pkgPreview(full)));
        act.appendChild(mkBtn("📦 Install","btn","Install PKG on PS5",()=>installPkg(full)));
      }
    }
    if(!e.dir && /\.(elf|bin)$/i.test(e.name)){
      act.appendChild(mkBtn("⚡","btn","Inject ELF/BIN payload",async()=>{
        if(!confirm("Inject payload "+e.name+"?"))return;
        const r=await fetch("/api/tools/payload",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:full})});
        const d=await r.json();toast(d.message||(d.ok?"Injected":"Inject failed"));
      }));
    }
    if(!e.dir && /\.(json|mc4|shn|zip)$/i.test(e.name)){
      act.appendChild(mkBtn("🎮","btn sec","Import to Cheats",async()=>{
        const r=await fetch("/api/cheats/import_file",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:full})});
        const d=await r.json();toast(d.ok?("Imported to cheats"+(d.extracted?" ("+d.extracted+")":"")):(d.message||"Import failed"));
      }));
    }
    if(!e.dir && e.name.toLowerCase().endsWith(".zip"))act.appendChild(mkBtn("📦 Unzip","btn sec","Extract ZIP here",async()=>{
      const dest=fmJoin(pn.cur,e.name.slice(0,-4));
      const r=await fetch("/api/fs/unzip",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:full,dest})});
      const d=await r.json();if(!d.ok)return toast(d.message||"Unzip failed");
      fmStartTaskPoll();
    }));
    act.appendChild(mkBtn("🗜️","btn sec","Compress to .zip",async()=>{
      const r=await fetch("/api/fs/zip",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:full,dest:full+".zip"})});
      const d=await r.json();if(!d.ok)return toast(d.message||"Zip failed");
      fmStartTaskPoll();
    }));
    act.appendChild(mkBtn("ℹ️","btn sec","Properties & SHA-256",async()=>{
      const wantSha=!e.dir&&confirm("Calculate SHA-256 checksum for "+e.name+"?\n(Click Cancel for quick size/info only)");
      if(wantSha)toast("Hashing "+e.name+"...");
      const r=await fetch("/api/fs/info?path="+encodeURIComponent(full)+(wantSha?"&sha256=1":""));
      const d=await r.json();if(!d.ok)return toast("Info failed");
      alert(e.name+"\nPath: "+d.path+"\nSize: "+fmtBytes(d.size)+" ("+d.size+" B)\nFiles: "+d.files+"\nMode: "+d.mode+(d.sha256?"\nSHA-256: "+d.sha256:""));
    }));
    if(!e.dir){
      if(kind==="video"||kind==="audio")act.appendChild(mkBtn("▶️ Play","btn","Stream & play without downloading",()=>fmPreviewList(previewables,pIdx,p)));
      else if(kind)act.appendChild(mkBtn("👁️ View","btn sec","Preview inline without downloading",()=>fmPreviewList(previewables,pIdx,p)));
      act.appendChild(mkBtn("🔍","btn sec","Hex preview (first 4 KB)",()=>openHex(full,e.name)));
      act.appendChild(mkBtn("⬇️","btn sec","Download",()=>{
        if(isNtfsPath(full)){const np=parseNtfsPath(full);location.href="/api/ntfs/stream?vol="+encodeURIComponent(np.vol)+"&path="+encodeURIComponent(np.sub)+"&dl=1";}
        else location.href="/api/fs/download?path="+encodeURIComponent(full);
      }));
      if(e.size<=524288)act.appendChild(mkBtn("📝","btn sec","Edit text",()=>fmOpenEdit(full)));
    }
    act.appendChild(mkBtn("📋","btn sec","Copy",()=>fmSetClip("copy",pn.cur,[e.name])));
    act.appendChild(mkBtn("✂️","btn sec","Move (Cut)",()=>fmSetClip("move",pn.cur,[e.name])));
    act.appendChild(mkBtn("✏️","btn sec","Rename",async()=>{
      const nn=prompt("Rename to:",e.name);if(!nn||nn===e.name)return;
      const ov=$("fmOverwrite").checked;
      let r=await fetch("/api/fs/rename",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({from:full,to:fmJoin(pn.cur,nn),overwrite:ov})});
      if(r.status===409&&confirm(nn+" already exists. Override it?")){
        r=await fetch("/api/fs/rename",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({from:full,to:fmJoin(pn.cur,nn),overwrite:true})});
      }
      const d=await r.json();toast(d.ok?"Renamed":(d.message||"Rename failed"));fmLoad(p,pn.cur);
    }));
    act.appendChild(mkBtn("🗑️","btn danger","Delete",async()=>{
      if(!confirm("Delete "+e.name+"?"))return;
      if(isNtfsPath(full)){
        const np=parseNtfsPath(full);
        const r=await fetch("/api/ntfs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({vol:np.vol,path:np.sub})});
        const d=await r.json();toast(d.ok?"Deleted from NTFS":(d.message||"Delete failed"));fmLoad(p,pn.cur);return;
      }
      const r=await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:full})});
      const d=await r.json();toast(d.ok?"Deleted":(d.message||"Delete failed"));fmLoad(p,pn.cur);
    }));
    el.append(chk,left,act);list.appendChild(el);
  }
  fmUpdateToolbar();
}
async function fmLoad(p,path){
  const url=(p===1&&bridgePeerIp)
    ?("/api/bridge/list?ip="+encodeURIComponent(bridgePeerIp)+"&path="+encodeURIComponent(path))
    :("/api/fs/list?path="+encodeURIComponent(path));
  const res=await fetch(url);
  const d=await res.json();
  if(!d.ok){
    if(p===1&&path==="/mnt/usb0"){
      const fallback=(d.roots&&d.roots.find(x=>x.startsWith("/mnt/usb")))||"/data";
      if(fallback!==path)return fmLoad(p,fallback);
    }
    toast(d.message||"Cannot open "+path);return;
  }
  fmPanes[p].cur=d.path;fmPanes[p].entries=d.entries||[];fmPanes[p].sel.clear();
  $("fmPath"+p).value=d.path;
  const dirs=fmPanes[p].entries.filter(x=>x.dir).length;
  const files=fmPanes[p].entries.length-dirs;
  const sp=d.total_bytes?(" • Free "+fmtBytes(d.free_bytes)+" / "+fmtBytes(d.total_bytes)):"";
  $("fmDisk"+p).textContent=((p===1&&bridgePeerIp)?("🌉 "+bridgePeerIp+" • "):"")+dirs+" folders, "+files+" files"+sp;
  if(p===1&&bridgePeerIp){
    const br=$("bridgeRoots1");br.classList.remove("hidden");br.innerHTML="";
    for(const r of (d.root_info||[])){
      const b=document.createElement("button");b.className="btn sec";b.style.cssText="padding:3px 8px;font-size:11px";
      b.textContent="🌉 "+r.path;b.onclick=()=>fmLoad(1,r.path);br.appendChild(b);
    }
  }else{
    fmRootsInfo=d.root_info||[];
    fmRenderRoots();
  }
  fmRender(p);
}
function fmSetClip(mode,dir,names){
  fmClip={mode,items:names.map(n=>({from:fmJoin(dir,n),name:n}))};
  $("fmClipStat").textContent=(mode==="move"?"Cut ":"Copied ")+names.length+" item(s)";
  fmUpdateToolbar();
}
async function fmRunBatch(op,items,conflict){
  const body={op,conflict:conflict||($("fmOverwrite").checked?"overwrite":"ask"),items};
  let r=await fetch("/api/fs/batch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(body)});
  let d=await r.json();
  if(r.status===409&&d.exists){
    const sample=(d.conflicts||[]).slice(0,5).join(", ");
    if(!confirm((d.conflicts||[]).length+" item(s) already exist ("+sample+").\nClick OK to OVERWRITE existing files, or Cancel to abort."))return false;
    body.conflict="overwrite";
    r=await fetch("/api/fs/batch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(body)});
    d=await r.json();
  }
  if(!d.ok){toast(d.message||"Failed");return false;}
  fmStartTaskPoll();
  return true;
}
function fmStartTaskPoll(){
  if(fmPollTm)clearInterval(fmPollTm);
  $("fmTaskCard").classList.remove("hidden");
  const poll=async()=>{
    try{
      const r=await fetch("/api/fs/task");const t=await r.json();
      const pct=t.total_bytes>0?Math.min(100,(t.done_bytes*100/t.total_bytes)):(t.active?0:100);
      $("fmTaskTitle").textContent=(t.op||"task").toUpperCase()+" ("+(t.done_files||0)+"/"+(t.total_files||0)+" files)";
      $("fmTaskBar").style.width=pct.toFixed(1)+"%";
      const spd=t.speed_bps>0?(" • "+fmtBytes(t.speed_bps)+"/s"):"";
      const eta=t.eta_sec>0?(" • ETA "+t.eta_sec+"s"):"";
      $("fmTaskStat").textContent=(t.active?(pct.toFixed(1)+"% • "+fmtBytes(t.done_bytes)+" / "+fmtBytes(t.total_bytes)+spd+eta+(t.current_file?" • "+t.current_file:"")):(t.ok?"Completed":"Failed: "+(t.error||"cancelled")));
      if(!t.active){
        clearInterval(fmPollTm);fmPollTm=null;
        toast(t.ok?"Transfer complete!":(t.error||"Transfer stopped"));
        setTimeout(()=>$("fmTaskCard").classList.add("hidden"),2000);
        fmLoad(0,fmPanes[0].cur);
        if(fmDual)fmLoad(1,fmPanes[1].cur);
      }
    }catch{}
  };
  poll();
  fmPollTm=setInterval(poll,350);
}
async function fmOpenEdit(p){
  const res=await fetch("/api/fs/read?path="+encodeURIComponent(p));const d=await res.json();
  if(!d.ok){toast(d.message||"Cannot open");return;}
  fmEditTarget=p;$("fmEditPath").textContent=p;$("fmEditArea").value=d.content;$("fmEditorCard").classList.remove("hidden");
}
$("fmEditClose").onclick=()=>$("fmEditorCard").classList.add("hidden");
$("fmEditSave").onclick=async()=>{
  const res=await fetch("/api/fs/write",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:fmEditTarget,content:$("fmEditArea").value})});
  const d=await res.json();toast(d.ok?"Saved!":"Save failed");if(d.ok)fmLoad(fmActive,fmPanes[fmActive].cur);
};
let fmActiveXhr=null;
$("fmTaskCancelBtn").onclick=async()=>{
  if(fmActiveXhr){fmActiveXhr.abort();fmActiveXhr=null;toast("Upload cancelled");$("fmTaskCard").classList.add("hidden");return;}
  await fetch("/api/fs/task/cancel",{method:"POST"});toast("Cancelling...");
};
$("fmBackupSavesBtn").onclick=async()=>{
  const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path;
  if(!usb)return toast("No USB drive detected");
  const dest=usb+"/ps5_savedata_backup";
  if(!confirm("Backup all /user/home/*/savedata to "+dest+"?"))return;
  const r=await fetch("/api/fs/backup_saves",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({dest})});
  const d=await r.json();if(!d.ok)return toast(d.message||"Backup failed");
  fmStartTaskPoll();
};
$("fmBackupLocalBtn").onclick=async()=>{
  const dest="/data/MaxHEN/backups/savedata";
  if(!confirm("Backup all /user/home/*/savedata locally to "+dest+"?"))return;
  const r=await fetch("/api/fs/backup_saves",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({dest})});
  const d=await r.json();if(!d.ok)return toast(d.message||"Backup failed");
  fmStartTaskPoll();
};
$("fmRefreshDrivesBtn").onclick=()=>{fmLoad(0,fmPanes[0].cur);if(fmDual)fmLoad(1,fmPanes[1].cur);};
$("fmScanNtfsBtn").onclick=async()=>{
  toast("Scanning USB for NTFS drives...");
  const r=await fetch("/api/ntfs/rescan",{method:"POST"});const d=await r.json();
  toast(d.ok?("Found "+(d.volumes||[]).length+" NTFS volume(s)"):"NTFS scan failed");
  fmLoad(0,fmPanes[0].cur);
  if(fmDual)fmLoad(1,fmPanes[1].cur);
};
$("fmDualBtn").onclick=()=>{
  fmDual=!fmDual;
  $("fmPanes").classList.toggle("dual",fmDual);
  $("fmPane1").classList.toggle("hidden",!fmDual);
  $("fmCopyOtherBtn").classList.toggle("hidden",!fmDual);
  $("fmMoveOtherBtn").classList.toggle("hidden",!fmDual);
  $("fmDualBtn").textContent=fmDual?"Single Pane":"Dual Pane (USB ↔ PS5)";
  if(fmDual){
    const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
    fmLoad(1,fmPanes[1].cur==="/mnt/usb0"?usb:fmPanes[1].cur);
  }
  fmUpdateToolbar();
};
$("fmSort").onchange=()=>{fmRender(0);if(fmDual)fmRender(1);};
$("fmSelAll").onchange=()=>{
  const pn=fmPanes[fmActive];const q=($("fmSearch"+fmActive).value||"").toLowerCase();
  const vis=pn.entries.filter(e=>!q||e.name.toLowerCase().includes(q));
  if($("fmSelAll").checked)vis.forEach(e=>pn.sel.add(e.name));else pn.sel.clear();
  fmRender(fmActive);
};
$("fmCopySelBtn").onclick=()=>fmSetClip("copy",fmPanes[fmActive].cur,Array.from(fmPanes[fmActive].sel));
$("fmCutSelBtn").onclick=()=>fmSetClip("move",fmPanes[fmActive].cur,Array.from(fmPanes[fmActive].sel));
$("fmPasteBtn").onclick=async()=>{
  if(!fmClip||!fmClip.items.length)return;
  const dst=fmPanes[fmActive].cur;
  const items=fmClip.items.map(it=>({from:it.from,to:fmJoin(dst,it.name)}));
  const started=await fmRunBatch(fmClip.mode,items);
  if(started&&fmClip.mode==="move"){fmClip=null;$("fmClipStat").textContent="Clipboard empty";fmUpdateToolbar();}
};
$("fmDelSelBtn").onclick=async()=>{
  const pn=fmPanes[fmActive];const names=Array.from(pn.sel);
  if(!names.length||!confirm("Delete "+names.length+" selected item(s)?"))return;
  await fmRunBatch("delete",names.map(n=>({from:fmJoin(pn.cur,n),to:""})),"overwrite");
};
const fmSendOther=async(op)=>{
  if(!fmDual)return;
  const srcP=fmActive,dstP=1-fmActive;
  const names=Array.from(fmPanes[srcP].sel);
  if(!names.length)return;
  if(isNtfsPath(fmPanes[srcP].cur)||isNtfsPath(fmPanes[dstP].cur)){
    for(const n of names){
      const ent=fmPanes[srcP].entries.find(x=>x.name===n)||{dir:false};
      const src=fmJoin(fmPanes[srcP].cur,n);
      const dst=isNtfsPath(fmPanes[dstP].cur)?fmPanes[dstP].cur:fmJoin(fmPanes[dstP].cur,n);
      toast((op==="move"?"Moving ":"Copying ")+n+"...");
      const r=await fetch("/api/ntfs/copy",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({src,dst,is_dir:!!ent.dir,move:op==="move"})});
      const d=await r.json();if(!d.ok){toast(d.message||"NTFS transfer failed");break;}
    }
    fmPanes[srcP].sel.clear();fmLoad(0,fmPanes[0].cur);fmLoad(1,fmPanes[1].cur);
    return toast("NTFS transfer complete!");
  }
  const items=names.map(n=>({from:fmJoin(fmPanes[srcP].cur,n),to:fmJoin(fmPanes[dstP].cur,n)}));
  await fmRunBatch(op,items);
};
$("fmCopyOtherBtn").onclick=()=>fmSendOther("copy");
$("fmMoveOtherBtn").onclick=()=>fmSendOther("move");

for(const p of [0,1]){
  const pane=$("fmPane"+p);
  pane.onclick=()=>fmSetActive(p);
  $("fmGo"+p).onclick=()=>{fmSetActive(p);fmLoad(p,$("fmPath"+p).value||"/data");};
  $("fmPath"+p).onkeydown=e=>{if(e.key==="Enter")$("fmGo"+p).click();};
  $("fmUp"+p).onclick=()=>{fmSetActive(p);const c=fmPanes[p].cur;if(c==="/"||/^ntfs[0-9]+:\/$/.test(c))return;const i=c.lastIndexOf("/");const minI=c.indexOf(":/");fmLoad(p,(minI>=0&&i<=minI+1)?c.slice(0,minI+2):(i<=0?"/":c.slice(0,i)));};
  $("fmSearch"+p).oninput=()=>fmRender(p);
  $("fmMkdir"+p).onclick=async()=>{
    fmSetActive(p);
    const n=prompt("New folder name:");if(!n)return;
    const r=await fetch("/api/fs/mkdir",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:fmJoin(fmPanes[p].cur,n)})});
    const d=await r.json();toast(d.ok?"Created":(d.message||"Failed"));fmLoad(p,fmPanes[p].cur);
  };
  $("fmTouch"+p).onclick=async()=>{
    fmSetActive(p);
    const n=prompt("New file name (e.g. notes.txt):");if(!n)return;
    const fp=fmJoin(fmPanes[p].cur,n);
    const r=await fetch("/api/fs/write",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:fp,content:""})});
    const d=await r.json();toast(d.ok?"Created":(d.message||"Failed"));
    if(d.ok){await fmLoad(p,fmPanes[p].cur);fmOpenEdit(fp);}
  };
  $("fmUpFile"+p).onclick=()=>{fmSetActive(p);$("fmFileInput"+p).click();};
  const doUpload=async(files)=>{
    $("fmTaskCard").classList.remove("hidden");
    bgTransferStart();
    const CHUNK=4*1024*1024;
    for(let idx=0;idx<files.length;idx++){
      const f=files[idx];
      const rel=f.webkitRelativePath||f.name;
      if(f.size>CHUNK){
        let off=0;
        try{
          const sr=await fetch("/api/fs/stat_size?dir="+encodeURIComponent(fmPanes[p].cur)+"&rel="+encodeURIComponent(rel));
          const sd=await sr.json();
          if(sd.ok&&sd.size>0&&sd.size<f.size)off=sd.size;
        }catch{}
        const t0=Date.now(),startOff=off;
        let failed=false;
        while(off<f.size){
          const end=Math.min(f.size,off+CHUNK);
          const blob=f.slice(off,end);
          let ok=false,errMsg="";
          for(let att=0;att<3&&!ok;att++){
            try{
              const r=await fetch("/api/fs/upload_chunk?dir="+encodeURIComponent(fmPanes[p].cur)+"&rel="+encodeURIComponent(rel)+"&offset="+off+"&total="+f.size,{method:"POST",body:blob});
              const d=await r.json();
              if(r.status===400||r.status===507){errMsg=d.message||"Insufficient space";att=99;break;}
              ok=!!d.ok;if(!ok)errMsg=d.message||"Chunk failed";
            }catch{errMsg="Connection lost";}
            if(!ok&&att<2)await new Promise(r=>setTimeout(r,800));
          }
          if(!ok){toast(errMsg||"Upload failed");failed=true;break;}
          off=end;
          const elapsed=Math.max(.1,(Date.now()-t0)/1000);
          const bps=(off-startOff)/elapsed;
          const eta=bps>0?Math.max(0,Math.round((f.size-off)/bps)):0;
          const pct=(off*100/f.size).toFixed(1);
          $("fmTaskTitle").textContent="UPLOAD ("+(idx+1)+"/"+files.length+")";
          $("fmTaskBar").style.width=pct+"%";
          $("fmTaskStat").textContent=`${pct}% • ${fmtBytes(off)} / ${fmtBytes(f.size)} • ${fmtBytes(bps)}/s • ETA ${eta}s • ${rel}`;
        }
        if(failed)break;
        continue;
      }
      await new Promise((resolve)=>{
        const xhr=new XMLHttpRequest();fmActiveXhr=xhr;const t0=Date.now();
        xhr.open("POST","/api/fs/upload?dir="+encodeURIComponent(fmPanes[p].cur)+"&name="+encodeURIComponent(rel));
        xhr.upload.onprogress=e=>{
          if(e.lengthComputable){
            const pct=(e.loaded*100/e.total).toFixed(1);
            const bps=e.loaded/Math.max(.1,(Date.now()-t0)/1000);
            const eta=bps>0?Math.max(0,Math.round((e.total-e.loaded)/bps)):0;
            $("fmTaskTitle").textContent="UPLOAD ("+(idx+1)+"/"+files.length+")";
            $("fmTaskBar").style.width=pct+"%";
            $("fmTaskStat").textContent=`${pct}% • ${fmtBytes(e.loaded)} / ${fmtBytes(e.total)} • ${fmtBytes(bps)}/s • ETA ${eta}s • ${rel}`;
          }
        };
        xhr.onload=()=>{fmActiveXhr=null;resolve();};
        xhr.onerror=()=>{fmActiveXhr=null;resolve();};
        xhr.onabort=()=>{fmActiveXhr=null;resolve();};
        xhr.send(f);
      });
    }
    bgTransferStop();
    $("fmTaskCard").classList.add("hidden");
    toast("Upload complete");fmLoad(p,fmPanes[p].cur);
  };
  $("fmFileInput"+p).onchange=e=>doUpload(e.target.files);
  pane.ondragover=e=>{e.preventDefault();pane.classList.add("dropover");};
  pane.ondragleave=()=>pane.classList.remove("dropover");
  pane.ondrop=e=>{e.preventDefault();pane.classList.remove("dropover");if(e.dataTransfer.files.length)doUpload(e.dataTransfer.files);};
}

async function toolsLoad(){
  const r=await fetch("/api/tools/status");const d=await r.json();if(!d.ok)return;
  const pl=$("pluginList");pl.innerHTML="";
  if(!d.plugins.length)pl.innerHTML='<div class="sub">No plugins found</div>';
  for(const x of d.plugins){
    const el=document.createElement("div");el.className="item";
    el.innerHTML=`<div><div class="name">🔌 ${x.name||x.id}</div><div class="meta">${x.id} • ${x.running?"Running":"Stopped"}</div></div>`;
    const b=document.createElement("button");b.className=x.running?"btn danger":"btn";b.style.cssText="padding:6px 11px;font-size:12px";
    b.textContent=x.running?"Stop":"Start";
    b.onclick=async()=>{
      const rr=await fetch("/api/tools/plugin",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({id:x.id,action:x.running?"stop":"start"})});
      const dd=await rr.json();toast(dd.ok?"Done":(dd.message||"Failed"));toolsLoad();
    };
    el.appendChild(b);pl.appendChild(el);
  }
  const py=$("payloadList");py.innerHTML="";
  if(!d.payloads.length)py.innerHTML='<div class="sub">No .elf payloads in /data/MaxHEN/payloads or /data/payloads</div>';
  for(const p of d.payloads){
    const el=document.createElement("div");el.className="item";
    el.innerHTML=`<div><div class="name">🚀 ${p.name}</div><div class="meta">${p.path}</div></div>`;
    const b=document.createElement("button");b.className="btn";b.style.cssText="padding:6px 11px;font-size:12px";b.textContent="Launch";
    b.onclick=async()=>{
      const rr=await fetch("/api/tools/payload",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:p.path})});
      const dd=await rr.json();toast(dd.ok?("Launched PID "+dd.pid):(dd.message||"Failed"));
    };
    el.appendChild(b);py.appendChild(el);
  }
  const sp=$("sprxList");sp.innerHTML="";
  if(!(d.sprx||[]).length)sp.innerHTML='<div class="sub">No SPRX plugins found</div>';
  for(const s of (d.sprx||[])){
    const el=document.createElement("div");el.className="item";
    el.innerHTML=`<div><div class="name">🧩 ${s.id}</div><div class="meta">${s.target||"global"} • ${s.loaded?"Loaded":"Idle"}</div></div>`;
    const row=document.createElement("div");row.className="row";
    const eb=document.createElement("button");eb.className=s.enabled?"btn sec":"btn";eb.style.cssText="padding:5px 9px;font-size:11px";
    eb.textContent=s.enabled?"Disable":"Enable";
    eb.onclick=async()=>{
      const rr=await fetch("/api/tools/sprx",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({id:s.id,action:"enable",value:!s.enabled})});
      const dd=await rr.json();toast(dd.ok?"Updated":(dd.message||"Failed"));toolsLoad();
    };
    const lb=document.createElement("button");lb.className="btn";lb.style.cssText="padding:5px 9px;font-size:11px";lb.textContent="Load";
    lb.onclick=async()=>{
      const rr=await fetch("/api/tools/sprx",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({id:s.id,action:"load"})});
      const dd=await rr.json();toast(dd.ok?"Loaded":(dd.message||"Failed"));toolsLoad();
    };
    row.append(eb,lb);el.appendChild(row);sp.appendChild(el);
  }
}
$("toolsRefreshBtn").onclick=toolsLoad;

let logRaw="",logTm=null;
function logRender(){
  const q=($("logFilter").value||"").toLowerCase();
  const txt=q?logRaw.split("\n").filter(l=>l.toLowerCase().includes(q)).join("\n"):logRaw;
  $("logView").value=txt;
  $("logView").scrollTop=$("logView").scrollHeight;
}
async function logsLoadTail(){
  const p=$("logSel").value;if(!p)return;
  const r=await fetch("/api/logs/tail?path="+encodeURIComponent(p));const d=await r.json();
  if(d.ok){logRaw=d.content||"";logRender();}
}
async function logsLoadList(){
  const r=await fetch("/api/logs/list");const d=await r.json();if(!d.ok)return;
  const sel=$("logSel"),prev=sel.value;sel.innerHTML="";
  for(const l of d.logs){const o=document.createElement("option");o.value=l.path;o.textContent=l.path+" ("+fmtBytes(l.size)+")";sel.appendChild(o);}
  if(prev&&[...sel.options].some(o=>o.value===prev))sel.value=prev;
  logsLoadTail();
}
$("logSel").onchange=logsLoadTail;
$("logRefreshBtn").onclick=logsLoadTail;
$("logFilter").oninput=logRender;
$("logDlBtn").onclick=()=>{const p=$("logSel").value;if(p)location.href="/api/fs/download?path="+encodeURIComponent(p);};
$("logAuto").onchange=()=>{
  if(logTm){clearInterval(logTm);logTm=null;}
  if($("logAuto").checked)logTm=setInterval(logsLoadTail,2000);
};

async function cheatsLoad(){
  const r=await fetch("/api/cheats/list");const d=await r.json();
  const cl=$("cheatList"),pl=$("patchList");cl.innerHTML="";pl.innerHTML="";
  if(!d.running){$("cheatTidSub").textContent="No game running";cl.innerHTML='<div class="sub">Launch a game first</div>';pl.innerHTML='<div class="sub">Launch a game first</div>';return;}
  $("cheatTidSub").textContent=d.tid+" (PID "+d.pid+")";
  const cObj=d.cheats||{};const sid=cObj.sessionId||cObj.session_id||"";
  const cheats=cObj.cheats||cObj.entries||[];
  if(!cheats.length)cl.innerHTML='<div class="sub">No cheats found for '+d.tid+'</div>';
  for(const c of cheats){
    const el=document.createElement("div");el.className="item";
    const key=c.key||c.cheatKey||c.name;
    const nm=document.createElement("div");nm.innerHTML=`<div class="name">${c.name||key}</div><div class="meta">${c.author||""}</div>`;
    const cb=document.createElement("input");cb.type="checkbox";cb.checked=!!c.enabled;
    cb.onchange=async()=>{
      const rr=await fetch("/api/cheats/toggle",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({session_id:sid,cheat_key:key,enabled:cb.checked})});
      const dd=await rr.json();toast(dd.message||(dd.ok?"Toggled":"Failed"));if(!dd.ok)cb.checked=!cb.checked;
    };
    el.append(nm,cb);cl.appendChild(el);
  }
  const pObj=d.patches||{};const patches=pObj.patches||pObj.entries||[];
  if(!patches.length)pl.innerHTML='<div class="sub">No XML patches found for '+d.tid+'</div>';
  for(const p of patches){
    const el=document.createElement("div");el.className="item";
    const key=p.key||p.patchKey||p.name;
    const nm=document.createElement("div");nm.innerHTML=`<div class="name">${p.name||key}</div><div class="meta">${p.author||""}</div>`;
    const cb=document.createElement("input");cb.type="checkbox";cb.checked=!!p.enabled;
    cb.onchange=async()=>{
      const rr=await fetch("/api/patches/toggle",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:d.tid,patch_key:key,enabled:cb.checked})});
      const dd=await rr.json();toast(dd.message||(dd.ok?"Toggled":"Failed"));if(!dd.ok)cb.checked=!cb.checked;
    };
    el.append(nm,cb);pl.appendChild(el);
  }
}
$("cheatRefreshBtn").onclick=cheatsLoad;
$("cheatSyncBtn").onclick=async()=>{
  const r=await fetch("/api/cheats/sync",{method:"POST"});const d=await r.json();
  toast(d.message||(d.ok?"Sync started":"Failed"));
};
$("patchSyncBtn").onclick=async()=>{
  toast("Syncing 60FPS/XML patches...");
  const r=await fetch("/api/patches/sync",{method:"POST"});const d=await r.json();
  toast(d.ok?("Synced "+(d.count||0)+" XML patches ("+(d.tag||"")+")"):(d.message||"Patch sync failed"));
  cheatsLoad();
};
$("killGameBtn").onclick=async()=>{
  if(!confirm("Force kill the currently running game?"))return;
  const r=await fetch("/api/tools/kill_game",{method:"POST"});const d=await r.json();
  toast(d.ok?("Killed PID "+d.pid):(d.message||"Failed"));refresh();
};
$("restartUiBtn").onclick=async()=>{
  if(!confirm("Restart SceShellUI?"))return;
  await fetch("/api/tools/restart_shellui",{method:"POST"});
  toast("ShellUI restarting...");
};

let gamesCache=[],playtimeMap={};
async function storeInstall(repo,asset){
  toast("Downloading "+asset+"...");
  const r=await fetch("/api/tools/store_install",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({repo,asset})});
  const d=await r.json();
  toast(d.ok?("Installed "+asset+" ("+(d.tag||"")+")"):(d.message||"Failed"));
  if(d.ok)toolsLoad();
}
function gamesRender(){
  const q=($("gameSearch").value||"").toLowerCase();
  const gl=$("gamesList");gl.innerHTML="";
  const arr=gamesCache.filter(g=>!q||g.tid.toLowerCase().includes(q));
  if(!arr.length){gl.innerHTML='<div class="sub">No games found in /user/appmeta</div>';return;}
  for(const g of arr){
    const el=document.createElement("div");el.className="item";
    const left=document.createElement("div");left.className="row";
    if(g.hasIcon){
      const img=document.createElement("img");img.src="/api/fs/download?path="+encodeURIComponent("/user/appmeta/"+g.tid+"/icon0.png")+"&inline=1";
      img.style.cssText="width:44px;height:44px;border-radius:10px;object-fit:cover";left.appendChild(img);
    }
    const pt=playtimeMap[g.tid];
    const ptTxt=pt?(" • ⏱️ "+(pt.seconds/3600).toFixed(1)+"h ("+pt.sessions+"x)"):"";
    const inf=document.createElement("div");
    inf.innerHTML=`<div class="name">${g.tid} <span class="sub">${g.isPs4?"PS4":"PS5"}${ptTxt}</span></div><div class="meta">/user/appmeta/${g.tid}</div>`;
    left.appendChild(inf);
    const act=document.createElement("div");act.className="row";
    const lb=document.createElement("button");lb.className="btn";lb.style.cssText="padding:6px 10px;font-size:11px";lb.textContent="▶️ Launch";
    lb.onclick=async()=>{const r=await fetch("/api/games/launch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:g.tid})});const d=await r.json();toast(d.message||(d.ok?"Launched":"Failed"));};
    const usbBtn=document.createElement("button");usbBtn.className="btn sec";usbBtn.style.cssText="padding:6px 9px;font-size:11px";usbBtn.textContent="💾 Save→USB";
    usbBtn.onclick=async()=>{
      const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
      const r=await fetch("/api/fs/backup_saves",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:g.tid,dest:usb+"/ps5_savedata_backup"})});
      const d=await r.json();if(!d.ok)return toast(d.message||"No savedata");
      document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
    };
    const locBtn=document.createElement("button");locBtn.className="btn sec";locBtn.style.cssText="padding:6px 9px;font-size:11px";locBtn.textContent="📁 Save→Local";
    locBtn.onclick=async()=>{
      const r=await fetch("/api/fs/backup_saves",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:g.tid,dest:"/data/MaxHEN/backups/savedata"})});
      const d=await r.json();if(!d.ok)return toast(d.message||"No savedata");
      document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
    };
    const dumpBtn=document.createElement("button");dumpBtn.className="btn sec";dumpBtn.style.cssText="padding:6px 9px;font-size:11px";dumpBtn.textContent="📦 Dump";
    dumpBtn.onclick=async()=>{
      if(!confirm("Dump "+g.tid+" to USB0/MaxHEN_dumps (or /data/MaxHEN/dumps)?"))return;
      const r=await fetch("/api/games/dump",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:g.tid})});
      const d=await r.json();toast(d.message||(d.ok?"Dump started":"Failed"));
      if(d.ok){document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();}
    };
    const profBtn=document.createElement("button");profBtn.className="btn sec";profBtn.style.cssText="padding:6px 9px;font-size:11px";profBtn.textContent="⚙️ Profile";
    profBtn.onclick=async()=>{
      const pr=await fetch("/api/profiles?tid="+encodeURIComponent(g.tid));const p=await pr.json();
      const ov=confirm("Per-Game Profile for "+g.tid+":\nEnable FPS Overlay for this game?\n(OK = ON, Cancel = OFF)");
      const hz=confirm("Force 120Hz for "+g.tid+"?\n(OK = ON, Cancel = OFF)");
      const fan=confirm("Enable Custom Fan Control for "+g.tid+"?\n(OK = ON, Cancel = OFF)");
      const sr=await fetch("/api/profiles",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:g.tid,enabled:true,overlay_enabled:ov,overlay_fps:ov,force_120hz:hz,enable_fan_speed:fan,fan_threshold:p.fan_threshold||70})});
      const sd=await sr.json();toast(sd.message||(sd.ok?"Profile saved":"Failed"));
    };
    act.append(lb,usbBtn,locBtn,dumpBtn,profBtn);el.append(left,act);gl.appendChild(el);
  }
}
async function saveBackupsLoad(){
  const r=await fetch("/api/saves/backups");const d=await r.json();
  const bl=$("saveBackupsList");bl.innerHTML="";
  if(!d.ok||!(d.backups||[]).length){bl.innerHTML='<div class="sub">No save backups found on USB or Local</div>';return;}
  for(const b of d.backups){
    const el=document.createElement("div");el.className="item";
    const nm=document.createElement("div");
    nm.innerHTML=`<div class="name">${escHtml(b.tid)} <span class="sub">${escHtml(b.source.toUpperCase())} • ${escHtml(b.uid)}</span></div><div class="meta">${escHtml(b.path)}</div>`;
    const rb=document.createElement("button");rb.className="btn";rb.style.cssText="padding:5px 9px;font-size:11px";rb.textContent="♻️ Restore";
    rb.onclick=async()=>{
      if(!confirm("Restore "+b.tid+" save for "+b.uid+"?\n(Current save will be auto-snapshotted first)"))return;
      const rr=await fetch("/api/saves/restore",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(b)});
      const dd=await rr.json();if(!dd.ok)return toast(dd.message||"Restore failed");
      document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
    };
    el.append(nm,rb);bl.appendChild(el);
  }
}
async function ps4mGamesLoad(){
  const r=await fetch("/api/ps4mount/games");const d=await r.json();
  const gl=$("ps4mGamesList");gl.innerHTML="";
  if(d.offline){$("ps4mStatusSub").textContent="Offline (:8770)";gl.innerHTML='<div class="sub">Load ps4mount.elf separately to manage mounted PS4 games here.</div>';return;}
  $("ps4mStatusSub").textContent="Online (:8770)";
  const arr=Array.isArray(d)?d:(d.games||[]);
  if(!arr.length){gl.innerHTML='<div class="sub">No games reported by ps4mount</div>';return;}
  for(const g of arr){
    const tid=g.title_id||g.tid||g.id||"";const nmStr=g.title||g.name||tid;
    const mounted=!!g.mounted;
    const el=document.createElement("div");el.className="item";
    const inf=document.createElement("div");inf.innerHTML=`<div class="name">${escHtml(nmStr)}</div><div class="meta">${escHtml(tid)} • ${mounted?"Mounted":"Unmounted"}</div>`;
    const act=document.createElement("div");act.className="row";
    if(mounted){
      const lb=document.createElement("button");lb.className="btn";lb.style.cssText="padding:5px 8px;font-size:11px";lb.textContent="▶️ Launch";
      lb.onclick=async()=>{
        const r=await fetch("/api/ps4mount/action",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({endpoint:"/api/launch?title_id="+encodeURIComponent(tid)})});
        const dd=await r.json();toast(dd.msg||dd.message||(dd.ok?"Launched":"Launch failed"));
      };
      act.append(lb);
    }
    const mb=document.createElement("button");mb.className=mounted?"btn sec":"btn";mb.style.cssText="padding:5px 8px;font-size:11px";mb.textContent=mounted?"Unmount":"Mount";
    mb.onclick=async()=>{
      const ep=(mounted?"/api/unmount?title_id=":"/api/mount?title_id=")+encodeURIComponent(tid);
      const r=await fetch("/api/ps4mount/action",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({endpoint:ep})});
      const dd=await r.json();toast(dd.msg||dd.message||((mounted?"Unmounted ":"Mounted ")+tid));setTimeout(ps4mGamesLoad,400);
    };
    act.append(mb);el.append(inf,act);gl.appendChild(el);
  }
}
async function setFanPreset(temp){
  const res=await fetch("/api/config",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({enable_fan_speed:true,fan_threshold:temp})});
  const d=await res.json();toast(d.ok?"Fan target set to "+temp+"°C":"Failed");if(d.ok)refresh();
}
async function backupDb(where){
  const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
  const dest=where==="usb"?usb+"/MaxHEN/backups/db":"/data/MaxHEN/backups/db";
  const r=await fetch("/api/system/backup_db",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({dest})});
  const d=await r.json();if(!d.ok)return toast(d.message||"DB backup failed");
  document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
}
async function restoreDb(){
  const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
  const useUsb=confirm("Restore PS5 DB from USB ("+usb+"/MaxHEN/backups/db)?\nClick Cancel to restore from Local (/data/MaxHEN/backups/db).");
  const src=useUsb?(usb+"/MaxHEN/backups/db"):"/data/MaxHEN/backups/db";
  const r=await fetch("/api/system/restore_db",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({src})});
  const d=await r.json();if(!d.ok)return toast(d.message||"DB restore failed");
  document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
}
async function cleanTmp(){
  const r=await fetch("/api/system/clean_tmp",{method:"POST"});const d=await r.json();
  toast(d.ok?("Cleaned "+fmtBytes(d.freed||0)):"Clean failed");refresh();
}
async function syncClock(){
  const r=await fetch("/api/system/sync_clock",{method:"POST"});const d=await r.json();
  toast(d.ok?("Clock synced: "+d.utc):(d.message||"Clock sync failed"));
}
async function ejectDisc(){
  const r=await fetch("/api/system/eject_disc",{method:"POST"});const d=await r.json();
  toast(d.ok?"Disc eject requested":(d.message||"Eject failed"));
}
$("notifySendBtn").onclick=async()=>{
  const m=$("notifyMsgInput").value.trim();if(!m)return;
  const r=await fetch("/api/tools/notify",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({message:m})});
  const d=await r.json();toast(d.ok?"Notification sent!":(d.message||"Failed"));if(d.ok)$("notifyMsgInput").value="";
};
$("fmInstallPkgsBtn").onclick=async()=>{
  const pn=fmPanes[fmActive];const pkgs=Array.from(pn.sel).filter(x=>x.toLowerCase().endsWith(".pkg"));
  if(!pkgs.length)return;
  for(const n of pkgs){await installPkg(fmJoin(pn.cur,n));await new Promise(r=>setTimeout(r,400));}
  toast("Queued "+pkgs.length+" PKG(s) from File Manager");
};
$("cheatImportBtn").onclick=async()=>{
  const url=$("cheatImportUrl").value.trim();if(!url)return toast("Enter a URL");
  toast("Importing cheat pack...");
  const r=await fetch("/api/cheats/import_url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url})});
  const d=await r.json();toast(d.ok?("Imported ("+(d.extracted||1)+" file(s))"):(d.message||"Import failed"));
  if(d.ok)cheatsLoad();
};
$("saveBackupsRefreshBtn").onclick=saveBackupsLoad;
$("ps4mRefreshBtn").onclick=ps4mGamesLoad;
$("ps4mRescanBtn").onclick=async()=>{await fetch("/api/ps4mount/action",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({endpoint:"/api/rescan"})});toast("ps4mount rescanning...");setTimeout(ps4mGamesLoad,600);};
async function gamesLoad(){
  fetch("/api/playtime").then(r=>r.json()).then(p=>{if(p.ok&&p.games){playtimeMap=p.games;gamesRender();}}).catch(()=>{});
  saveBackupsLoad();ps4mGamesLoad();
  const r=await fetch("/api/games/list");const d=await r.json();if(!d.ok)return;
  gamesCache=d.games||[];gamesRender();
}
$("gamesRefreshBtn").onclick=gamesLoad;
$("gameSearch").oninput=gamesRender;

async function rawCfgLoad(){
  const r=await fetch("/api/config/raw");const d=await r.json();
  if(d.ok)$("rawCfgArea").value=d.content||"";
}
$("rawCfgLoadBtn").onclick=rawCfgLoad;
$("rawCfgDlBtn").onclick=()=>location.href="/api/fs/download?path=%2Fdata%2FMaxHEN%2Fconfig.ini";
$("rawCfgSaveBtn").onclick=async()=>{
  const r=await fetch("/api/config/raw",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({content:$("rawCfgArea").value})});
  const d=await r.json();toast(d.ok?"config.ini saved & reloaded":"Save failed");if(d.ok)refresh();
};

document.addEventListener("keydown",e=>{
  if($("tab-fm").classList.contains("hidden"))return;
  const tag=(e.target&&e.target.tagName)||"";
  if(tag==="INPUT"||tag==="TEXTAREA"||tag==="SELECT")return;
  if(e.key==="Backspace"){e.preventDefault();$("fmUp"+fmActive).click();}
  else if(e.key==="Delete"){$("fmDelSelBtn").click();}
  else if(e.key==="F2"){
    const sel=Array.from(fmPanes[fmActive].sel);
    if(sel.length===1){
      const cur=fmPanes[fmActive].cur,old=sel[0],nn=prompt("Rename to:",old);
      if(nn&&nn!==old)fetch("/api/fs/rename",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({from:fmJoin(cur,old),to:fmJoin(cur,nn),overwrite:$("fmOverwrite").checked})}).then(()=>fmLoad(fmActive,cur));
    }
  }else if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==="a"){e.preventDefault();$("fmSelAll").checked=true;$("fmSelAll").onchange();}
  else if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==="c"){$("fmCopySelBtn").click();}
  else if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==="x"){$("fmCutSelBtn").click();}
  else if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==="v"){$("fmPasteBtn").click();}
});

async function pkgPreview(p){
  const r=await fetch("/api/pkg/preview?path="+encodeURIComponent(p));
  const d=await r.json();if(!d.ok)return toast(d.message||"Cannot read PKG");
  $("pkgPrevTitle").textContent=d.title||d.title_id||p.split("/").pop();
  $("pkgPrevMeta").innerHTML=`<b>Title ID:</b> ${escHtml(d.title_id||"--")}<br><b>Content ID:</b> ${escHtml(d.content_id||"--")}<br><b>Type:</b> ${escHtml(d.category||"--")} • <b>Ver:</b> ${escHtml(d.version||"--")}<br><b>Size:</b> ${fmtBytes(d.size)}`;
  $("pkgPrevIcon").src="";
  $("pkgPrevIcon").style.display=d.has_icon?"block":"none";
  if(d.has_icon)$("pkgPrevIcon").src="/api/pkg/icon?path="+encodeURIComponent(p);
  $("pkgPrevMountBtn").classList.toggle("hidden",!window._ps4mActive||!d.title_id);
  $("pkgPrevMountBtn").onclick=async()=>{const rr=await fetch("/api/ps4mount/action",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({endpoint:"/api/mount?title_id="+encodeURIComponent(d.title_id)})});const dd=await rr.json();toast(dd.msg||dd.message||"Mount requested via ps4mount");};
  $("pkgPrevInstallBtn").onclick=()=>{$("pkgModal").classList.add("hidden");installPkg(p);};
  const el=$("pkgPrevEntries");el.innerHTML="";
  for(const en of (d.entries||[])){
    const row=document.createElement("div");row.className="item";row.style.padding="6px 10px";
    row.innerHTML=`<div class="meta"><b>${escHtml(en.name)}</b> (0x${en.id.toString(16)}) • ${fmtBytes(en.size)}</div>`;
    const db=document.createElement("button");db.className="btn sec";db.style.cssText="padding:4px 8px;font-size:11px";db.textContent="⬇️";
    db.onclick=()=>location.href="/api/pkg/entry?path="+encodeURIComponent(p)+"&id="+en.id;
    row.appendChild(db);el.appendChild(row);
  }
  $("pkgModal").classList.remove("hidden");
}
</script>
)HTML";

const char kIndexHtmlScript2[] = R"HTML(<script>
let gameGridMode=false;
$("gameViewBtn").onclick=()=>{gameGridMode=!gameGridMode;$("gameViewBtn").textContent=gameGridMode?"☰ List":"▦ Grid";gamesRender();};
gamesRender=function(){
  const q=($("gameSearch").value||"").toLowerCase();
  const gl=$("gamesList");gl.innerHTML="";
  gl.className=gameGridMode?"ggrid":"list";
  const arr=gamesCache.filter(g=>!q||g.tid.toLowerCase().includes(q)||(g.title||"").toLowerCase().includes(q));
  if(!arr.length){gl.innerHTML='<div class="sub">No games found in /user/appmeta</div>';return;}
  for(const g of arr){
    const title=g.title||g.tid;const ver=g.ver?("v"+g.ver+" • "):"";
    const mkSave=(tid,where)=>async()=>{
      const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
      const dest=where==="usb"?(usb+"/ps5_savedata_backup"):"/data/MaxHEN/backups/savedata";
      const r=await fetch("/api/fs/backup_saves",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid,dest})});
      const d=await r.json();if(!d.ok)return toast(d.message||"No savedata");
      document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
    };
    const mkLaunch=tid=>async()=>{
      const r=await fetch("/api/games/launch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid})});
      const d=await r.json();toast(d.message||(d.ok?"Launched":"Failed"));
    };
    if(gameGridMode){
      const c=document.createElement("div");c.className="gcard";
      if(g.hasIcon){
        const img=document.createElement("img");img.loading="lazy";
        img.src="/api/fs/download?path="+encodeURIComponent("/user/appmeta/"+g.tid+"/icon0.png")+"&inline=1";
        img.style.cssText="width:100%;aspect-ratio:1;border-radius:9px;object-fit:cover";c.appendChild(img);
      }
      const t=document.createElement("div");t.className="name";t.textContent=title;t.title=title;
      const m=document.createElement("div");m.className="meta";m.textContent=ver+g.tid;
      const row=document.createElement("div");row.className="row";row.style.marginTop="auto";
      const lb=document.createElement("button");lb.className="btn";lb.style.cssText="padding:5px 8px;font-size:11px;flex:1";lb.textContent="▶";lb.onclick=mkLaunch(g.tid);
      const ab=document.createElement("button");ab.className="btn sec";ab.style.cssText="padding:5px 7px;font-size:11px";ab.textContent="🎨";ab.title="Customize Art";ab.onclick=()=>openArtModal(g.tid,title);
      const ub=document.createElement("button");ub.className="btn sec";ub.style.cssText="padding:5px 7px;font-size:11px";ub.textContent="💾";ub.title="Save→USB";ub.onclick=mkSave(g.tid,"usb");
      const sb=document.createElement("button");sb.className="btn sec";sb.style.cssText="padding:5px 7px;font-size:11px";sb.textContent="📁";sb.title="Save→Local";sb.onclick=mkSave(g.tid,"local");
      row.append(lb,ab,ub,sb);c.append(t,m,row);gl.appendChild(c);
    }else{
      const el=document.createElement("div");el.className="item";
      const left=document.createElement("div");left.className="row";
      if(g.hasIcon){
        const img=document.createElement("img");img.loading="lazy";
        img.src="/api/fs/download?path="+encodeURIComponent("/user/appmeta/"+g.tid+"/icon0.png")+"&inline=1";
        img.style.cssText="width:44px;height:44px;border-radius:10px;object-fit:cover";left.appendChild(img);
      }
      const inf=document.createElement("div");
      inf.innerHTML=`<div class="name">${escHtml(title)} <span class="sub">${g.isPs4?"PS4":"PS5"}</span></div><div class="meta">${escHtml(ver+g.tid)}</div>`;
      left.appendChild(inf);
      const act=document.createElement("div");act.className="row";
      const lb=document.createElement("button");lb.className="btn";lb.style.cssText="padding:6px 10px;font-size:11px";lb.textContent="▶️ Launch";lb.onclick=mkLaunch(g.tid);
      const ab=document.createElement("button");ab.className="btn sec";ab.style.cssText="padding:6px 9px;font-size:11px";ab.textContent="🎨 Art";ab.onclick=()=>openArtModal(g.tid,title);
      const ub=document.createElement("button");ub.className="btn sec";ub.style.cssText="padding:6px 9px;font-size:11px";ub.textContent="💾 Save→USB";ub.onclick=mkSave(g.tid,"usb");
      const sb=document.createElement("button");sb.className="btn sec";sb.style.cssText="padding:6px 9px;font-size:11px";sb.textContent="📁 Save→Local";sb.onclick=mkSave(g.tid,"local");
      act.append(lb,ab,ub,sb);el.append(left,act);gl.appendChild(el);
    }
  }
};
async function trophiesLoad(){
  const r=await fetch("/api/trophies/list");const d=await r.json();
  const tl=$("trophyList");tl.innerHTML="";
  const arr=d.trophies||[];$("trophySub").textContent=arr.length?("("+arr.length+")"):"";
  if(!arr.length){tl.innerHTML='<div class="sub">No trophy sets found</div>';return;}
  for(const t of arr.slice(0,40)){
    const el=document.createElement("div");el.className="item";
    el.innerHTML=`<div class="name">${escHtml(t.name)} <span class="sub">${escHtml(t.kind)} • ${escHtml(t.uid)}</span></div>`;
    const db=document.createElement("button");db.className="btn danger";db.style.cssText="padding:4px 8px;font-size:11px";db.textContent="🗑️";
    db.onclick=async()=>{if(!confirm("Remove trophy folder "+t.name+"?"))return;const r=await fetch("/api/trophies/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:t.path})});const d=await r.json();toast(d.ok?"Removed":(d.message||"Failed"));trophiesLoad();};
    el.appendChild(db);tl.appendChild(el);
  }
}
async function restoreTrophies(){
  if(!confirm("Restore trophy backup from /data/MaxHEN/backups/trophies?"))return;
  const r=await fetch("/api/trophies/restore",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});
  const d=await r.json();toast(d.ok?(d.message||"Restoring..."):(d.message||"Restore failed"));
  if(d.ok){document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();}
}
async function backupTrophies(where){
  const usb=(fmRootsInfo.find(x=>x.path.startsWith("/mnt/usb"))||{}).path||"/mnt/usb0";
  const dest=where==="usb"?(usb+"/MaxHEN/backups/trophies"):"/data/MaxHEN/backups/trophies";
  const r=await fetch("/api/trophies/backup",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({dest})});
  const d=await r.json();if(!d.ok)return toast(d.message||"Trophy backup failed");
  document.querySelector('.tab[data-tab="fm"]').click();fmStartTaskPoll();
}
const origGamesLoad=gamesLoad;
gamesLoad=async function(){trophiesLoad();return origGamesLoad();};

let mediaCache=[],mediaVis=[],mediaIdx=-1;const mediaSel=new Set();
function mediaUpdateBtns(){
  $("mediaZipBtn").disabled=mediaSel.size===0;
  $("mediaDelBtn").disabled=mediaSel.size===0;
  $("mediaSelAll").checked=mediaVis.length>0&&mediaVis.every(m=>mediaSel.has(m.path));
}
function mediaOpenIdx(idx){
  if(idx<0||idx>=mediaVis.length)return;
  mediaIdx=idx;const m=mediaVis[idx];
  const url="/api/fs/download?path="+encodeURIComponent(m.path)+"&inline=1";
  $("imgModalCap").textContent=`${m.name} (${fmtBytes(m.size)}) • ${idx+1}/${mediaVis.length}`;
  $("imgPrevBtn").disabled=idx<=0;$("imgNextBtn").disabled=idx>=mediaVis.length-1;
  $("imgPrevBtn").onclick=()=>mediaOpenIdx(mediaIdx-1);
  $("imgNextBtn").onclick=()=>mediaOpenIdx(mediaIdx+1);
  $("imgDlBtn").onclick=()=>location.href="/api/fs/download?path="+encodeURIComponent(m.path);
  $("imgDelBtn").onclick=async()=>{
    if(!confirm("Delete "+m.name+"?"))return;
    const r=await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:m.path})});
    const d=await r.json();if(!d.ok)return toast(d.message||"Delete failed");
    closeMediaModal();mediaLoad();
  };
  fmHideModalViews();
  if(m.type==="video"){
    $("imgModalVid").classList.remove("hidden");
    $("imgModalVid").src=url;$("imgModalVid").play().catch(()=>{});
  }else{
    $("imgModalPic").classList.remove("hidden");$("imgModalPic").src=url;
  }
  $("imgModal").classList.remove("hidden");
}
$("imgPrevBtn").onclick=()=>mediaOpenIdx(mediaIdx-1);
$("imgNextBtn").onclick=()=>mediaOpenIdx(mediaIdx+1);
function mediaRender(){
  const q=($("mediaSearch").value||"").toLowerCase(),tp=$("mediaTypeSel").value||"all";
  const mg=$("mediaGrid");mg.innerHTML="";
  mediaVis=mediaCache.filter(m=>(tp==="all"||m.type===tp)&&(!q||m.name.toLowerCase().includes(q)));
  $("mediaCount").textContent=`(${mediaVis.length})`;
  if(!mediaVis.length){mg.innerHTML='<div class="sub">No captures found</div>';mediaUpdateBtns();return;}
  mediaVis.forEach((m,idx)=>{
    const c=document.createElement("div");c.className="mcard";
    if(m.type==="video"){
      const vd=document.createElement("div");vd.style.cssText="width:100%;aspect-ratio:16/9;display:grid;place-items:center;background:#070b12;font-size:28px";
      vd.textContent="🎬";vd.onclick=()=>mediaOpenIdx(idx);c.appendChild(vd);
    }else{
      const img=document.createElement("img");img.loading="lazy";
      img.src="/api/fs/download?path="+encodeURIComponent(m.path)+"&inline=1";
      img.style.cssText="width:100%;aspect-ratio:16/9;object-fit:cover;display:block";
      img.onclick=()=>mediaOpenIdx(idx);c.appendChild(img);
    }
    const bar=document.createElement("div");bar.className="row";bar.style.cssText="padding:6px 8px;justify-content:space-between";
    const chk=document.createElement("input");chk.type="checkbox";chk.checked=mediaSel.has(m.path);
    chk.onchange=()=>{if(chk.checked)mediaSel.add(m.path);else mediaSel.delete(m.path);mediaUpdateBtns();};
    const nm=document.createElement("span");nm.className="sub";nm.style.cssText="overflow:hidden;text-overflow:ellipsis;white-space:nowrap;max-width:85px";nm.textContent=m.name;
    const dl=document.createElement("button");dl.className="btn sec";dl.style.cssText="padding:3px 7px;font-size:11px";dl.textContent="⬇️";
    dl.onclick=()=>location.href="/api/fs/download?path="+encodeURIComponent(m.path);
    bar.append(chk,nm,dl);c.appendChild(bar);mg.appendChild(c);
  });
  mediaUpdateBtns();
}
async function mediaLoad(){
  const r=await fetch("/api/media/list");const d=await r.json();
  mediaCache=d.items||[];mediaSel.clear();mediaRender();
}
$("mediaRefreshBtn").onclick=mediaLoad;
$("mediaSearch").oninput=mediaRender;$("mediaTypeSel").onchange=mediaRender;
$("mediaSelAll").onchange=()=>{if($("mediaSelAll").checked)mediaVis.forEach(m=>mediaSel.add(m.path));else mediaSel.clear();mediaRender();};
$("mediaZipBtn").onclick=async()=>{
  const paths=Array.from(mediaSel);if(!paths.length)return;
  toast("Packing "+paths.length+" file(s)...");
  const r=await fetch("/api/media/zip",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({paths})});
  const d=await r.json();if(!d.ok)return toast(d.message||"Zip failed");
  location.href="/api/fs/download?path="+encodeURIComponent(d.path);
};
$("mediaDelBtn").onclick=async()=>{
  const paths=Array.from(mediaSel);if(!paths.length||!confirm("Delete "+paths.length+" capture(s)?"))return;
  for(const p of paths)await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:p})});
  toast("Deleted "+paths.length+" capture(s)");mediaLoad();
};

let hexState={path:"",name:"",off:0,size:0,lines:[]};
function hexFilterRender(){
  const q=($("hexFilterInput").value||"").toLowerCase();
  const arr=q?hexState.lines.filter(l=>l.toLowerCase().includes(q)):hexState.lines;
  $("hexBody").textContent=arr.join("\n")||"(no matching lines)";
}
async function openHex(path,name,offset=0){
  hexState.path=path;hexState.name=name;hexState.off=Math.max(0,offset);
  const r=await fetch("/api/fs/hex?path="+encodeURIComponent(path)+"&offset="+hexState.off);
  const d=await r.json();if(!d.ok)return toast(d.message||"Hex read failed");
  hexState.size=d.size||0;hexState.off=d.offset||0;
  const h=d.hex||"";hexState.lines=[];
  for(let i=0;i<h.length;i+=32){
    const off=(hexState.off+i/2).toString(16).padStart(8,"0");
    let cols="",asc="";
    for(let j=0;j<32;j+=2){
      if(i+j<h.length){
        const byteHex=h.slice(i+j,i+j+2);const v=parseInt(byteHex,16);
        cols+=byteHex+" ";asc+=(v>=32&&v<127)?String.fromCharCode(v):".";
      }else cols+="   ";
    }
    hexState.lines.push(off+"  "+cols+" |"+asc+"|");
  }
  $("hexTitle").textContent="🔍 "+name+" ("+fmtBytes(hexState.size)+")";
  $("hexPageInfo").textContent=`Offset 0x${hexState.off.toString(16)} (${hexState.off}) — ${Math.min(hexState.size,hexState.off+4096)} / ${hexState.size} bytes`;
  $("hexPrevBtn").disabled=hexState.off<=0;
  $("hexNextBtn").disabled=hexState.off+4096>=hexState.size;
  $("hexDlBtn").onclick=()=>location.href="/api/fs/download?path="+encodeURIComponent(path);
  hexFilterRender();$("hexModal").classList.remove("hidden");
}
$("hexPrevBtn").onclick=()=>openHex(hexState.path,hexState.name,Math.max(0,hexState.off-4096));
$("hexNextBtn").onclick=()=>openHex(hexState.path,hexState.name,hexState.off+4096);
$("hexGoBtn").onclick=()=>{
  const v=$("hexOffInput").value.trim();if(!v)return;
  const off=v.startsWith("0x")?parseInt(v,16):parseInt(v,10);
  if(!isNaN(off)&&off>=0)openHex(hexState.path,hexState.name,off);
};
$("hexFilterInput").oninput=hexFilterRender;

function renderRecentElfs(){
  const box=$("elfRecentList");if(!box)return;box.innerHTML="";
  let arr=[];try{arr=JSON.parse(localStorage.getItem("oh_recent_elfs")||"[]");}catch{}
  for(const p of arr){
    const b=document.createElement("button");b.className="chip";b.textContent="⚡ "+p.split("/").pop();b.title="Re-run "+p;
    b.onclick=async()=>{
      const r=await fetch("/api/tools/payload",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:p})});
      const d=await r.json();toast(d.message||(d.ok?"Executed "+p.split("/").pop():"Inject failed"));
    };
    box.appendChild(b);
  }
}
async function runDroppedElfs(files){
  const list=[...files].filter(f=>/\.(elf|bin)$/i.test(f.name));
  if(!list.length)return toast("Drop .elf or .bin files");
  $("elfDropProg").classList.remove("hidden");
  for(const file of list){
    const t0=Date.now();
    await new Promise(resolve=>{
      const xhr=new XMLHttpRequest();
      xhr.open("POST","/api/fs/upload?dir="+encodeURIComponent("/data/MaxHEN/tmp")+"&name="+encodeURIComponent(file.name));
      xhr.upload.onprogress=e=>{if(e.lengthComputable){
        const pct=(e.loaded*100/e.total).toFixed(0),spd=fmtBytes(e.loaded/Math.max(.1,(Date.now()-t0)/1000))+"/s";
        $("elfDropBar").style.width=pct+"%";$("elfDropStat").textContent=`${file.name}: ${pct}% (${spd})`;
      }};
      xhr.onload=resolve;xhr.onerror=resolve;xhr.send(file);
    });
    const dst="/data/MaxHEN/tmp/"+file.name;
    const r=await fetch("/api/tools/payload",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:dst})});
    const d=await r.json();toast(d.message||(d.ok?("Executed "+file.name):"Inject failed"));
    if(d.ok){
      let arr=[];try{arr=JSON.parse(localStorage.getItem("oh_recent_elfs")||"[]");}catch{}
      arr=[dst,...arr.filter(x=>x!==dst)].slice(0,6);
      localStorage.setItem("oh_recent_elfs",JSON.stringify(arr));renderRecentElfs();
    }
  }
  $("elfDropProg").classList.add("hidden");
}
renderRecentElfs();
$("elfDropZone").onclick=()=>$("elfDropInput").click();
$("elfDropInput").onchange=e=>{if(e.target.files.length)runDroppedElfs(e.target.files);};
$("elfDropZone").ondragover=e=>{e.preventDefault();$("elfDropZone").classList.add("drag");};
$("elfDropZone").ondragleave=()=>$("elfDropZone").classList.remove("drag");
$("elfDropZone").ondrop=e=>{e.preventDefault();$("elfDropZone").classList.remove("drag");if(e.dataTransfer.files.length)runDroppedElfs(e.dataTransfer.files);};

document.addEventListener("keydown",e=>{
  if(!$("imgModal").classList.contains("hidden")){
    if(e.key==="ArrowLeft"&&!$("imgPrevBtn").disabled)$("imgPrevBtn").click();
    else if(e.key==="ArrowRight"&&!$("imgNextBtn").disabled)$("imgNextBtn").click();
    else if(e.key==="Escape")closeMediaModal();
  }else if(!$("hexModal").classList.contains("hidden")){
    if(e.key==="ArrowLeft"&&!$("hexPrevBtn").disabled)$("hexPrevBtn").click();
    else if(e.key==="ArrowRight"&&!$("hexNextBtn").disabled)$("hexNextBtn").click();
    else if(e.key==="Escape")$("hexModal").classList.add("hidden");
  }
});

$("shutdownStackBtn").onclick=async()=>{
  if(!confirm("Stop MaxHEN daemon and restart ShellUI?"))return;
  const r=await fetch("/api/system/shutdown_stack",{method:"POST"});const d=await r.json();
  toast(d.message||"Shutting down...");
};
async function emergencyReboot(){
  if(!confirm("Flush all game saves to USB0, sync SSD, and cleanly reboot the console?"))return;
  toast("Backing up saves to USB0 & syncing SSD...");
  const r=await fetch("/api/system/emergency_reboot",{method:"POST"});const d=await r.json();
  toast(d.message||"Rebooting...");
}
async function emergencyPoweroff(){
  if(!confirm("Flush all game saves to USB0, sync SSD, and cleanly POWER OFF the console?"))return;
  toast("Backing up saves to USB0 & powering off cleanly...");
  const r=await fetch("/api/system/emergency_poweroff",{method:"POST"});const d=await r.json();
  toast(d.message||"Powering off...");
}
$("emergencyRebootBtn").onclick=emergencyReboot;
$("emergencyPoweroffBtn").onclick=emergencyPoweroff;

/* Remote Music Player (HiBy / Poweramp Mode -> 48kHz S16 PCM -> PS5 sceAudioOut) */
let rmQueue=[],rmIdx=-1,rmGen=0,rmPaused=false,rmLoop=0,rmShuf=false,rmCtx=null,rmPcmL=null,rmPcmR=null,rmTotal=0,rmSent=0,rmBaseFrame=0,rmPumpTmr=null,rmBusy=false,rmRateBps=0;
let rmLiveMode=false,rmAudEl=null,rmAudUrl="",rmProcNode=null,rmGainNode=null,rmSrcNode=null,rmAnalyser=null,rmEqNodes=[],rmLiveChunks=[];
let rmLibTab="all",rmSelectedFolder=null,rmSelectedAlbum=null,rmSelectedFmt=null,rmPageLimit=120,rmSleepTimer=null,rmSleepMin=0;
const rmFolderArt=new Map();
const rmEqFreqs=[31,62,125,250,500,1000,2000,4000,8000,16000];
const rmEqPresets={
  flat:[0,0,0,0,0,0,0,0,0,0],
  bass:[6,5,4,2,0,0,0,0,0,0],
  rock:[4,3,1,-1,-1,1,3,4,4,3],
  pop:[-1,2,4,4,2,-1,-1,1,2,3],
  jazz:[3,2,1,2,-1,-1,0,2,3,3],
  classical:[4,3,2,0,-1,-1,0,2,3,4],
  vocal:[-2,-1,0,2,4,4,3,1,0,-1],
  hires:[4,3,1,0,0,1,2,4,5,5]
};
let rmEqGains=(()=>{try{const s=JSON.parse(localStorage.getItem("rmEqGains")||"null");return Array.isArray(s)&&s.length===10?s:rmEqPresets.flat.slice();}catch(_){return rmEqPresets.flat.slice();}})();
const rmFavs=(()=>{try{return new Set(JSON.parse(localStorage.getItem("rmFavs")||"[]"));}catch(_){return new Set();}})();
function rmSaveFavs(){try{localStorage.setItem("rmFavs",JSON.stringify(Array.from(rmFavs)));}catch(_){}}
function rmMetaOf(f){
  if(f._meta)return f._meta;
  const rel=f._rel||f.webkitRelativePath||f.name;
  const parts=rel.split("/");
  const folder=parts.length>1?parts.slice(0,-1).join("/"):"Root";
  const album=parts.length>1?parts[parts.length-2]:"Singles";
  const dot=f.name.lastIndexOf(".");
  const fmt=(dot>=0?f.name.slice(dot+1):"AUDIO").toUpperCase();
  const title=dot>0?f.name.slice(0,dot):f.name;
  f._meta={key:rel+"|"+f.size,rel,folder,album,artist:"",artUrl:"",fmt,title,tagsDone:false};
  return f._meta;
}
function rmDecodeText(bytes,enc){
  try{
    if(enc===1||enc===2)return new TextDecoder(enc===1?"utf-16":"utf-16be").decode(bytes).replace(/\0/g,"").trim();
    if(enc===3)return new TextDecoder("utf-8").decode(bytes).replace(/\0/g,"").trim();
    return new TextDecoder("iso-8859-1").decode(bytes).replace(/\0/g,"").trim();
  }catch{return "";}
}
async function rmReadTags(f){
  const m=rmMetaOf(f);
  if(m.tagsDone)return m;
  m.tagsDone=true;
  if(!m.artUrl&&rmFolderArt.has(m.folder))m.artUrl=rmFolderArt.get(m.folder);
  try{
    const buf=new Uint8Array(await f.slice(0,1048576).arrayBuffer());
    if(buf.length>=10&&buf[0]===0x49&&buf[1]===0x44&&buf[2]===0x33){
      const ver=buf[3],flags=buf[5];
      const tagSz=((buf[6]&0x7f)<<21)|((buf[7]&0x7f)<<14)|((buf[8]&0x7f)<<7)|(buf[9]&0x7f);
      let pos=10,end=Math.min(buf.length,10+tagSz);
      if((flags&0x40)&&pos+4<=end){
        const extSz=ver>=4?(((buf[pos]&0x7f)<<21)|((buf[pos+1]&0x7f)<<14)|((buf[pos+2]&0x7f)<<7)|(buf[pos+3]&0x7f)):((buf[pos]<<24)|(buf[pos+1]<<16)|(buf[pos+2]<<8)|buf[pos+3]);
        pos+=(ver>=4?extSz:(extSz+4));
      }
      if(ver===2){
        while(pos+6<=end){
          const fid=String.fromCharCode(buf[pos],buf[pos+1],buf[pos+2]);
          if(fid==="\0\0\0")break;
          const fsz=(buf[pos+3]<<16)|(buf[pos+4]<<8)|buf[pos+5];
          pos+=6;if(fsz<=0||pos+fsz>end)break;
          const fr=buf.subarray(pos,pos+fsz);pos+=fsz;
          if(fid==="PIC"&&!m.artUrl&&fr.length>6){
            const enc=fr[0];let p=5;
            if(enc===1||enc===2){while(p+1<fr.length&&(fr[p]!==0||fr[p+1]!==0))p+=2;p+=2;}
            else{while(p<fr.length&&fr[p]!==0)p++;p++;}
            if(p<fr.length)m.artUrl=URL.createObjectURL(new Blob([fr.subarray(p)],{type:"image/jpeg"}));
          }
        }
      }else while(pos+10<=end){
        const fid=String.fromCharCode(buf[pos],buf[pos+1],buf[pos+2],buf[pos+3]);
        if(fid==="\0\0\0\0")break;
        const fsz=ver>=4?(((buf[pos+4]&0x7f)<<21)|((buf[pos+5]&0x7f)<<14)|((buf[pos+6]&0x7f)<<7)|(buf[pos+7]&0x7f)):((buf[pos+4]<<24)|(buf[pos+5]<<16)|(buf[pos+6]<<8)|buf[pos+7]);
        pos+=10;
        if(fsz<=0||pos+fsz>end)break;
        const fr=buf.subarray(pos,pos+fsz);pos+=fsz;
        if(fid==="TALB"&&fr.length>1){const t=rmDecodeText(fr.subarray(1),fr[0]);if(t)m.album=t;}
        else if(fid==="TPE1"&&fr.length>1){const t=rmDecodeText(fr.subarray(1),fr[0]);if(t)m.artist=t;}
        else if(fid==="TIT2"&&fr.length>1){const t=rmDecodeText(fr.subarray(1),fr[0]);if(t)m.title=t;}
        else if(fid==="APIC"&&!m.artUrl&&fr.length>4){
          const enc=fr[0];let p=1;
          while(p<fr.length&&fr[p]!==0)p++;
          const mime=new TextDecoder("ascii").decode(fr.subarray(1,p))||"image/jpeg";
          p+=2;
          if(enc===1||enc===2){while(p+1<fr.length&&(fr[p]!==0||fr[p+1]!==0))p+=2;p+=2;}
          else{while(p<fr.length&&fr[p]!==0)p++;p++;}
          if(p<fr.length)m.artUrl=URL.createObjectURL(new Blob([fr.subarray(p)],{type:mime}));
        }
      }
      // Fallback: scan ID3 tag bytes for embedded JPEG (FF D8 FF) or PNG (89 50 4E 47)
      if(!m.artUrl){
        for(let i=10;i+8<end;i++){
          if(buf[i]===0x89&&buf[i+1]===0x50&&buf[i+2]===0x4e&&buf[i+3]===0x47){
            m.artUrl=URL.createObjectURL(new Blob([buf.subarray(i,end)],{type:"image/png"}));break;
          }
          if(buf[i]===0xff&&buf[i+1]===0xd8&&buf[i+2]===0xff&&(buf[i+3]===0xe0||buf[i+3]===0xe1||buf[i+3]===0xdb)){
            m.artUrl=URL.createObjectURL(new Blob([buf.subarray(i,end)],{type:"image/jpeg"}));break;
          }
        }
      }
    }else if(buf.length>=12&&buf[4]===0x66&&buf[5]===0x74&&buf[6]===0x79&&buf[7]===0x70){
      // MP4 / M4A: locate 'covr' -> 'data' atom in head OR tail (moov-at-end)
      const scanMp4=(arr)=>{
        for(let i=0;i+24<arr.length;i++){
          if(arr[i]===0x63&&arr[i+1]===0x6f&&arr[i+2]===0x76&&arr[i+3]===0x72&&
             arr[i+8]===0x64&&arr[i+9]===0x61&&arr[i+10]===0x74&&arr[i+11]===0x61){
            const dsz=((arr[i+4]<<24)|(arr[i+5]<<16)|(arr[i+6]<<8)|arr[i+7])>>>0;
            const imgStart=i+20,imgEnd=Math.min(arr.length,i+4+dsz);
            if(imgEnd>imgStart+16){
              const isPng=(arr[imgStart]===0x89&&arr[imgStart+1]===0x50);
              m.artUrl=URL.createObjectURL(new Blob([arr.subarray(imgStart,imgEnd)],{type:isPng?"image/png":"image/jpeg"}));
              return true;
            }
          }
        }
        return false;
      };
      if(!scanMp4(buf)&&f.size>1048576){
        const tail=new Uint8Array(await f.slice(Math.max(0,f.size-524288)).arrayBuffer());
        scanMp4(tail);
      }
    }else if(buf.length>=8&&buf[0]===0x66&&buf[1]===0x4c&&buf[2]===0x61&&buf[3]===0x43){
      let pos=4;
      while(pos+4<=buf.length){
        const hdr=buf[pos],isLast=(hdr&0x80)!==0,btype=hdr&0x7f;
        const blen=(buf[pos+1]<<16)|(buf[pos+2]<<8)|buf[pos+3];
        pos+=4;
        if(blen<=0||pos+blen>buf.length)break;
        const blk=buf.subarray(pos,pos+blen);pos+=blen;
        if(btype===4&&blk.length>=8){
          const vlen=blk[0]|(blk[1]<<8)|(blk[2]<<16)|(blk[3]<<24);
          let vp=4+vlen;
          if(vp+4<=blk.length){
            const cnt=blk[vp]|(blk[vp+1]<<8)|(blk[vp+2]<<16)|(blk[vp+3]<<24);vp+=4;
            for(let k=0;k<Math.min(cnt,64)&&vp+4<=blk.length;k++){
              const sl=blk[vp]|(blk[vp+1]<<8)|(blk[vp+2]<<16)|(blk[vp+3]<<24);vp+=4;
              if(sl<=0||vp+sl>blk.length)break;
              const s=new TextDecoder("utf-8").decode(blk.subarray(vp,vp+sl));vp+=sl;
              const eq=s.indexOf("=");if(eq>0){const ky=s.slice(0,eq).toUpperCase(),vl=s.slice(eq+1).trim();if(ky==="ALBUM"&&vl)m.album=vl;else if(ky==="ARTIST"&&vl)m.artist=vl;else if(ky==="TITLE"&&vl)m.title=vl;}
            }
          }
        }else if(btype===6&&!m.artUrl&&blk.length>=32){
          let pp=4;
          const ml=blk[pp]<<24|blk[pp+1]<<16|blk[pp+2]<<8|blk[pp+3];pp+=4;
          const mime=pp+ml<=blk.length?new TextDecoder("ascii").decode(blk.subarray(pp,pp+ml)):"image/jpeg";pp+=ml;
          if(pp+4<=blk.length){const dl=blk[pp]<<24|blk[pp+1]<<16|blk[pp+2]<<8|blk[pp+3];pp+=4+dl+16;}
          if(pp+4<=blk.length){const il=(blk[pp]<<24|blk[pp+1]<<16|blk[pp+2]<<8|blk[pp+3])>>>0;pp+=4;if(il>0&&pp+il<=blk.length)m.artUrl=URL.createObjectURL(new Blob([blk.subarray(pp,pp+il)],{type:mime||"image/jpeg"}));}
        }
        if(isLast)break;
      }
    }
  }catch{}
  return m;
}
function rmSetArt(url){
  const img=$("rmArtImg"),fb=$("rmArtFallback");
  if(!img||!fb)return;
  if(url){img.src=url;img.style.display="block";fb.style.display="none";}
  else{img.removeAttribute("src");img.style.display="none";fb.style.display="inline";}
}
function rmFmtTime(sec){sec=Math.max(0,Math.floor(sec));const m=Math.floor(sec/60),s=sec%60;return m+":"+(s<10?"0":"")+s;}
function rmDrawViz(bars){
  const cv=$("rmViz");if(!cv)return;
  const ctx=cv.getContext("2d"),w=cv.width,h=cv.height;
  ctx.clearRect(0,0,w,h);
  const n=24,bw=(w-16)/n;
  for(let i=0;i<n;i++){
    const v=bars?bars[i]:0.06;
    const bh=Math.max(3,Math.min(h-6,v*(h-6)));
    ctx.fillStyle=i%2?"rgba(56,189,248,0.85)":"rgba(129,140,248,0.85)";
    ctx.fillRect(8+i*bw+1,h-3-bh,Math.max(2,bw-3),bh);
  }
}
rmDrawViz(null);
function rmBuildEqChain(ctx,src){
  rmEqNodes=rmEqFreqs.map((freq,idx)=>{
    const bi=ctx.createBiquadFilter();
    bi.type=idx===0?"lowshelf":(idx===rmEqFreqs.length-1?"highshelf":"peaking");
    bi.frequency.value=freq;bi.Q.value=1.2;bi.gain.value=rmEqGains[idx]||0;
    return bi;
  });
  let cur=src;
  for(const nd of rmEqNodes){cur.connect(nd);cur=nd;}
  return cur;
}
function rmInitEqUi(){
  const box=$("rmEqSliders");if(!box)return;box.innerHTML="";
  rmEqFreqs.forEach((f,idx)=>{
    const col=document.createElement("div");
    const lbl=f>=1000?(f/1000)+"k":String(f);
    const val=document.createElement("div");val.textContent=(rmEqGains[idx]>0?"+":"")+rmEqGains[idx];val.style.cssText="color:var(--muted);margin-bottom:2px";
    const rng=document.createElement("input");rng.type="range";rng.min="-12";rng.max="12";rng.step="1";rng.value=String(rmEqGains[idx]);
    rng.style.cssText="writing-mode:vertical-lr;direction:rtl;height:70px;width:100%";
    rng.oninput=()=>{
      const g=+rng.value;rmEqGains[idx]=g;val.textContent=(g>0?"+":"")+g;
      if(rmEqNodes[idx])rmEqNodes[idx].gain.value=g;
      try{localStorage.setItem("rmEqGains",JSON.stringify(rmEqGains));}catch(_){}
    };
    const fl=document.createElement("div");fl.textContent=lbl;fl.style.cssText="color:var(--muted);margin-top:2px";
    col.append(val,rng,fl);box.appendChild(col);
  });
}
rmInitEqUi();
function rmCleanupLive(){
  rmLiveMode=false;rmLiveChunks=[];
  if(rmAudEl){try{rmAudEl.pause();}catch(_){}rmAudEl.src="";rmAudEl=null;}
  if(rmAudUrl){try{URL.revokeObjectURL(rmAudUrl);}catch(_){}rmAudUrl="";}
  if(rmProcNode){try{rmProcNode.disconnect();}catch(_){}rmProcNode.onaudioprocess=null;rmProcNode=null;}
  if(rmSrcNode){try{rmSrcNode.disconnect();}catch(_){}rmSrcNode=null;}
  if(rmAnalyser){try{rmAnalyser.disconnect();}catch(_){}rmAnalyser=null;}
  rmEqNodes.forEach(n=>{try{n.disconnect();}catch(_){}});rmEqNodes=[];
  if(rmGainNode){try{rmGainNode.disconnect();}catch(_){}rmGainNode=null;}
}
function rmEnsureCtx(){
  if(!rmCtx)rmCtx=new (window.AudioContext||window.webkitAudioContext)();
  if(rmCtx.state==="suspended")rmCtx.resume().catch(()=>{});
  return rmCtx;
}
function rmUpdateFavBtn(){
  const btn=$("rmFavNowBtn");if(!btn)return;
  if(rmIdx<0||!rmQueue[rmIdx]){btn.textContent="🤍";return;}
  btn.textContent=rmFavs.has(rmMetaOf(rmQueue[rmIdx]).key)?"❤️":"🤍";
}
function rmRenderQueue(){
  const ql=$("rmQueue");ql.innerHTML="";$("rmCount").textContent=`(${rmQueue.length})`;
  rmUpdateFavBtn();
  ["all","albums","folders","formats","favs"].forEach(t=>{
    const b=$("rmTab"+t[0].toUpperCase()+t.slice(1));
    if(b)b.className="btn"+(rmLibTab===t?"":" sec");
  });
  $("rmFolderBack").classList.toggle("hidden",!(rmLibTab==="folders"&&rmSelectedFolder));
  if(!rmQueue.length){ql.innerHTML='<div class="sub" style="padding:14px;text-align:center">No songs yet — click "📁 Scan Folder" to load your music library</div>';return;}
  const q=($("rmSearch").value||"").trim().toLowerCase();
  const sortMode=$("rmSort").value||"name";
  if(rmLibTab==="albums"&&!rmSelectedAlbum){
    const amap=new Map();
    for(const f of rmQueue){
      const m=rmMetaOf(f);
      if(q&&!m.album.toLowerCase().includes(q)&&!m.artist.toLowerCase().includes(q)&&!m.title.toLowerCase().includes(q))continue;
      if(!amap.has(m.album))amap.set(m.album,{cnt:0,first:f,art:m.artUrl||rmFolderArt.get(m.folder)||"",artist:m.artist});
      const ent=amap.get(m.album);ent.cnt++;if(!ent.art&&(m.artUrl||rmFolderArt.get(m.folder)))ent.art=m.artUrl||rmFolderArt.get(m.folder);
    }
    const albums=Array.from(amap.entries()).sort((a,b)=>a[0].localeCompare(b[0]));
    if(!albums.length){ql.innerHTML='<div class="sub" style="padding:14px;text-align:center">No matching albums</div>';return;}
    for(const [alb,info] of albums.slice(0,200)){
      const el=document.createElement("div");el.className="item";el.style.cursor="pointer";
      const thumb=document.createElement("div");thumb.style.cssText="width:40px;height:40px;flex-shrink:0;border-radius:8px;background:rgba(255,255,255,.06);border:1px solid var(--border);display:grid;place-items:center;overflow:hidden;font-size:18px";
      if(info.art){thumb.innerHTML=`<img src="${info.art}" style="width:100%;height:100%;object-fit:cover">`;}
      else{thumb.textContent="💿";rmReadTags(info.first).then(tm=>{if(tm.artUrl)thumb.innerHTML=`<img src="${tm.artUrl}" style="width:100%;height:100%;object-fit:cover">`;});}
      const left=document.createElement("div");left.style.cssText="flex:1;min-width:0";
      const nm=document.createElement("div");nm.className="name";nm.textContent=alb;
      const mt=document.createElement("div");mt.className="meta";mt.textContent=(info.artist?info.artist+" · ":"")+info.cnt+" track(s)";
      left.append(nm,mt);
      const pbtn=document.createElement("button");pbtn.className="btn";pbtn.style.cssText="padding:4px 9px;font-size:11px";pbtn.textContent="▶ Play";
      pbtn.onclick=ev=>{ev.stopPropagation();const firstIdx=rmQueue.findIndex(x=>rmMetaOf(x).album===alb);if(firstIdx>=0)rmPlayIdx(firstIdx);};
      el.onclick=()=>{rmSelectedAlbum=alb;rmPageLimit=120;rmRenderQueue();};
      el.append(thumb,left,pbtn);ql.appendChild(el);
    }
    return;
  }
  if(rmLibTab==="folders"&&!rmSelectedFolder){
    const map=new Map();
    for(const f of rmQueue){
      const m=rmMetaOf(f);
      if(q&&!m.folder.toLowerCase().includes(q)&&!m.title.toLowerCase().includes(q))continue;
      map.set(m.folder,(map.get(m.folder)||0)+1);
    }
    const dirs=Array.from(map.entries()).sort((a,b)=>a[0].localeCompare(b[0]));
    if(!dirs.length){ql.innerHTML='<div class="sub" style="padding:14px;text-align:center">No matching folders</div>';return;}
    for(const [dir,cnt] of dirs.slice(0,200)){
      const el=document.createElement("div");el.className="item";el.style.cursor="pointer";
      const left=document.createElement("div");left.style.cssText="flex:1;min-width:0";
      const nm=document.createElement("div");nm.className="name";nm.textContent="📁 "+dir;
      const mt=document.createElement("div");mt.className="meta";mt.textContent=cnt+" track(s)";
      left.append(nm,mt);
      const pbtn=document.createElement("button");pbtn.className="btn";pbtn.style.cssText="padding:4px 9px;font-size:11px";pbtn.textContent="▶ Play";
      pbtn.onclick=ev=>{ev.stopPropagation();const firstIdx=rmQueue.findIndex(x=>rmMetaOf(x).folder===dir);if(firstIdx>=0)rmPlayIdx(firstIdx);};
      el.onclick=()=>{rmSelectedFolder=dir;rmPageLimit=120;rmRenderQueue();};
      el.append(left,pbtn);ql.appendChild(el);
    }
    return;
  }
  if(rmLibTab==="formats"&&!rmSelectedFmt){
    const fmap=new Map();
    for(const f of rmQueue){const fmt=rmMetaOf(f).fmt;fmap.set(fmt,(fmap.get(fmt)||0)+1);}
    const fmts=Array.from(fmap.entries()).sort((a,b)=>b[1]-a[1]);
    for(const [fmt,cnt] of fmts){
      const el=document.createElement("div");el.className="item";el.style.cursor="pointer";
      el.innerHTML=`<div style="flex:1"><div class="name">💿 ${fmt}</div><div class="meta">${cnt} track(s)</div></div>`;
      el.onclick=()=>{rmSelectedFmt=fmt;rmPageLimit=120;rmRenderQueue();};
      ql.appendChild(el);
    }
    return;
  }
  let items=[];
  for(let i=0;i<rmQueue.length;i++){
    const f=rmQueue[i],m=rmMetaOf(f);
    if(rmLibTab==="folders"&&rmSelectedFolder&&m.folder!==rmSelectedFolder)continue;
    if(rmLibTab==="albums"&&rmSelectedAlbum&&m.album!==rmSelectedAlbum)continue;
    if(rmLibTab==="formats"&&rmSelectedFmt&&m.fmt!==rmSelectedFmt)continue;
    if(rmLibTab==="favs"&&!rmFavs.has(m.key))continue;
    if(q&&!m.title.toLowerCase().includes(q)&&!m.album.toLowerCase().includes(q)&&!m.artist.toLowerCase().includes(q)&&!m.folder.toLowerCase().includes(q)&&!m.fmt.toLowerCase().includes(q))continue;
    items.push({f,i,m});
  }
  if(sortMode==="name")items.sort((a,b)=>a.m.title.localeCompare(b.m.title));
  else if(sortMode==="folder")items.sort((a,b)=>a.m.folder.localeCompare(b.m.folder)||a.m.title.localeCompare(b.m.title));
  else if(sortMode==="format")items.sort((a,b)=>a.m.fmt.localeCompare(b.m.fmt)||a.m.title.localeCompare(b.m.title));
  else if(sortMode==="size")items.sort((a,b)=>b.f.size-a.f.size);
  if(rmLibTab==="albums"&&rmSelectedAlbum){
    const back=document.createElement("div");back.className="item";back.style.cursor="pointer";
    back.innerHTML=`<div class="name">⬅ All Albums (viewing ${escHtml(rmSelectedAlbum)})</div>`;
    back.onclick=()=>{rmSelectedAlbum=null;rmRenderQueue();};
    ql.appendChild(back);
  }
  if(rmLibTab==="formats"&&rmSelectedFmt){
    const back=document.createElement("div");back.className="item";back.style.cursor="pointer";
    back.innerHTML=`<div class="name">⬅ All Formats (viewing ${rmSelectedFmt})</div>`;
    back.onclick=()=>{rmSelectedFmt=null;rmRenderQueue();};
    ql.appendChild(back);
  }
  if(!items.length){ql.innerHTML+='<div class="sub" style="padding:14px;text-align:center">No matching tracks</div>';return;}
  for(const {f,i,m} of items.slice(0,rmPageLimit)){
    const el=document.createElement("div");el.className="item"+(i===rmIdx?" sel":"");
    const left=document.createElement("div");left.style.cssText="flex:1;min-width:0;cursor:pointer";
    const nm=document.createElement("div");nm.className="name";nm.textContent=(i===rmIdx?"🔊 ":"🎵 ")+m.title;
    const mt=document.createElement("div");mt.className="meta";mt.textContent=`${m.fmt} · ${fmtBytes(f.size)} · ${m.folder}`;
    left.append(nm,mt);left.onclick=()=>rmPlayIdx(i);
    const fav=document.createElement("button");fav.className="btn sec";fav.style.cssText="padding:4px 7px;font-size:11px";
    fav.textContent=rmFavs.has(m.key)?"❤️":"🤍";
    fav.onclick=ev=>{ev.stopPropagation();if(rmFavs.has(m.key))rmFavs.delete(m.key);else rmFavs.add(m.key);rmSaveFavs();rmRenderQueue();};
    const rm=document.createElement("button");rm.className="btn danger";rm.style.cssText="padding:4px 8px;font-size:11px";rm.textContent="✕";
    rm.onclick=ev=>{ev.stopPropagation();rmQueue.splice(i,1);if(i===rmIdx)rmStop();else if(i<rmIdx)rmIdx--;rmRenderQueue();};
    el.append(left,fav,rm);ql.appendChild(el);
  }
  if(items.length>rmPageLimit){
    const more=document.createElement("button");more.className="btn sec";more.style.cssText="width:100%;margin-top:6px";
    more.textContent=`Load more (${items.length-rmPageLimit} remaining)`;
    more.onclick=()=>{rmPageLimit+=150;rmRenderQueue();};
    ql.appendChild(more);
  }
}
function rmAddFiles(files){
  const startEmpty=rmQueue.length===0;
  const seen=new Set(rmQueue.map(x=>rmMetaOf(x).key));
  const allArr=Array.from(files);
  for(const img of allArr){
    if(/^(cover|folder|album|front|artwork)\.(jpe?g|png|webp)$/i.test(img.name)){
      const rel=img._rel||img.webkitRelativePath||img.name;
      const parts=rel.split("/");
      const dir=parts.length>1?parts.slice(0,-1).join("/"):"Root";
      if(!rmFolderArt.has(dir))rmFolderArt.set(dir,URL.createObjectURL(img));
    }
  }
  const picked=allArr.filter(f=>!/^\._/.test(f.name)&&(f.type.startsWith("audio/")||/\.(mp3|m4a|aac|flac|ogg|wav|opus|webm|mp4|aiff?|alac|wma)$/i.test(f.name)));
  picked.sort((a,b)=>(a._rel||a.webkitRelativePath||a.name).localeCompare(b._rel||b.webkitRelativePath||b.name));
  let added=0;
  for(const f of picked){const k=rmMetaOf(f).key;if(!seen.has(k)){seen.add(k);rmQueue.push(f);added++;}}
  rmRenderQueue();
  if(added)toast(`Scanned ${added} track(s)`);
  else toast("No new supported audio files found");
  if(startEmpty&&rmQueue.length>0)rmPlayIdx(0);
}
)HTML";

const char kIndexHtmlScript3[] = R"HTML(
async function rmCollectDropped(items){
  const out=[];
  async function walk(entry,prefix){
    if(entry.isFile){
      await new Promise(res=>entry.file(f=>{if(prefix)f._rel=prefix+f.name;out.push(f);res();},()=>res()));
    }else if(entry.isDirectory){
      const rd=entry.createReader();
      await new Promise(res=>{
        const readBatch=()=>rd.readEntries(async ents=>{
          if(!ents.length)return res();
          for(const en of ents)await walk(en,prefix+entry.name+"/");
          readBatch();
        },()=>res());
        readBatch();
      });
    }
  }
  for(const it of items){
    const en=it.webkitGetAsEntry?it.webkitGetAsEntry():null;
    if(en)await walk(en,"");
    else{const f=it.getAsFile&&it.getAsFile();if(f)out.push(f);}
  }
  return out;
}
function rmDecodeTo48k(ab){
  const ctx=rmEnsureCtx();
  return ctx.decodeAudioData(ab).then(async buf=>{
    const hasEq=rmEqGains.some(g=>g!==0);
    if(hasEq&&window.OfflineAudioContext){
      const outLen=Math.floor(buf.duration*48000);
      const off=new OfflineAudioContext(2,outLen,48000);
      const src=off.createBufferSource();src.buffer=buf;
      const tail=rmBuildEqChain(off,src);tail.connect(off.destination);
      src.start(0);
      const ren=await off.startRendering();
      rmEqNodes=[];
      return {l:ren.getChannelData(0),r:ren.numberOfChannels>1?ren.getChannelData(1):ren.getChannelData(0),len:ren.length};
    }
    const sr=buf.sampleRate,len=buf.length,c0=buf.getChannelData(0),c1=buf.numberOfChannels>1?buf.getChannelData(1):c0;
    if(sr===48000)return {l:c0,r:c1,len};
    const outLen=Math.floor(len*48000/sr),ol=new Float32Array(outLen),or=new Float32Array(outLen);
    for(let i=0;i<outLen;i++){const p=i*sr/48000,i0=Math.floor(p),i1=Math.min(i0+1,len-1),t=p-i0;ol[i]=c0[i0]*(1-t)+c0[i1]*t;or[i]=c1[i0]*(1-t)+c1[i1]*t;}
    return {l:ol,r:or,len:outLen};
  });
}
async function rmSyncCover(f){
  try{
    const m=await rmReadTags(f);
    if(m&&m.artUrl){
      let b=await(await fetch(m.artUrl)).arrayBuffer();
      // Downscale oversized covers (>1MB) to crisp 512x512 JPEG for PS5 UI3
      if(b.byteLength>1000000){
        try{
          const bmp=await createImageBitmap(new Blob([b]));
          const cv=document.createElement("canvas");cv.width=512;cv.height=512;
          cv.getContext("2d").drawImage(bmp,0,0,512,512);
          const jb=await new Promise(res=>cv.toBlob(res,"image/jpeg",0.88));
          if(jb)b=await jb.arrayBuffer();
        }catch(_){}
      }
      await fetch("/api/audio/cover",{method:"POST",body:b});
    }else{
      await fetch("/api/audio/cover",{method:"POST",body:""});
    }
  }catch(_){}
}
async function rmStartControl(f,gen){
  const m=await rmReadTags(f).catch(()=>null);
  const title=(m&&m.title)?m.title:f.name;
  const artist=(m&&m.artist)?m.artist:"";
  const album=(m&&m.album)?m.album:"";
  const r=await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmd:"start",gen,title,artist,album})});
  rmSyncCover(f);
  return r;
}
async function rmStartLiveFallback(f,myGen){
  const ctx=rmEnsureCtx();
  rmAudEl=document.createElement("audio");
  rmAudEl.preload="auto";
  rmAudEl.muted=false;
  rmAudEl.volume=1.0;
  rmAudUrl=URL.createObjectURL(f);
  rmAudEl.src=rmAudUrl;
  await new Promise((res,rej)=>{
    rmAudEl.oncanplay=()=>res();
    rmAudEl.onerror=()=>rej(new Error("Audio element load error"));
  });
  if(myGen!==rmGen)return;
  const r=await rmStartControl(f,myGen);
  const d=await r.json();if(!d.ok){$("rmState").textContent=d.error||"Audio Error";return toast(d.error||"PS5 AudioOut failed");}
  rmLiveMode=true;rmLiveChunks=[];
  rmSrcNode=ctx.createMediaElementSource(rmAudEl);
  const eqTail=rmBuildEqChain(ctx,rmSrcNode);
  rmAnalyser=ctx.createAnalyser();rmAnalyser.fftSize=64;
  rmProcNode=ctx.createScriptProcessor(4096,2,2);
  rmGainNode=ctx.createGain();rmGainNode.gain.value=0;
  const sr=ctx.sampleRate;
  rmProcNode.onaudioprocess=ev=>{
    if(!rmLiveMode||myGen!==rmGen||rmPaused)return;
    const ib=ev.inputBuffer,c0=ib.getChannelData(0),c1=ib.numberOfChannels>1?ib.getChannelData(1):c0,len=ib.length;
    const outLen=sr===48000?len:Math.floor(len*48000/sr);
    const pcm=new Int16Array(outLen*2);
    for(let k=0;k<outLen;k++){
      const p=sr===48000?k:(k*sr/48000),i0=Math.floor(p),i1=Math.min(i0+1,len-1),t=p-i0;
      const l=Math.max(-1,Math.min(1,c0[i0]*(1-t)+c0[i1]*t)),rr=Math.max(-1,Math.min(1,c1[i0]*(1-t)+c1[i1]*t));
      pcm[k*2]=l<0?l*32768:l*32767;pcm[k*2+1]=rr<0?rr*32768:rr*32767;
    }
    rmLiveChunks.push(pcm);
  };
  eqTail.connect(rmAnalyser);rmAnalyser.connect(rmProcNode);rmProcNode.connect(rmGainNode);rmGainNode.connect(ctx.destination);
  rmAudEl.onended=()=>{if(myGen===rmGen){if(rmLoop===2)rmPlayIdx(rmIdx);else rmNext(true);}};
  await rmAudEl.play();
  rmKeepAliveStart();
  $("rmPlayBtn").textContent="⏸️ Pause";$("rmState").textContent="Streaming Hi-Res";
  if(!rmPumpTmr)rmPumpTmr=setInterval(rmPump,120);
}
async function rmPlayIdx(i){
  if(i<0||i>=rmQueue.length)return;
  rmCleanupLive();
  rmIdx=i;rmGen++;const myGen=rmGen;rmPaused=false;rmPcmL=rmPcmR=null;rmTotal=rmSent=0;rmRenderQueue();
  const f=rmQueue[i],m=rmMetaOf(f);
  $("rmTitle").textContent=m.title;
  $("rmMeta").textContent=`${m.artist?m.artist+" · ":""}${m.album} · ${m.fmt} · ${fmtBytes(f.size)}`;
  rmSetArt(m.artUrl||rmFolderArt.get(m.folder)||"");
  rmReadTags(f).then(tm=>{
    if(myGen!==rmGen)return;
    $("rmTitle").textContent=tm.title;
    $("rmMeta").textContent=`${tm.artist?tm.artist+" · ":""}${tm.album} · ${tm.fmt} · ${fmtBytes(f.size)}`;
    rmSetArt(tm.artUrl||rmFolderArt.get(tm.folder)||"");
    if("mediaSession" in navigator){
      try{navigator.mediaSession.metadata=new MediaMetadata({title:tm.title,artist:tm.artist||"MaxHEN Studio",album:tm.album,artwork:tm.artUrl?[{src:tm.artUrl}]:[]});}catch{}
    }
  });
  $("rmState").textContent="Decoding...";
  try{
    const dec=await rmDecodeTo48k(await f.arrayBuffer());
    if(myGen!==rmGen)return;
    rmPcmL=dec.l;rmPcmR=dec.r;rmTotal=dec.len;rmSent=0;rmBaseFrame=0;
    const r=await rmStartControl(f,myGen);
    const d=await r.json();if(!d.ok){$("rmState").textContent=d.error||"Audio Error";return toast(d.error||"PS5 AudioOut failed");}
    $("rmPlayBtn").textContent="⏸️ Pause";$("rmState").textContent="Streaming";
    rmKeepAliveStart();
    if(!rmPumpTmr)rmPumpTmr=setInterval(rmPump,180);
    rmPump();
  }catch(_){
    if(myGen!==rmGen)return;
    try{await rmStartLiveFallback(f,myGen);}
    catch(e2){$("rmState").textContent="Decode failed";toast("Cannot play "+f.name);if(rmQueue.length>1&&i+1<rmQueue.length)setTimeout(()=>rmPlayIdx(i+1),300);}
  }
}
async function rmPump(){
  if(rmBusy||rmIdx<0)return;
  if(!rmLiveMode&&!rmPcmL)return;
  rmBusy=true;
  try{
    if(rmLiveMode){
      if(rmAnalyser){
        const bins=new Uint8Array(rmAnalyser.frequencyBinCount);
        rmAnalyser.getByteFrequencyData(bins);
        const bars=[];for(let b=0;b<24;b++)bars.push((bins[b%bins.length]||0)/255);
        rmDrawViz(bars);
      }
      if(rmLiveChunks.length){
        const batch=rmLiveChunks.splice(0,rmLiveChunks.length);
        let tot=0;for(const b of batch)tot+=b.length;
        const merged=new Int16Array(tot);let off=0;
        for(const b of batch){merged.set(b,off);off+=b.length;}
        const t0=performance.now();
        await fetch("/api/audio/push?gen="+rmGen,{method:"POST",body:merged.buffer});
        const dt=Math.max(0.001,(performance.now()-t0)/1000);
        rmRateBps=merged.byteLength/dt;
      }
      const r=await fetch("/api/audio/status");const st=await r.json();
      if(st.ok&&st.gen===rmGen&&rmAudEl){
        const curSec=rmAudEl.currentTime||0,totSec=rmAudEl.duration||0;
        $("rmTime").textContent=rmFmtTime(curSec)+" / "+rmFmtTime(totSec);
        $("rmBuf").textContent="Buffer: "+(st.buffered_ms/1000).toFixed(1)+"s"+(rmRateBps>0?" • "+fmtBytes(rmRateBps)+"/s":"");
        $("rmSeek").value=totSec>0?Math.min(1000,Math.floor(curSec*1000/totSec)):0;
        $("rmState").textContent=st.paused?"Paused":(st.error?"Error: "+st.error:"Playing Hi-Res on PS5"+(st.port?" ["+st.port+"]":""));
      }
      rmBusy=false;return;
    }
    const r=await fetch("/api/audio/status");const st=await r.json();
    if(!st.ok||!st.playing||st.gen!==rmGen){rmBusy=false;return;}
    const curSec=(rmBaseFrame/48000)+(st.played_ms/1000),totSec=rmTotal/48000;
    const playFrame=Math.min(rmTotal-1,Math.floor(curSec*48000));
    if(rmPcmL&&playFrame>=0&&!st.paused){
      const bars=[];const step=Math.max(1,Math.floor(512/24));
      for(let b=0;b<24;b++){const idx=Math.min(rmTotal-1,playFrame+b*step);bars.push(Math.min(1,Math.abs(rmPcmL[idx]||0)*2.4));}
      rmDrawViz(bars);
    }
    $("rmTime").textContent=rmFmtTime(curSec)+" / "+rmFmtTime(totSec);
    $("rmBuf").textContent="Buffer: "+(st.buffered_ms/1000).toFixed(1)+"s"+(rmRateBps>0?" • "+fmtBytes(rmRateBps)+"/s":"");
    $("rmSeek").value=totSec>0?Math.min(1000,Math.floor(curSec*1000/totSec)):0;
    $("rmState").textContent=st.paused?"Paused":(st.error?"Error: "+st.error:"Playing on PS5"+(st.port?" ["+st.port+"]":""));
    if(!st.paused&&st.buffered_ms<2500&&rmSent<rmTotal){
      const frames=Math.min(24000,rmTotal-rmSent);
      const buf=new Int16Array(frames*2);
      for(let k=0;k<frames;k++){
        const l=Math.max(-1,Math.min(1,rmPcmL[rmSent+k])),rr=Math.max(-1,Math.min(1,rmPcmR[rmSent+k]));
        buf[k*2]=l<0?l*32768:l*32767;buf[k*2+1]=rr<0?rr*32768:rr*32767;
      }
      const t0=performance.now();
      const pr=await fetch("/api/audio/push?gen="+rmGen,{method:"POST",body:buf.buffer});
      const pd=await pr.json();
      if(pd.ok){
        rmSent+=frames;
        const dt=Math.max(0.001,(performance.now()-t0)/1000);
        rmRateBps=buf.byteLength/dt;
      }
    }else if(rmSent>=rmTotal&&st.buffered_ms<=30&&!st.paused){
      rmBusy=false;
      if(rmLoop===2)rmPlayIdx(rmIdx);
      else rmNext(true);
      return;
    }
  }catch(_){}
  rmBusy=false;
}
function rmNext(auto){
  if(!rmQueue.length)return;
  if(rmShuf&&rmQueue.length>1){let n=rmIdx;while(n===rmIdx)n=Math.floor(Math.random()*rmQueue.length);rmPlayIdx(n);}
  else if(rmIdx+1<rmQueue.length)rmPlayIdx(rmIdx+1);
  else if(rmLoop===1||!auto)rmPlayIdx(0);
  else rmStop();
}
async function rmStop(){
  rmGen++;rmPcmL=rmPcmR=null;rmTotal=rmSent=rmRateBps=0;rmCleanupLive();rmKeepAliveStop();rmDrawViz(null);
  if(rmPumpTmr){clearInterval(rmPumpTmr);rmPumpTmr=null;}
  await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmd:"stop"})}).catch(()=>{});
  $("rmState").textContent="Stopped";$("rmPlayBtn").textContent="▶️ Play";$("rmSeek").value=0;$("rmTime").textContent="0:00 / 0:00";$("rmBuf").textContent="Buffer: 0.0s";
}
async function rmPickFolder(){
  if(window.showDirectoryPicker){
    try{
      const dir=await window.showDirectoryPicker();
      const out=[];
      async function walkDir(d,prefix){
        for await(const [name,h] of d.entries()){
          if(h.kind==="file"){
            const f=await h.getFile();
            f._rel=prefix+name;
            out.push(f);
          }else if(h.kind==="directory"){
            await walkDir(h,prefix+name+"/");
          }
        }
      }
      await walkDir(dir,dir.name+"/");
      rmAddFiles(out);
      return;
    }catch(e){
      if(e&&e.name==="AbortError")return;
    }
  }
  $("rmFolderIn").click();
}
$("rmDrop").onclick=ev=>{if(ev.target.tagName!=="BUTTON")rmPickFolder();};
$("rmPickFilesBtn").onclick=ev=>{ev.stopPropagation();$("rmFileIn").click();};
$("rmPickFolderBtn").onclick=ev=>{ev.stopPropagation();rmPickFolder();};
$("rmAddBtn").onclick=()=>$("rmFileIn").click();
$("rmAddDirBtn").onclick=()=>rmPickFolder();
$("rmFileIn").onchange=e=>{if(e.target.files.length)rmAddFiles(e.target.files);e.target.value="";};
$("rmFolderIn").onchange=e=>{if(e.target.files.length)rmAddFiles(e.target.files);e.target.value="";};
$("rmDrop").ondragover=e=>{e.preventDefault();$("rmDrop").classList.add("drag");};
$("rmDrop").ondragleave=()=>$("rmDrop").classList.remove("drag");
$("rmDrop").ondrop=async e=>{
  e.preventDefault();$("rmDrop").classList.remove("drag");
  if(e.dataTransfer.items&&e.dataTransfer.items.length){
    const list=await rmCollectDropped(e.dataTransfer.items);
    if(list.length)rmAddFiles(list);
  }else if(e.dataTransfer.files.length){
    rmAddFiles(e.dataTransfer.files);
  }
};
$("rmPlayBtn").onclick=async()=>{
  if(rmIdx<0){if(rmQueue.length)rmPlayIdx(0);return;}
  rmPaused=!rmPaused;
  if(rmPaused)rmKeepAliveStop();else rmKeepAliveStart();
  if(rmLiveMode&&rmAudEl){if(rmPaused)rmAudEl.pause();else rmAudEl.play().catch(()=>{});}
  await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmd:rmPaused?"pause":"resume"})});
  $("rmPlayBtn").textContent=rmPaused?"▶️ Resume":"⏸️ Pause";
};
$("rmStopBtn").onclick=rmStop;
$("rmPrevBtn").onclick=()=>rmPlayIdx(rmIdx>0?rmIdx-1:rmQueue.length-1);
$("rmNextBtn").onclick=()=>rmNext(false);
let rmMuted=false,rmPrevVol=85;
let rmBgmMuted=false;
$("rmBgmMuteBtn").onclick=async()=>{
  rmBgmMuted=!rmBgmMuted;
  try{
    const r=await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmd:"bgm_mute",muted:rmBgmMuted})});
    const d=await r.json();
    if(d.ok){
      $("rmBgmMuteBtn").textContent=rmBgmMuted?"🔊 Unmute BGM":"🔇 Mute BGM";
      $("rmBgmMuteBtn").style.borderColor=rmBgmMuted?"var(--accent)":"";
      toast(rmBgmMuted?"Console Home/Game BGM Muted":"Console BGM Restored");
    }
  }catch{rmBgmMuted=!rmBgmMuted;}
};
$("rmMuteBtn").onclick=()=>{
  rmMuted=!rmMuted;
  if(rmMuted){rmPrevVol=Number($("rmVol").value)||85;$("rmVol").value=0;$("rmMuteBtn").textContent="🔇";}
  else{$("rmVol").value=rmPrevVol||85;$("rmMuteBtn").textContent="🔊";}
  $("rmVol").oninput();
};
if("mediaSession" in navigator){
  try{
    navigator.mediaSession.setActionHandler("previoustrack",()=>$("rmPrevBtn").click());
    navigator.mediaSession.setActionHandler("nexttrack",()=>rmNext(false));
    navigator.mediaSession.setActionHandler("play",()=>{if(rmPaused)$("rmPlayBtn").click();});
    navigator.mediaSession.setActionHandler("pause",()=>{if(!rmPaused)$("rmPlayBtn").click();});
  }catch{}
}
let rmKeepEl=null;
function rmKeepAliveStart(){
  try{
    if(!rmKeepEl){
      // 1-second 8kHz mono silent WAV keeps mobile browsers streaming when screen locks
      const b=new ArrayBuffer(44+8000);const v=new DataView(b);
      const ws=(o,s)=>{for(let i=0;i<s.length;i++)v.setUint8(o+i,s.charCodeAt(i));};
      ws(0,"RIFF");v.setUint32(4,36+8000,true);ws(8,"WAVEfmt ");v.setUint32(16,16,true);
      v.setUint16(20,1,true);v.setUint16(22,1,true);v.setUint32(24,8000,true);v.setUint32(28,8000,true);
      v.setUint16(32,1,true);v.setUint16(34,8,true);ws(36,"data");v.setUint32(40,8000,true);
      new Uint8Array(b,44).fill(128);
      rmKeepEl=new Audio(URL.createObjectURL(new Blob([b],{type:"audio/wav"})));
      rmKeepEl.loop=true;rmKeepEl.volume=0.01;
    }
    rmKeepEl.play().catch(()=>{});
    if("mediaSession" in navigator)navigator.mediaSession.playbackState="playing";
  }catch{}
}
function rmKeepAliveStop(){
  try{
    if(rmKeepEl)rmKeepEl.pause();
    if("mediaSession" in navigator)navigator.mediaSession.playbackState="paused";
  }catch{}
}
document.addEventListener("visibilitychange",()=>{
  if(!rmPaused&&rmIdx>=0){
    if(rmCtx&&rmCtx.state==="suspended")rmCtx.resume().catch(()=>{});
    if(rmKeepEl&&rmKeepEl.paused)rmKeepEl.play().catch(()=>{});
  }
});
document.addEventListener("keydown",(e)=>{
  if(e.target&&(e.target.tagName==="INPUT"||e.target.tagName==="TEXTAREA"||e.target.tagName==="SELECT"))return;
  if($("tab-music").classList.contains("hidden"))return;
  if(e.code==="Space"){e.preventDefault();$("rmPlayBtn").click();}
  else if(e.key==="n"||e.key==="N"){rmNext(false);}
  else if(e.key==="p"||e.key==="P"){$("rmPrevBtn").click();}
});
$("rmLoopBtn").onclick=()=>{rmLoop=(rmLoop+1)%3;$("rmLoopBtn").textContent=rmLoop===0?"🔁 Off":(rmLoop===1?"🔁 All":"🔂 One");};
$("rmShufBtn").onclick=()=>{rmShuf=!rmShuf;$("rmShufBtn").textContent=rmShuf?"🔀 On":"🔀 Off";};
$("rmEqToggleBtn").onclick=()=>$("rmEqPanel").classList.toggle("hidden");
$("rmEqPreset").onchange=()=>{
  const p=rmEqPresets[$("rmEqPreset").value];if(!p)return;
  rmEqGains=p.slice();
  try{localStorage.setItem("rmEqGains",JSON.stringify(rmEqGains));}catch(_){}
  rmInitEqUi();
  rmEqNodes.forEach((n,idx)=>{if(n)n.gain.value=rmEqGains[idx];});
};
$("rmSleepBtn").onclick=()=>{
  const opts=[0,15,30,60];
  rmSleepMin=opts[(opts.indexOf(rmSleepMin)+1)%opts.length];
  if(rmSleepTimer){clearTimeout(rmSleepTimer);rmSleepTimer=null;}
  $("rmSleepBtn").textContent=rmSleepMin?`⏲️ ${rmSleepMin}m`:"⏲️ Off";
  if(rmSleepMin){rmSleepTimer=setTimeout(()=>{rmStop();rmSleepMin=0;$("rmSleepBtn").textContent="⏲️ Off";toast("Sleep timer stopped playback");},rmSleepMin*60000);}
};
$("rmFavNowBtn").onclick=()=>{
  if(rmIdx<0||!rmQueue[rmIdx])return;
  const k=rmMetaOf(rmQueue[rmIdx]).key;
  if(rmFavs.has(k))rmFavs.delete(k);else rmFavs.add(k);
  rmSaveFavs();rmRenderQueue();
};
$("rmTabAll").onclick=()=>{rmLibTab="all";rmSelectedFolder=null;rmSelectedAlbum=null;rmSelectedFmt=null;rmPageLimit=120;rmRenderQueue();};
$("rmTabAlbums").onclick=()=>{rmLibTab="albums";rmSelectedAlbum=null;rmPageLimit=120;rmRenderQueue();};
$("rmTabFolders").onclick=()=>{rmLibTab="folders";rmSelectedFolder=null;rmPageLimit=120;rmRenderQueue();};
$("rmTabFormats").onclick=()=>{rmLibTab="formats";rmSelectedFmt=null;rmPageLimit=120;rmRenderQueue();};
$("rmTabFavs").onclick=()=>{rmLibTab="favs";rmPageLimit=120;rmRenderQueue();};
$("rmFolderBack").onclick=()=>{rmSelectedFolder=null;rmPageLimit=120;rmRenderQueue();};
$("rmSearch").oninput=()=>{rmPageLimit=120;rmRenderQueue();};
$("rmSort").onchange=()=>{rmPageLimit=120;rmRenderQueue();};
$("rmClrBtn").onclick=()=>{rmQueue=[];rmIdx=-1;rmSelectedFolder=null;rmSelectedAlbum=null;rmSelectedFmt=null;rmSetArt("");rmStop();rmRenderQueue();};
$("rmVol").oninput=async()=>{
  const v=+$("rmVol").value;$("rmVolTxt").textContent=v+"%";
  await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmd:"volume",volume:v})}).catch(()=>{});
};
$("rmSeek").onchange=async()=>{
  if(rmIdx<0)return;
  if(rmLiveMode&&rmAudEl&&rmAudEl.duration){
    rmAudEl.currentTime=(+$("rmSeek").value/1000)*rmAudEl.duration;
    rmLiveChunks=[];rmGen++;
    await rmStartControl(rmQueue[rmIdx],rmGen);
    return;
  }
  if(!rmTotal)return;
  rmGen++;const f=Math.floor((+$("rmSeek").value/1000)*rmTotal);
  rmSent=f;rmBaseFrame=f;
  await rmStartControl(rmQueue[rmIdx],rmGen);
  rmPump();
};
rmRenderQueue();

function makeQrSvg(text){
  const b=[];const u=new TextEncoder().encode(text);
  if(u.length>53)return '<div style="color:#000;font-size:12px">URL too long for QR</div>';
  b.push(0x40|(u.length>>4),((u.length&0xf)<<4)|(u[0]>>4));
  for(let i=0;i<u.length-1;i++)b.push(((u[i]&0xf)<<4)|(u[i+1]>>4));
  b.push((u[u.length-1]&0xf)<<4);
  for(let i=0;b.length<55;i++)b.push(i%2?0x11:0xec);
  const gfExp=new Uint8Array(512),gfLog=new Uint8Array(256);
  let x=1;for(let i=0;i<255;i++){gfExp[i]=x;gfLog[x]=i;x<<=1;if(x&256)x^=0x11d;}
  for(let i=255;i<512;i++)gfExp[i]=gfExp[i-255];
  const mul=(a,b)=>(!a||!b)?0:gfExp[gfLog[a]+gfLog[b]];
  let g=[1];for(let i=0;i<15;i++){const ng=new Array(g.length+1).fill(0);for(let j=0;j<g.length;j++){ng[j]^=g[j];ng[j+1]^=mul(g[j],gfExp[i]);}g=ng;}
  const ec=new Array(15).fill(0);
  for(const d of b){const f=d^ec.shift();ec.push(0);if(f)for(let j=0;j<15;j++)ec[j]^=mul(g[j+1],f);}
  const cw=b.concat(ec);const N=29;
  const m=Array.from({length:N},()=>Array(N).fill(-1));
  const res=Array.from({length:N},()=>Array(N).fill(false));
  const set=(r,c,v)=>{m[r][c]=v?1:0;res[r][c]=true;};
  const finder=(r0,c0)=>{for(let r=-1;r<=7;r++)for(let c=-1;c<=7;c++){const rr=r0+r,cc=c0+c;if(rr<0||rr>=N||cc<0||cc>=N)continue;const on=r>=0&&r<=6&&c>=0&&c<=6&&(r===0||r===6||c===0||c===6||(r>=2&&r<=4&&c>=2&&c<=4));set(rr,cc,on);}};
  finder(0,0);finder(0,N-7);finder(N-7,0);
  for(let r=20;r<=24;r++)for(let c=20;c<=24;c++)set(r,c,r===20||r===24||c===20||c===24||(r===22&&c===22));
  for(let i=8;i<N-8;i++){if(!res[6][i])set(6,i,i%2===0);if(!res[i][6])set(i,6,i%2===0);}
  for(let i=0;i<9;i++){if(!res[8][i])res[8][i]=true;if(!res[i][8])res[i][8]=true;}
  for(let i=0;i<8;i++){res[8][N-1-i]=true;res[N-1-i][8]=true;}
  set(N-8,8,true);
  let bi=0,up=true;
  for(let c=N-1;c>=1;c-=2){
    if(c===6)c=5;
    for(let k=0;k<N;k++){
      const r=up?N-1-k:k;
      for(let dc=0;dc<2;dc++){
        const cc=c-dc;
        if(!res[r][cc]){const bit=bi<cw.length*8?((cw[bi>>3]>>(7-(bi&7)))&1):0;m[r][cc]=bit^((r+cc)%2===0?1:0);bi++;}
      }
    }
    up=!up;
  }
  const fmt=0x77C4;
  for(let i=0;i<15;i++){
    const v=(fmt>>i)&1;
    if(i<6)m[i][8]=v;else if(i<8)m[i+1][8]=v;else m[N-15+i][8]=v;
    if(i<8)m[8][N-1-i]=v;else if(i<9)m[8][15-i]=v;else m[8][14-i]=v;
  }
  let rects="";
  for(let r=0;r<N;r++)for(let c=0;c<N;c++)if(m[r][c]===1)rects+=`<rect x="${c+2}" y="${r+2}" width="1" height="1"/>`;
  return `<svg viewBox="0 0 ${N+4} ${N+4}" width="210" height="210" shape-rendering="crispEdges"><rect width="${N+4}" height="${N+4}" fill="#fff"/><g fill="#000">${rects}</g></svg>`;
}
$("qrBtn").onclick=()=>{
  const u=location.origin+"/";
  $("qrBox").innerHTML=makeQrSvg(u);
  $("qrUrlText").textContent=u;
  $("qrModal").classList.remove("hidden");
};

let artTid="";
function openArtModal(tid,title){
  artTid=tid;$("artTitle").textContent="🎨 "+title+" ("+tid+")";
  $("artFileIn").value="";$("artModal").classList.remove("hidden");
}
$("artSaveBtn").onclick=async()=>{
  const f=$("artFileIn").files[0];if(!f||!artTid)return toast("Pick a PNG image");
  $("artSaveBtn").disabled=true;
  try{
    const kind=$("artKindSel").value;
    const r=await fetch("/api/games/set_art?tid="+encodeURIComponent(artTid)+"&kind="+encodeURIComponent(kind),{method:"POST",body:f});
    const d=await r.json();toast(d.message||(d.ok?"Updated!":"Failed"));
    if(d.ok){$("artModal").classList.add("hidden");gamesLoad();}
  }catch{toast("Upload failed");}
  $("artSaveBtn").disabled=false;
};

$("spdBtn").onclick=async()=>{
  $("spdBtn").disabled=true;$("spdRes").textContent="Testing Download (16 MB)...";
  try{
    const t0=performance.now();
    const r=await fetch("/api/system/speedtest_dl?mb=16");const ab=await r.arrayBuffer();
    const dlSec=Math.max(.05,(performance.now()-t0)/1000);
    const dlMbps=((ab.byteLength/1048576)/dlSec).toFixed(1);
    $("spdRes").textContent=`DL: ${dlMbps} MB/s • Testing Upload (16 MB)...`;
    const u0=performance.now();
    await fetch("/api/system/speedtest_ul",{method:"POST",body:new Uint8Array(16*1024*1024)});
    const ulSec=Math.max(.05,(performance.now()-u0)/1000);
    const ulMbps=(16/ulSec).toFixed(1);
    $("spdRes").textContent=`⚡ DL: ${dlMbps} MB/s (${(dlMbps*8).toFixed(0)} Mbps) • UL: ${ulMbps} MB/s (${(ulMbps*8).toFixed(0)} Mbps)`;
  }catch{toast("Speedtest failed");}
  $("spdBtn").disabled=false;
};

async function mountsLoad(){
  const r=await fetch("/api/system/mounts");const d=await r.json();
  const ml=$("mountsList");ml.innerHTML="";
  for(const m of (d.mounts||[])){
    const used=Math.max(0,m.total-m.free),pct=m.total?Math.round(used*100/m.total):0;
    const el=document.createElement("div");el.className="item";
    el.innerHTML=`<div class="name">${escHtml(m.path)}</div><div class="meta">${fmtBytes(m.free)} free / ${fmtBytes(m.total)} (${pct}% used)</div>`;
    ml.appendChild(el);
  }
}
const origToolsLoad=toolsLoad;
toolsLoad=async function(){mountsLoad();return origToolsLoad();};

async function fmGlobalSearch(minMb){
  const root=fmPanes[fmActive].cur||"/data";
  const q=$("fmGlobalQ").value.trim();
  if(!q&&!minMb)return toast("Enter search query or click >100MB");
  const box=$("fmSearchRes");box.classList.remove("hidden");box.innerHTML='<div class="sub">Searching '+escHtml(root)+'...</div>';
  const r=await fetch("/api/fs/search?root="+encodeURIComponent(root)+"&q="+encodeURIComponent(q)+(minMb?("&min_mb="+minMb):""));
  const d=await r.json();box.innerHTML="";
  const arr=d.items||[];
  if(!arr.length){box.innerHTML='<div class="sub">No matches found</div>';return;}
  for(const it of arr){
    const row=document.createElement("div");row.className="item";row.style.padding="6px 10px";
    row.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${it.dir?"📁 ":"📄 "}${escHtml(it.name)}</div><div class="meta">${escHtml(it.path)} • ${it.dir?"Folder":fmtBytes(it.size)}</div></div>`;
    const go=document.createElement("button");go.className="btn sec";go.style.cssText="padding:4px 8px;font-size:11px";go.textContent="Open";
    go.onclick=()=>{const dir=it.dir?it.path:(it.path.slice(0,it.path.lastIndexOf("/"))||"/");fmLoad(fmActive,dir);box.classList.add("hidden");};
    row.appendChild(go);box.appendChild(row);
  }
}
$("fmGlobalGoBtn").onclick=()=>fmGlobalSearch(0);
$("fmBigFilesBtn").onclick=()=>fmGlobalSearch(100);

function ovPreviewUpdate(){
  const x=Number($("cfgOvX").value||0),y=Number($("cfgOvY").value||0);
  const bx=$("ovPreviewBox"),bd=$("ovPreviewBadge");if(!bx||!bd)return;
  const px=Math.max(4,Math.min(bx.clientWidth-80,Math.round((bx.clientWidth/2)+(x/300)*(bx.clientWidth/2-40))));
  const py=Math.max(4,Math.min(bx.clientHeight-22,Math.round((bx.clientHeight/2)+(y/300)*(bx.clientHeight/2-12))));
  bd.style.left=px+"px";bd.style.top=py+"px";
}
function setOvPreset(x,y){$("cfgOvX").value=x;$("cfgOvY").value=y;$("ovXVal").textContent=x;$("ovYVal").textContent=y;ovPreviewUpdate();}
$("cfgOvX").addEventListener("input",ovPreviewUpdate);
$("cfgOvY").addEventListener("input",ovPreviewUpdate);

$("feedFetchBtn").onclick=async()=>{
  const url=$("feedUrlInput").value.trim();if(!url)return toast("Enter a http:// feed.json URL");
  const fl=$("feedList");fl.innerHTML='<div class="sub">Loading feed...</div>';
  const r=await fetch("/api/store/fetch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url})});
  const d=await r.json();fl.innerHTML="";
  const arr=Array.isArray(d)?d:(d.items||d.apps||d.packages||[]);
  if(!arr.length){fl.innerHTML='<div class="sub">'+(escHtml(d.message||"No items in feed"))+'</div>';return;}
  for(const it of arr){
    const el=document.createElement("div");el.className="item";
    const nm=it.title||it.name||"Homebrew",u=it.url||it.pkg||"";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(nm)}</div><div class="meta">${escHtml(it.desc||it.version||u)}</div></div>`;
    const ib=document.createElement("button");ib.className="btn";ib.style.cssText="padding:5px 9px;font-size:11px";ib.textContent="Install";
    ib.onclick=async()=>{
      if(!u)return;
      toast("Fetching "+nm+"...");
      const rr=await fetch("/api/install-url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:u,install:true})});
      const dd=await rr.json();toast(dd.message||(dd.ok?"Queued!":"Failed"));
    };
    el.appendChild(ib);fl.appendChild(el);
  }
};

function cmdRender(){
  const q=($("cmdInput").value||"").toLowerCase(),cl=$("cmdList");cl.innerHTML="";
  const cmds=[
    {n:"📦 Go to Remote PKG",fn:()=>document.querySelector('.tab[data-tab="pkg"]').click()},
    {n:"📂 Go to File Manager",fn:()=>document.querySelector('.tab[data-tab="fm"]').click()},
    {n:"🕹️ Go to Installed Games",fn:()=>document.querySelector('.tab[data-tab="games"]').click()},
    {n:"📸 Go to Media Gallery",fn:()=>document.querySelector('.tab[data-tab="media"]').click()},
    {n:"🔌 Go to Tools & Speedtest",fn:()=>document.querySelector('.tab[data-tab="tools"]').click()},
    {n:"⚡ Run LAN Speedtest",fn:()=>{document.querySelector('.tab[data-tab="tools"]').click();$("spdBtn").click();}},
    {n:"🐘 Find Files >100MB",fn:()=>{document.querySelector('.tab[data-tab="fm"]').click();$("fmBigFilesBtn").click();}},
    {n:"❄️ Fan Preset: Cool (62°C)",fn:()=>setFanPreset(62)},
    {n:"📦 Export Diagnostics .zip",fn:()=>location.href="/api/system/diag_zip"},
    {n:"📱 Show Mobile QR Code",fn:()=>$("qrBtn").click()}
  ];
  for(const c of cmds.filter(x=>!q||x.n.toLowerCase().includes(q))){
    const el=document.createElement("div");el.className="item";el.style.cursor="pointer";
    el.innerHTML=`<div class="name">${escHtml(c.n)}</div>`;
    el.onclick=()=>{$("cmdModal").classList.add("hidden");c.fn();};
    cl.appendChild(el);
  }
}
function cmdOpen(){$("cmdInput").value="";cmdRender();$("cmdModal").classList.remove("hidden");$("cmdInput").focus();}
$("cmdBtn").onclick=cmdOpen;$("cmdInput").oninput=cmdRender;
document.addEventListener("keydown",e=>{
  if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==="k"){e.preventDefault();cmdOpen();}
  else if(e.key==="Escape"&&!$("cmdModal").classList.contains("hidden")){$("cmdModal").classList.add("hidden");}
});
document.querySelectorAll(".tab").forEach(tb=>tb.addEventListener("click",()=>{
  const t=tb.dataset.tab;
  document.querySelectorAll("#mobBar button").forEach(x=>x.classList.toggle("active",x.dataset.mt===t));
}));
document.querySelectorAll("#mobBar button").forEach(b=>b.onclick=()=>{
  const t=b.dataset.mt;
  document.querySelectorAll("#mobBar button").forEach(x=>x.classList.toggle("active",x===b));
  const btn=document.querySelector(`.tab[data-tab="${t}"]`);if(btn)btn.click();
});

const origCheatsLoad=cheatsLoad;
cheatsLoad=async function(){
  await origCheatsLoad();
  try{
    const r=await fetch("/api/cheats/list");const d=await r.json();
    const fl=$("cheatFilesList");fl.innerHTML="";
    const arr=d.files||[];
    if(!arr.length){fl.innerHTML='<div class="sub">No files in /data/MaxHEN/cheats</div>';return;}
    for(const f of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(f.name)}</div><div class="meta">${fmtBytes(f.size)}</div></div>`;
      const act=document.createElement("div");act.className="row";
      if(f.name.toLowerCase().endsWith(".json")){
        const ab=document.createElement("button");ab.className="btn sec";ab.style.cssText="padding:4px 8px;font-size:11px";ab.textContent="🧬 Adopt";
        ab.onclick=async()=>{const r=await fetch("/api/cheats/auto_adopt",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:f.path})});const d=await r.json();toast(d.ok?("Adopted "+d.relocated+"/"+d.total+" mods"):(d.message||"Adopt failed"));cheatsLoad();};
        act.appendChild(ab);
      }
      const hb=document.createElement("button");hb.className="btn sec";hb.style.cssText="padding:4px 8px;font-size:11px";hb.textContent="🔍";hb.onclick=()=>openHex(f.path,f.name);
      const db=document.createElement("button");db.className="btn danger";db.style.cssText="padding:4px 8px;font-size:11px";db.textContent="🗑️";
      db.onclick=async()=>{if(!confirm("Delete "+f.name+"?"))return;await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:f.path})});cheatsLoad();};
      act.append(hb,db);el.append(act);fl.appendChild(el);
    }
  }catch{}
};
$("cheatRefreshBtn").onclick=cheatsLoad;
$("cheatFileUpBtn").onclick=()=>$("cheatFileUpIn").click();
$("cheatFileUpIn").onchange=async e=>{
  const files=e.target.files;if(!files||!files.length)return;
  for(const f of files){
    await fetch("/api/fs/upload?dir="+encodeURIComponent("/data/MaxHEN/cheats")+"&name="+encodeURIComponent(f.name),{method:"POST",body:f});
    if(f.name.toLowerCase().endsWith(".zip")){
      await fetch("/api/cheats/import_file",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:"/data/MaxHEN/cheats/"+f.name})});
    }
  }
  $("cheatFileUpIn").value="";toast("Uploaded "+files.length+" cheat file(s)");cheatsLoad();
};

applyPrefs();refresh().then(ovPreviewUpdate);

/* ---- Live Klog Streamer ---- */
let klogTimer=null,klogSeq=0;
async function pollKlog(){
  try{
    const r=await fetch("/api/klog/tail?since="+klogSeq);const d=await r.json();
    if(d.seq!==undefined)klogSeq=d.seq;
    if(d.text){
      const sev=$("klogSevSel").value;let add=d.text;
      if(sev!=="all"){
        const lines=add.split("\n").filter(l=>{
          if(sev==="err")return /panic|err|fail|fatal|sigsegv|fault/i.test(l);
          if(sev==="kstuff")return /kstuff/i.test(l);
          if(sev==="shell")return /shell|maxhen/i.test(l);
          return true;
        });
        add=lines.length?(lines.join("\n")+"\n"):"";
      }
      if(add){const v=$("klogView");v.value+=add;if(v.value.length>120000)v.value=v.value.slice(-100000);v.scrollTop=v.scrollHeight;}
    }
  }catch{}
}
$("klogToggleBtn").onclick=()=>{
  if(klogTimer){clearInterval(klogTimer);klogTimer=null;$("klogToggleBtn").textContent="Start Stream";return;}
  pollKlog();klogTimer=setInterval(pollKlog,800);$("klogToggleBtn").textContent="Stop Stream";
};
$("klogClearBtn").onclick=()=>{$("klogView").value="";};
$("klogTcpEn").onchange=async()=>{
  const en=$("klogTcpEn").checked;
  const r=await fetch("/api/klog/tcp",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({enabled:en})});
  const d=await r.json();toast(d.ok?(en?"TCP :3232 klog enabled":"TCP :3232 klog disabled"):"Failed");
};

/* ---- Save Restore & Cross-Profile Copy ---- */
async function savLoad(){
  try{
    const [pr,br]=await Promise.all([fetch("/api/saves/profiles"),fetch("/api/saves/backups")]);
    const pd=await pr.json(),bd=await br.json();
    const profs=pd.profiles||[];
    for(const id of ["savSrcUid","savDstUid"]){
      const sel=$(id);const prev=sel.value;sel.innerHTML="";
      for(const u of profs){const o=document.createElement("option");o.value=u;o.textContent=u;sel.append(o);}
      if(prev)sel.value=prev;
    }
    if(profs.length>1&&$("savSrcUid").value===$("savDstUid").value)$("savDstUid").selectedIndex=1;
    const bl=$("savBackupList");bl.innerHTML="";
    for(const b of (bd.backups||[])){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(b.tid)} (${escHtml(b.uid)})</div><div class="meta">${escHtml(b.source)} • ${escHtml(b.path)}</div></div>`;
      const rb=document.createElement("button");rb.className="btn";rb.style.cssText="padding:4px 9px;font-size:11px";rb.textContent="Restore";
      rb.onclick=async()=>{
        if(!confirm("Restore "+b.tid+" to user "+b.uid+"?"))return;
        const r=await fetch("/api/saves/restore",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(b)});
        const d=await r.json();toast(d.ok?"Restore started":"Restore failed: "+(d.message||""));
      };
      el.append(rb);bl.append(el);
    }
    if(!(bd.backups||[]).length)bl.innerHTML='<div class="sub">No save backups found</div>';
  }catch{}
}
$("savRefreshBtn").onclick=savLoad;
$("savCopyProfBtn").onclick=async()=>{
  const tid=$("savTid").value.trim().toUpperCase(),src_uid=$("savSrcUid").value,dst_uid=$("savDstUid").value;
  const r=await fetch("/api/saves/copy_profile",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({src_uid,dst_uid,tid})});
  const d=await r.json();toast(d.ok?"Profile save copy started":(d.message||"Copy failed"));
};
savLoad();

/* ---- Remote LAN Share Browser ---- */
async function remBrowse(u){
  $("remUrl").value=u;
  const rl=$("remList");rl.innerHTML='<div class="sub">Loading...</div>';
  try{
    const r=await fetch("/api/remote/list",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:u})});
    const d=await r.json();rl.innerHTML="";
    if(!d.ok){rl.innerHTML='<div class="sub">'+escHtml(d.message||"Failed")+'</div>';return;}
    for(const e of (d.entries||[])){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${e.is_dir?"📁 ":"📄 "}${escHtml(e.name)}</div></div>`;
      if(e.is_dir){
        el.style.cursor="pointer";el.onclick=()=>remBrowse(e.url);
      }else if(e.name.toLowerCase().endsWith(".pkg")){
        const b=document.createElement("button");b.className="btn";b.style.cssText="padding:4px 9px;font-size:11px";b.textContent="Install PKG";
        b.onclick=async()=>{
          const ir=await fetch("/api/install-url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:e.url})});
          const id=await ir.json();toast(id.ok?"PKG download & install started":(id.message||"Failed"));
        };
        el.append(b);
      }
      rl.append(el);
    }
  }catch{rl.innerHTML='<div class="sub">Connection failed</div>';}
}
$("remBrowseBtn").onclick=()=>remBrowse($("remUrl").value.trim());

/* ---- Live Memory Scanner ---- */
function renderMemHits(d){
  $("memStatus").textContent=d.ok?`Matches: ${d.total} (showing ${(d.hits||[]).length})`:"Error";
  const hl=$("memHitsList");hl.innerHTML="";
  const vt=$("memType").value;
  for(const h of (d.hits||[])){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(h.addr)} <span class="sub">(+${escHtml(h.offset)})</span></div><div class="meta">Value: ${escHtml(h.value)}</div></div>`;
    const wb=document.createElement("button");wb.className="btn sec";wb.style.cssText="padding:4px 8px;font-size:11px";wb.textContent="Write";
    wb.onclick=async()=>{
      const nv=prompt("New value for "+h.addr,h.value);if(nv===null)return;
      const wr=await fetch("/api/mem/write",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({addr:h.addr,type:vt,value:nv})});
      const wd=await wr.json();toast(wd.ok?"Written":"Write failed");
    };
    const fb=document.createElement("button");fb.className="btn sec";fb.style.cssText="padding:4px 8px;font-size:11px";fb.textContent="Freeze";
    fb.onclick=async()=>{
      const nv=prompt("Freeze value for "+h.addr,h.value);if(nv===null)return;
      await fetch("/api/mem/freeze",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({addr:h.addr,type:vt,value:nv,enable:true})});
      toast("Frozen "+h.addr+" = "+nv);
    };
    const eb=document.createElement("button");eb.className="btn";eb.style.cssText="padding:4px 8px;font-size:11px";eb.textContent="Save Cheat";
    eb.onclick=async()=>{
      const cn=prompt("Cheat name","Custom Cheat");if(!cn)return;
      const nv=prompt("Cheat value",h.value);if(nv===null)return;
      const er=await fetch("/api/mem/export",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({addr:h.addr,type:vt,value:nv,name:cn})});
      const ed=await er.json();toast(ed.ok?"Saved: "+ed.path:(ed.message||"Export failed"));
      if(ed.ok)cheatsLoad();
    };
    el.append(wb,fb,eb);hl.append(el);
  }
}
$("memScanBtn").onclick=async()=>{
  $("memStatus").textContent="Scanning...";
  const r=await fetch("/api/mem/scan",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({type:$("memType").value,value:$("memVal").value.trim()})});
  const d=await r.json();if(!d.ok){$("memStatus").textContent=d.message||"Scan failed";return;}
  renderMemHits(d);
};
window.memNext=async(cmp)=>{
  $("memStatus").textContent="Filtering...";
  const r=await fetch("/api/mem/next",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({cmp,value:$("memVal").value.trim()})});
  const d=await r.json();if(!d.ok){$("memStatus").textContent=d.message||"Filter failed";return;}
  renderMemHits(d);
};
)HTML";

const char kIndexHtmlScript4[] = R"HTML(
/* ---- Self-Updater ---- */
$("updCheckBtn").onclick=async()=>{
  $("updStatus").textContent="Checking GitHub...";
  try{
    const r=await fetch("/api/system/check_update");const d=await r.json();
    if(!d.ok){$("updStatus").textContent=d.message||"Check failed";return;}
    $("updStatus").innerHTML=`Current: <b>${escHtml(d.current)}</b> • Latest: <b>${escHtml(d.latest)}</b> `;
    if(d.download_url&&d.latest&&d.latest!==d.current){
      const b=document.createElement("button");b.className="btn";b.style.cssText="padding:4px 9px;font-size:11px;margin-left:6px";b.textContent="Download Update";
      b.onclick=async()=>{
        b.disabled=true;b.textContent="Downloading...";
        const dr=await fetch("/api/system/download_update",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:d.download_url})});
        const dd=await dr.json();toast(dd.ok?"Updated & synced to Payload Manager!":(dd.message||"Download failed"));
        b.textContent=dd.ok?"Synced!":"Retry";b.disabled=false;
        if(dd.ok&&!$("updApplyBtn")){
          const ab=document.createElement("button");ab.id="updApplyBtn";ab.className="btn sec";ab.style.cssText="padding:4px 9px;font-size:11px;margin-left:6px";ab.textContent="Apply & Relaunch Now";
          ab.onclick=async()=>{
            ab.disabled=true;ab.textContent="Relaunching...";
            const ar=await fetch("/api/system/apply_update",{method:"POST"});
            const ad=await ar.json();toast(ad.ok?"MaxHEN relaunching! Refresh in ~10s":(ad.message||"Relaunch failed"));
            ab.textContent=ad.ok?"Relaunching...":"Retry Relaunch";ab.disabled=false;
          };
          $("updStatus").append(ab);
        }
      };
      $("updStatus").append(b);
    }
  }catch{$("updStatus").textContent="Update check failed";}
};

/* ---- AOB Scanner, Download Queue, Crash Blackbox, Storage & Peer Sync ---- */
$("memAobBtn").onclick=async()=>{
  const pat=$("memAobPat").value.trim();if(!pat)return toast("Enter AOB pattern");
  $("memStatus").textContent="Scanning AOB...";
  const r=await fetch("/api/mem/aob",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({pattern:pat,exec_only:true})});
  const d=await r.json();if(!d.ok){$("memStatus").textContent=d.message||"Failed";return toast(d.message||"AOB scan failed");}
  $("memStatus").textContent=`AOB: ${d.total} match(es)`;
  const hl=$("memHitsList");hl.innerHTML="";
  for(const h of (d.hits||[])){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(h.addr)} <span class="sub">(${escHtml(h.offset)})</span></div><div class="meta">${escHtml(h.value)}</div></div>`;
    hl.appendChild(el);
  }
};

async function dlqRefresh(){
  try{
    const r=await fetch("/api/dlqueue/list");const d=await r.json();
    const dl=$("dlqList");dl.innerHTML="";
    const arr=d.items||[];if(!arr.length){dl.innerHTML='<div class="sub">Queue empty</div>';return;}
    for(const it of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(it.name)}</div><div class="meta">${escHtml(it.status)} • ${fmtBytes(it.bytes||0)}${it.error?(" • "+escHtml(it.error)):""}</div></div>`;
      const rb=document.createElement("button");rb.className="btn danger";rb.style.cssText="padding:3px 7px;font-size:11px";rb.textContent="✕";
      rb.onclick=async()=>{await fetch("/api/dlqueue/remove",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({id:String(it.id)})});dlqRefresh();};
      el.appendChild(rb);dl.appendChild(el);
    }
  }catch{}
}
$("dlqAddBtn").onclick=async()=>{
  const urls=$("dlqUrls").value.trim();if(!urls)return toast("Paste HTTP URL(s)");
  const r=await fetch("/api/dlqueue/add",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({urls,auto_install:$("dlqAutoInstall").checked})});
  const d=await r.json();toast(d.ok?("Queued "+d.added+" URL(s)"):(d.message||"Failed"));
  if(d.ok){$("dlqUrls").value="";dlqRefresh();}
};
$("dlqClearBtn").onclick=async()=>{await fetch("/api/dlqueue/clear",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});dlqRefresh();};
setInterval(()=>{if(!$("tab-pkg").classList.contains("hidden"))dlqRefresh();},2500);
dlqRefresh();

async function crashesLoad(){
  try{
    const r=await fetch("/api/klog/crashes");const d=await r.json();
    const cl=$("crashList");cl.innerHTML="";
    const arr=d.crashes||[];if(!arr.length){cl.innerHTML='<div class="sub">No crash blackbox logs captured</div>';return;}
    for(const c of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(c.name)}</div><div class="meta">${fmtBytes(c.size)}</div></div>`;
      const db=document.createElement("button");db.className="btn sec";db.style.cssText="padding:3px 7px;font-size:11px";db.textContent="⬇️";
      db.onclick=()=>{location.href="/api/fs/download?path="+encodeURIComponent(c.path);};
      el.appendChild(db);cl.appendChild(el);
    }
  }catch{}
}
$("crashSnapBtn").onclick=async()=>{const r=await fetch("/api/klog/snapshot",{method:"POST"});const d=await r.json();toast(d.ok?"Crash snapshot saved":(d.message||"Failed"));crashesLoad();};
$("crashRefBtn").onclick=crashesLoad;crashesLoad();

async function remoteAudio(action){await fetch("/api/audio/control",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({action})});toast("Sent "+action);}
async function remoteKillGame(){if(!confirm("Kill running game?"))return;await fetch("/api/tools/kill_game",{method:"POST"});toast("Kill game sent");}
async function remoteRestartShell(){if(!confirm("Restart ShellUI?"))return;await fetch("/api/tools/restart_shellui",{method:"POST"});toast("Restarting ShellUI...");}

async function storageAnalyze(){
  const r=await fetch("/api/storage/analyze");const d=await r.json();if(!d.ok)return toast("Analyze failed");
  const sl=$("storList");sl.innerHTML="";
  for(const m of (d.mounts||[])){
    const el=document.createElement("div");el.className="item";el.style.padding="5px 10px";
    el.innerHTML=`<div class="name">${escHtml(m.path)}</div><div class="meta">${m.free_mb} MB free / ${m.total_mb} MB</div>`;
    sl.appendChild(el);
  }
  for(const o of (d.orphans||[])){
    const el=document.createElement("div");el.className="item";el.style.padding="5px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(o.path)}</div><div class="meta">${o.size_mb} MB</div></div>`;
    const db=document.createElement("button");db.className="btn danger";db.style.cssText="padding:3px 7px;font-size:11px";db.textContent="🗑️";
    db.onclick=async()=>{if(!confirm("Delete "+o.path+"?"))return;await fetch("/api/fs/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:o.path})});storageAnalyze();};
    el.appendChild(db);sl.appendChild(el);
  }
}
$("storScanBtn").onclick=storageAnalyze;
$("storCleanBtn").onclick=async()=>{const r=await fetch("/api/storage/clean_orphans",{method:"POST"});const d=await r.json();toast(d.ok?(`Removed ${d.removed} file(s), freed ${d.freed_mb} MB`):"Clean failed");storageAnalyze();};
$("storBenchBtn").onclick=async()=>{$("storBenchRes").textContent="Benchmarking 16 MB sequential write/read...";const r=await fetch("/api/storage/bench",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});const d=await r.json();$("storBenchRes").textContent=d.ok?(`Write: ${d.write_mbps} MB/s • Read: ${d.read_mbps} MB/s`):(d.message||"Benchmark failed");};

async function syncPeer(action){
  const ip=$("peerIpInput").value.trim();if(!ip)return toast("Enter peer IP");
  $("peerStatus").textContent="Contacting "+ip+"...";
  const r=await fetch("/api/sync/peer",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({ip,action})});
  const d=await r.json();
  if(!d.ok){$("peerStatus").textContent=d.message||"Sync failed";return toast(d.message||"Sync failed");}
  if(action==="ping")$("peerStatus").textContent=`Peer OK • ${d.platform||"Console"} FW ${d.fw||"?"} • MaxHEN ${d.version||"?"}`;
  else if(action==="cheats")$("peerStatus").textContent=`Synced ${d.synced||0} new cheat file(s) from ${ip}`;
  else $("peerStatus").textContent=d.message||"Synced!";
  toast($("peerStatus").textContent);
}
async function vaultLoad(){
  try{
    const r=await fetch("/api/saves/vault");const d=await r.json();
    const vl=$("saveVaultList");vl.innerHTML="";
    const arr=d.entries||[];if(!arr.length){vl.innerHTML='<div class="sub">Save Vault empty (auto-fills when games exit or you click Sync Vault Now)</div>';return;}
    for(const e of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="5px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(e.tid)} <span class="sub">(${escHtml(e.uid)})</span></div><div class="meta">${fmtBytes(e.bytes)} • ${e.live?"Live + Vault":"Vault Protected (Reinstall Ready)"}</div></div>`;
      const rb=document.createElement("button");rb.className="btn sec";rb.style.cssText="padding:3px 7px;font-size:11px";rb.textContent="♻️ Apply";
      rb.onclick=async()=>{const rr=await fetch("/api/saves/vault_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:e.tid})});const dd=await rr.json();toast(dd.ok?("Vault applied for "+e.tid):"Failed");vaultLoad();};
      el.appendChild(rb);vl.appendChild(el);
    }
  }catch{}
}
$("vaultSyncBtn").onclick=async()=>{const r=await fetch("/api/saves/vault_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});const d=await r.json();toast(d.ok?(`Vault synced ${d.synced||0} game(s)`):"Sync failed");vaultLoad();};
setTimeout(vaultLoad,1000);

/* ---- Dedicated Save Data Manager & PS4 -> PS5 Importer ---- */
let savLiveCache=[],savProfiles=[];
async function savesPageLoad(){
  try{
    const pr=await fetch("/api/saves/profiles");const pd=await pr.json();
    savProfiles=pd.profiles||[];
    const us=$("savUidSel"),ts=$("savTargetUid");
    const prevU=us.value,prevT=ts.value;
    us.innerHTML='<option value="">All Users</option>';ts.innerHTML="";
    for(const u of savProfiles){
      const o1=document.createElement("option");o1.value=u;o1.textContent=u;us.appendChild(o1);
      const o2=document.createElement("option");o2.value=u;o2.textContent=u;ts.appendChild(o2);
    }
    if(prevU)us.value=prevU;
    if(prevT)ts.value=prevT;
  }catch{}
  try{
    const lr=await fetch("/api/saves/live");const ld=await lr.json();
    savLiveCache=ld.saves||[];savRenderLive();
  }catch{}
  try{
    const vr=await fetch("/api/saves/vault");const vd=await vr.json();
    const vl=$("savPageVaultList");vl.innerHTML="";
    const arr=vd.entries||[];if(!arr.length){vl.innerHTML='<div class="sub">No saves in Vault yet</div>';return;}
    for(const e of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(e.tid)} <span class="sub">(${escHtml(e.uid)})</span></div><div class="meta">${fmtBytes(e.bytes)} • ${e.live?"Live + Vault":"Vault Protected (Reinstall Ready)"}</div></div>`;
      const rb=document.createElement("button");rb.className="btn sec";rb.style.cssText="padding:4px 8px;font-size:11px";rb.textContent="♻️ Restore";
      rb.onclick=async()=>{const r=await fetch("/api/saves/vault_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({tid:e.tid})});const d=await r.json();toast(d.ok?("Restored "+e.tid):"Failed");savesPageLoad();};
      el.appendChild(rb);vl.appendChild(el);
    }
  }catch{}
  gdLoadStatus();
}
let gdPollTimer=null;
async function gdLoadStatus(){
  try{
    const r=await fetch("/api/gdrive/status");const d=await r.json();
    if(d.client_id&&!$("gdClientId").value)$("gdClientId").value=d.client_id;
    const pill=$("gdStatePill");
    if(d.connected){
      pill.textContent="Connected";pill.style.color="var(--good)";
      $("gdConnectBtn").classList.add("hidden");
      $("gdDisconnectBtn").classList.remove("hidden");
      $("gdBackupAllBtn").classList.remove("hidden");
      $("gdLoadFilesBtn").classList.remove("hidden");
      $("gdAutoSyncLbl").classList.remove("hidden");
      $("gdCloudHeader").classList.remove("hidden");
      $("gdAutoSyncChk").checked=!!d.auto_sync;
      $("gdAuthBox").classList.add("hidden");
      if(gdPollTimer){clearInterval(gdPollTimer);gdPollTimer=null;}
      gdLoadFiles();
    }else if(d.polling){
      pill.textContent="Waiting for Google Approval...";pill.style.color="var(--warn)";
      $("gdAuthBox").classList.remove("hidden");
      $("gdAuthUrl").href=d.verification_url||"https://www.google.com/device";
      $("gdAuthUrl").textContent=d.verification_url||"https://www.google.com/device";
      $("gdAuthCode").textContent=d.user_code||"----";
      if(!gdPollTimer)gdPollTimer=setInterval(gdLoadStatus,3000);
    }else{
      pill.textContent=d.configured?"Configured (Disconnected)":"Not Configured";
      pill.style.color=d.error?"var(--bad)":"";
      $("gdConnectBtn").classList.remove("hidden");
      $("gdDisconnectBtn").classList.add("hidden");
      $("gdBackupAllBtn").classList.add("hidden");
      $("gdLoadFilesBtn").classList.add("hidden");
      $("gdAutoSyncLbl").classList.add("hidden");
      $("gdCloudHeader").classList.add("hidden");
      $("gdAuthBox").classList.add("hidden");
      if(gdPollTimer){clearInterval(gdPollTimer);gdPollTimer=null;}
      $("gdFilesList").innerHTML=d.error?(`<div class="sub">${escHtml(d.error)}</div>`):'<div class="sub">Connect your Google Drive to view and restore cloud save backups.</div>';
    }
  }catch(e){}
}
async function gdLoadFiles(){
  const fl=$("gdFilesList");fl.innerHTML='<div class="sub">Loading Drive backups...</div>';
  try{
    const r=await fetch("/api/gdrive/files");const d=await r.json();
    if(!d.ok){fl.innerHTML=`<div class="sub">${escHtml(d.message||"Failed to list Drive backups")}</div>`;return;}
    const arr=d.files||[];
    if(!arr.length){fl.innerHTML='<div class="sub">No backups in MaxHEN_Saves yet. Click "Backup All Saves → Drive" or ☁️↑ on any save.</div>';return;}
    fl.innerHTML="";
    for(const f of arr){
      const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
      const sz=f.size?(Number(f.size)/1024).toFixed(1)+" KB":"";
      const dt=(f.modifiedTime||"").replace("T"," ").slice(0,19);
      el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(f.name)}</div><div class="meta">${escHtml(sz)} • ${escHtml(dt)}</div></div>`;
      const rb=document.createElement("button");rb.className="btn";rb.style.cssText="padding:4px 9px;font-size:11px";rb.textContent="📥 Restore";
      rb.onclick=async()=>{
        const m=f.name.toUpperCase().match(/(CUSA|PPSA)[0-9]{5}/);
        const tid=prompt("Restore to Title ID:",m?m[0]:"");
        if(!tid)return;
        const uid=$("savTargetUid").value||(savProfiles[0]||"10000000");
        if(!confirm("Restore "+f.name+" to user "+uid+" / "+tid.trim().toUpperCase()+"? (A local pre-restore backup will be kept)"))return;
        const rr=await fetch("/api/gdrive/restore",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({file_id:f.id,uid,tid:tid.trim().toUpperCase()})});
        const dd=await rr.json();toast(dd.message||(dd.ok?"Restored":"Restore failed"));if(dd.ok)savesPageLoad();
      };
      el.appendChild(rb);fl.appendChild(el);
    }
  }catch(e){fl.innerHTML='<div class="sub">Error loading Drive backups</div>';}
}
$("gdRefreshBtn").onclick=gdLoadStatus;
$("gdLoadFilesBtn").onclick=gdLoadFiles;
$("gdAutoSyncChk").onchange=async()=>{
  const enabled=$("gdAutoSyncChk").checked;
  const r=await fetch("/api/gdrive/auto_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({enabled,interval_min:10})});
  const d=await r.json();toast(d.message||(enabled?"Auto-sync ON":"Auto-sync OFF"));
};
$("gdSaveCfgBtn").onclick=async()=>{
  const client_id=$("gdClientId").value.trim();
  const client_secret=$("gdClientSecret").value.trim();
  const r=await fetch("/api/gdrive/config",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({client_id,client_secret})});
  const d=await r.json();toast(d.message||(d.ok?"Saved":"Failed"));gdLoadStatus();
};
$("gdConnectBtn").onclick=async()=>{
  const cid=$("gdClientId").value.trim();
  const csec=$("gdClientSecret").value.trim();
  if(cid&&csec){
    await fetch("/api/gdrive/config",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({client_id:cid,client_secret:csec})});
  }
  const r=await fetch("/api/gdrive/auth",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});
  const d=await r.json();
  if(!d.ok){
    toast(d.message||"Enter your Google OAuth Client ID & Secret below");
    const det=$("gdSetupDetails");if(det)det.open=true;
  }else if(d.user_code){
    const base=d.verification_url||"https://www.google.com/device";
    const popUrl=base+(base.includes("?")?"&":"?")+"user_code="+encodeURIComponent(d.user_code);
    window.open(popUrl,"MaxHEN_Google_SignIn","width=520,height=680");
  }
  gdLoadStatus();
};
$("gdDisconnectBtn").onclick=async()=>{
  if(!confirm("Disconnect Google Drive and delete local OAuth tokens?"))return;
  const r=await fetch("/api/gdrive/disconnect",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});
  const d=await r.json();toast(d.message||"Disconnected");gdLoadStatus();
};
$("gdBackupAllBtn").onclick=async()=>{
  if(!savLiveCache.length)return toast("No live saves found");
  toast("Backing up "+savLiveCache.length+" save(s) to Google Drive...");
  let okCount=0,lastErr="";
  for(const s of savLiveCache){
    const r=await fetch("/api/gdrive/backup",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid:s.uid,tid:s.tid})});
    const d=await r.json();if(d.ok)okCount++;else if(d.message)lastErr=d.message;
  }
  toast("Uploaded "+okCount+"/"+savLiveCache.length+" save(s) to Google Drive"+(lastErr?" ("+lastErr+")":""));
  gdLoadFiles();
};
function savRenderLive(){
  const sl=$("savLiveList");sl.innerHTML="";
  const q=($("savSearch").value||"").trim().toUpperCase();
  const uf=$("savUidSel").value;
  const arr=savLiveCache.filter(s=>(!uf||s.uid===uf)&&(!q||s.tid.includes(q)));
  if(!arr.length){sl.innerHTML='<div class="sub">No matching saves found</div>';return;}
  for(const s of arr){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(s.tid)} <span class="sub">[${escHtml(s.platform)}] • ${escHtml(s.uid)}</span></div><div class="meta">${s.in_vault?"☁️ Vaulted":"Not in Vault"}</div></div>`;
    const act=document.createElement("div");act.className="row";
    const vb=document.createElement("button");vb.className="btn sec";vb.style.cssText="padding:4px 7px;font-size:11px";vb.textContent="☁️";vb.title="Backup to Vault";
    vb.onclick=async()=>{await fetch("/api/saves/vault_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});toast("Synced to Vault");savesPageLoad();};
    const cp=document.createElement("button");cp.className="btn sec";cp.style.cssText="padding:4px 7px;font-size:11px";cp.textContent="👥";cp.title="Copy to another user";
    cp.onclick=async()=>{
      const dst=prompt("Copy "+s.tid+" to user UID ("+savProfiles.join(", ")+"):",savProfiles.find(x=>x!==s.uid)||s.uid);
      if(!dst)return;
      const r=await fetch("/api/saves/copy_profile",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({src_uid:s.uid,dst_uid:dst.trim(),tid:s.tid})});
      const d=await r.json();toast(d.ok?("Copied to "+dst):"Copy failed");savesPageLoad();
    };
    const db=document.createElement("button");db.className="btn danger";db.style.cssText="padding:4px 7px;font-size:11px";db.textContent="🗑️";db.title="Delete live save (keeps Vault backup)";
    db.onclick=async()=>{
      if(!confirm("Delete live save for "+s.tid+" ("+s.uid+")? Your Vault backup will be kept."))return;
      const r=await fetch("/api/saves/delete_live",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid:s.uid,tid:s.tid,keep_vault:true})});
      const d=await r.json();toast(d.ok?"Deleted (Vault copy kept)":"Delete failed");savesPageLoad();
    };
    const kb=document.createElement("button");kb.className="btn sec";kb.style.cssText="padding:4px 7px;font-size:11px";kb.textContent="🔑";kb.title="Patch ACCOUNT_ID in param.sfo to active local user";
    kb.onclick=async()=>{
      const acct=prompt("Leave blank to use active console Account ID, or enter 16-hex Account ID:","");
      if(acct===null)return;
      const r=await fetch("/api/saves/resign_param",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid:s.uid,tid:s.tid,account_id:acct.trim()})});
      const d=await r.json();toast(d.ok?(`Patched ${d.patched} param.sfo`):(d.message||"Patch failed"));
    };
    const gdb=document.createElement("button");gdb.className="btn sec";gdb.style.cssText="padding:4px 7px;font-size:11px";gdb.textContent="☁️↑";gdb.title="Upload save to your Google Drive";
    gdb.onclick=async()=>{
      toast("Uploading "+s.tid+" to Google Drive...");
      const r=await fetch("/api/gdrive/backup",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid:s.uid,tid:s.tid})});
      const d=await r.json();toast(d.message||(d.ok?"Uploaded":"Upload failed"));if(d.ok)gdLoadFiles();
    };
    act.append(vb,gdb,cp,kb,db);el.appendChild(act);sl.appendChild(el);
  }
}
$("savUidSel").onchange=savRenderLive;
$("savSearch").oninput=savRenderLive;
$("savPageRefreshBtn").onclick=savesPageLoad;
$("savVaultAllBtn").onclick=async()=>{const r=await fetch("/api/saves/vault_sync",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});const d=await r.json();toast(d.ok?(`Backed up ${d.synced||0} save(s)`):"Failed");savesPageLoad();};
$("savScanUsbBtn").onclick=async()=>{
  const r=await fetch("/api/saves/scan_usb_ps4");const d=await r.json();
  const ul=$("savUsbList");ul.innerHTML="";
  const arr=d.items||[];if(!arr.length){ul.innerHTML='<div class="sub">No PS4/PS5 saves found on /mnt/usb0 or /mnt/usb1</div>';return;}
  for(const it of arr){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">${escHtml(it.tid)} <span class="sub">[${escHtml(it.platform)}]</span></div><div class="meta">${escHtml(it.label)}</div></div>`;
    const ib=document.createElement("button");ib.className="btn";ib.style.cssText="padding:4px 9px;font-size:11px";ib.textContent="📥 Restore to PS5";
    ib.onclick=async()=>{
      const uid=$("savTargetUid").value;if(!uid)return toast("Select target user UID");
      const rr=await fetch("/api/saves/import_ps4",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid,tid:it.tid,path:it.path,meta_path:it.meta_path||""})});
      const dd=await rr.json();toast(dd.ok?(`Restored ${it.tid} to ${uid}`):(dd.message||"Restore failed"));savesPageLoad();
    };
    el.appendChild(ib);ul.appendChild(el);
  }
};
$("savZipUpBtn").onclick=()=>$("savZipUpIn").click();
$("savZipUpIn").onchange=async e=>{
  const f=e.target.files[0];if(!f)return;
  const uid=$("savTargetUid").value;
  let tid=$("savImportTid").value.trim().toUpperCase();
  if(!tid){const m=f.name.toUpperCase().match(/(CUSA|PPSA)[0-9]{5}/);if(m)tid=m[0];}
  if(!uid||!/^(CUSA|PPSA)[0-9]{5}$/.test(tid)){$("savZipUpIn").value="";return toast("Select user UID and valid Title ID (e.g. CUSA00001)");}
  const tmpDir="/data/MaxHEN/tmp/ps4_import_"+tid;
  await fetch("/api/fs/mkdir",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:"/data/MaxHEN/tmp"})});
  await fetch("/api/fs/upload?dir="+encodeURIComponent("/data/MaxHEN/tmp")+"&name="+encodeURIComponent(f.name),{method:"POST",body:f});
  await fetch("/api/fs/unzip",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({path:"/data/MaxHEN/tmp/"+f.name,dest:tmpDir})});
  setTimeout(async()=>{
    const rr=await fetch("/api/saves/import_ps4",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({uid,tid,path:tmpDir})});
    const dd=await rr.json();toast(dd.ok?(`Imported ${tid} to ${uid}`):(dd.message||"Import failed"));savesPageLoad();
  },1200);
  $("savZipUpIn").value="";
};

/* ---- PWA Shortcut Installer & Brave-Style Tabbed Ad-Block Browser ---- */
let deferredInstallPrompt=null;
window.addEventListener("beforeinstallprompt",e=>{e.preventDefault();deferredInstallPrompt=e;});
$("installShortcutBtn").onclick=async()=>{
  if(deferredInstallPrompt){deferredInstallPrompt.prompt();await deferredInstallPrompt.userChoice;deferredInstallPrompt=null;return;}
  toast("Tip: Browser Menu -> Add to Home Screen / Install MaxHEN Studio (or scan QR in Toolbox)");
};
$("brPs5OpenBtn").onclick=async()=>{
  const r=await fetch("/api/system/open_browser",{method:"POST"});const d=await r.json();
  toast(d.launched?"Launched PS5/PS4 Browser!":(d.message||"Sent shortcut notification"));
};

let brTabs=[{id:1,title:"Home",url:"about:home",history:["about:home"],idx:0,html:""}],brActive=1,brNextId=2,brShields=true,brBlockedTotal=0;
let brBookmarks=JSON.parse(localStorage.getItem("mh_bookmarks")||'[{"name":"MaxHEN Studio","url":"http://127.0.0.1:9080/"},{"name":"Local Share :8000","url":"http://192.168.1.2:8000/"}]');
function brSaveBm(){localStorage.setItem("mh_bookmarks",JSON.stringify(brBookmarks));}
function brCurTab(){return brTabs.find(t=>t.id===brActive)||brTabs[0];}
function brRender(){
  const tb=$("brTabs");tb.innerHTML="";
  for(const t of brTabs){
    const b=document.createElement("button");b.className="btn "+(t.id===brActive?"":"sec");
    b.style.cssText="padding:4px 9px;font-size:11px;white-space:nowrap";
    b.textContent=(t.title||"Tab").slice(0,18)+(brTabs.length>1?" ✕":"");
    b.onclick=e=>{
      if(brTabs.length>1&&e.offsetX>b.offsetWidth-18){brTabs=brTabs.filter(x=>x.id!==t.id);if(brActive===t.id)brActive=brTabs[0].id;brRender();return;}
      brActive=t.id;brRender();
    };
    tb.appendChild(b);
  }
  const sd=$("brSpeedDial");sd.innerHTML="";
  brBookmarks.forEach((bm,idx)=>{
    const a=document.createElement("button");a.className="btn sec";a.style.cssText="padding:4px 9px;font-size:11px";
    a.textContent="🔖 "+bm.name;a.onclick=()=>brNavigate(bm.url);
    a.oncontextmenu=e=>{e.preventDefault();if(confirm("Remove bookmark "+bm.name+"?")){brBookmarks.splice(idx,1);brSaveBm();brRender();}};
    sd.appendChild(a);
  });
  const cur=brCurTab();
  $("brUrlInput").value=cur.url==="about:home"?"":cur.url;
  $("brShieldBtn").innerHTML=`🛡️ Shields ${brShields?"ON":"OFF"} (<span id="brAdsBlocked">${brBlockedTotal}</span>)`;
  if(cur.url==="about:home"){
    $("brFrame").srcdoc=`<body style="font-family:system-ui;background:#0b1120;color:#e2e8f0;padding:24px"><h2>🌐 MaxHEN Brave-Style Browser</h2><p style="color:#94a3b8">Built-in Ad, Tracker &amp; Popup Blocker active (${brBlockedTotal} blocked this session).</p><p style="color:#94a3b8">Enter any <b>http://</b> URL above or click a bookmark pill. Tip: click <b>📌 Shortcut</b> in the top bar to install MaxHEN Studio as a desktop/phone app.</p></body>`;
  }else if(cur.html){
    $("brFrame").srcdoc=cur.html;
  }
}
async function brNavigate(url,pushHist=true){
  if(!url||url==="about:home"){const t=brCurTab();t.url="about:home";t.title="Home";t.html="";brRender();return;}
  if(!/^https?:\/\//i.test(url))url="http://"+url;
  const t=brCurTab();t.url=url;t.title=url.replace(/^https?:\/\//,"").split("/")[0];
  if(pushHist){t.history=t.history.slice(0,t.idx+1);t.history.push(url);t.idx=t.history.length-1;}
  if(/\.(pkg|elf|bin|zip)$/i.test(url.split("?")[0])){
    if(confirm("Send "+url+" to MaxHEN Background Download Queue?")){
      await fetch("/api/dlqueue/add",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({urls:url,auto_install:true})});
      toast("Added to Download Queue!");return;
    }
  }
  if(url.startsWith("https://")){window.open(url,"_blank");toast("Opened HTTPS site in system browser");brRender();return;}
  $("brFrame").srcdoc='<body style="font-family:system-ui;background:#0b1120;color:#94a3b8;padding:24px">Loading '+escHtml(url)+'...</body>';
  const r=await fetch("/api/browser/fetch",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url,shields:brShields})});
  const d=await r.json();
  if(!d.ok){t.html='<body style="font-family:system-ui;background:#0b1120;color:#f87171;padding:24px"><h3>Failed to load</h3><p>'+escHtml(d.message||"Error")+'</p></body>';brRender();return;}
  brBlockedTotal+=(d.blocked_count||0);t.html=d.html||"";brRender();
}
$("brGoBtn").onclick=()=>brNavigate($("brUrlInput").value.trim());
$("brUrlInput").onkeydown=e=>{if(e.key==="Enter")brNavigate($("brUrlInput").value.trim());};
$("brHomeBtn").onclick=()=>brNavigate("about:home");
$("brReloadBtn").onclick=()=>brNavigate(brCurTab().url,false);
$("brBackBtn").onclick=()=>{const t=brCurTab();if(t.idx>0){t.idx--;brNavigate(t.history[t.idx],false);}};
$("brNewTabBtn").onclick=()=>{const id=brNextId++;brTabs.push({id,title:"Home",url:"about:home",history:["about:home"],idx:0,html:""});brActive=id;brRender();};
$("brShieldBtn").onclick=()=>{brShields=!brShields;toast("Brave Shields "+(brShields?"ON":"OFF"));brRender();};
$("brBmAddBtn").onclick=()=>{const u=$("brUrlInput").value.trim();if(!u)return toast("Enter URL first");const nm=prompt("Bookmark name:",u.replace(/^https?:\/\//,"").split("/")[0]);if(!nm)return;brBookmarks.push({name:nm,url:u});brSaveBm();brRender();};

/* ---- Console Bridge (PS4 <-> PS5 Network File Sharing) ---- */
let bridgePeerIp="";
$("bridgeIpIn").value=localStorage.getItem("mh_bridge_ip")||"";
async function bridgeConnect(){
  const ip=$("bridgeIpIn").value.trim();if(!ip)return toast("Enter peer PS4/PS5 IP");
  $("bridgeStat").textContent="Connecting to "+ip+"...";
  const r=await fetch("/api/bridge/list?ip="+encodeURIComponent(ip)+"&path=%2Fdata");
  const d=await r.json();
  if(!d.ok){$("bridgeStat").textContent=d.message||"Connection failed";return toast($("bridgeStat").textContent);}
  bridgePeerIp=ip;localStorage.setItem("mh_bridge_ip",ip);
  $("bridgeDiscBtn").classList.remove("hidden");
  $("bridgeStat").textContent="Connected to "+ip+" (Right pane = Peer Console)";
  if(!fmDual){fmDual=true;$("fmPane1").classList.remove("hidden");$("fmPanes").classList.add("dual");$("fmDualBtn").textContent="▣ Single Pane";}
  fmLoad(1,"/data");fmRender(0);
}
function bridgeDisconnect(){
  bridgePeerIp="";$("bridgeDiscBtn").classList.add("hidden");$("bridgeRoots1").classList.add("hidden");
  $("bridgeStat").textContent="Disconnected";
  fmLoad(1,"/mnt/usb0");fmRender(0);
}
$("bridgeConnBtn").onclick=bridgeConnect;
$("bridgeDiscBtn").onclick=bridgeDisconnect;
async function bridgePull(remotePath,isDir){
  const destDir=fmPanes[0].cur||"/data";
  toast("Pulling from "+bridgePeerIp+" -> "+destDir+"...");
  const r=await fetch("/api/bridge/pull",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({ip:bridgePeerIp,remote_path:remotePath,local_dir:destDir,is_dir:!!isDir})});
  const d=await r.json();if(!d.ok)return toast(d.message||"Pull failed");
  fmStartTaskPoll();
}
async function bridgePush(localPath,isDir){
  const destDir=fmPanes[1].cur||"/data";
  toast("Pushing to "+bridgePeerIp+" -> "+destDir+"...");
  const r=await fetch("/api/bridge/push",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({ip:bridgePeerIp,local_path:localPath,remote_dir:destDir,is_dir:!!isDir})});
  const d=await r.json();toast(d.ok?(d.message||"Pushing in background..."):(d.message||"Push failed"));
  if(d.ok)setTimeout(()=>fmLoad(1,destDir),2000);
}
const origFmUpdateTb=fmUpdateToolbar;
fmUpdateToolbar=function(){
  origFmUpdateTb();
  const bb=$("fmBridgeBatchBtn");
  if(!bb)return;
  const pn=fmPanes[fmActive];
  bb.classList.toggle("hidden",!bridgePeerIp);
  bb.disabled=!bridgePeerIp||pn.sel.size===0;
  bb.textContent=fmActive===0?"🌉 Push Selected → Peer":"🌉 Pull Selected ← Peer";
};
$("fmBridgeBatchBtn").onclick=async()=>{
  if(!bridgePeerIp)return;
  const pn=fmPanes[fmActive];const names=Array.from(pn.sel);
  if(!names.length)return;
  for(const nm of names){
    const ent=pn.entries.find(x=>x.name===nm)||{dir:false};
    const full=fmJoin(pn.cur,nm);
    if(fmActive===0)await bridgePush(full,ent.dir);
    else await bridgePull(full,ent.dir);
  }
  pn.sel.clear();fmRender(fmActive);
};

/* ---- Dedicated Bridge Tab: Auto-Scan LAN, Saved Consoles, Quick Sync & Peer PKGs ---- */
let brgSaved=JSON.parse(localStorage.getItem("mh_saved_peers")||"[]");
function brgRenderSaved(){
  const sp=$("brgSavedPills");sp.innerHTML="";
  brgSaved.forEach((p,idx)=>{
    const b=document.createElement("button");b.className="btn sec";b.style.cssText="padding:4px 9px;font-size:11px";
    b.textContent="🎮 "+(p.name||p.ip)+" ("+p.ip+")";
    b.onclick=()=>brgConnectIp(p.ip);
    b.oncontextmenu=e=>{e.preventDefault();if(confirm("Remove "+p.ip+"?")){brgSaved.splice(idx,1);localStorage.setItem("mh_saved_peers",JSON.stringify(brgSaved));brgRenderSaved();}};
    sp.appendChild(b);
  });
}
async function brgPageInit(){
  brgRenderSaved();
  try{
    const r=await fetch("/api/info");const d=await r.json();
    $("brgLocalTitle").textContent="💻 This "+(d.platform||"Console")+" ("+(d.ip||"LAN")+")";
    $("brgLocalMeta").textContent=`FW ${d.fw||"?"} • MaxHEN ${d.version||"?"} • CPU ${d.cpu_temp||"--"}°C`;
  }catch{}
  if(bridgePeerIp)$("brgPageIp").value=bridgePeerIp;
}
async function brgConnectIp(ip,nick){
  $("brgPageIp").value=ip;$("bridgeIpIn").value=ip;
  const t0=performance.now();
  const r=await fetch("/api/sync/peer",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({ip,action:"ping"})});
  const d=await r.json();const ms=Math.round(performance.now()-t0);
  if(!d.ok){$("brgLinkBadge").textContent="🔴 Unreachable";return toast(d.message||"Peer unreachable");}
  bridgePeerIp=ip;localStorage.setItem("mh_bridge_ip",ip);
  if(nick&&!brgSaved.some(x=>x.ip===ip)){brgSaved.push({ip,name:nick});localStorage.setItem("mh_saved_peers",JSON.stringify(brgSaved));brgRenderSaved();}
  $("brgLinkBadge").textContent=`🟢 Connected • ${ms} ms`;
  $("brgPeerTitle").textContent=`🌉 ${d.platform||"Peer"} (${ip})`;
  $("brgPeerMeta").textContent=`FW ${d.fw||"?"} • MaxHEN ${d.version||"?"} • CPU ${d.cpu_temp||"--"}°C`;
  $("brgSyncStat").textContent="Connected! Ready to transfer files, saves, cheats, or PKGs.";
  $("bridgeDiscBtn").classList.remove("hidden");
  $("bridgeStat").textContent="Connected to "+ip+" (Right pane = Peer Console)";
  toast("Bridge connected to "+ip);
}
$("brgPageConnBtn").onclick=()=>{const ip=$("brgPageIp").value.trim();if(!ip)return toast("Enter peer IP");brgConnectIp(ip,$("brgNickIn").value.trim());};
$("brgOpenFmBtn").onclick=async()=>{
  const ip=$("brgPageIp").value.trim()||bridgePeerIp;
  if(ip&&!bridgePeerIp)await brgConnectIp(ip);
  document.querySelector('.tab[data-tab="fm"]').click();
  if(bridgePeerIp){if(!fmDual){fmDual=true;$("fmPane1").classList.remove("hidden");$("fmPanes").classList.add("dual");$("fmDualBtn").textContent="▣ Single Pane";}fmLoad(1,"/data");}
};
$("brgScanLanBtn").onclick=async()=>{
  const ll=$("brgLanList");ll.classList.remove("hidden");ll.innerHTML='<div class="sub">Scanning LAN :9080 for PS4/PS5 MaxHEN consoles (~2s)...</div>';
  const r=await fetch("/api/bridge/scan",{method:"POST"});const d=await r.json();
  ll.innerHTML="";
  const peers=d.peers||[];
  if(!peers.length){ll.innerHTML='<div class="sub">No other MaxHEN consoles found on subnet</div>';return;}
  for(const p of peers){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">🎮 ${escHtml(p.platform)} • ${escHtml(p.ip)}</div><div class="meta">FW ${escHtml(p.fw||"?")} • MaxHEN ${escHtml(p.version||"?")}</div></div>`;
    const cb=document.createElement("button");cb.className="btn";cb.style.cssText="padding:4px 9px;font-size:11px";cb.textContent="🔗 Connect";
    cb.onclick=()=>brgConnectIp(p.ip,p.platform+" "+p.fw);
    el.appendChild(cb);ll.appendChild(el);
  }
};
async function brgQuickSync(action){
  if(!bridgePeerIp)return toast("Connect a peer console first");
  $("brgSyncStat").textContent="Syncing "+action+"...";
  const r=await fetch("/api/sync/peer",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({ip:bridgePeerIp,action})});
  const d=await r.json();
  $("brgSyncStat").textContent=d.ok?(action==="cheats"?`Synced ${d.synced||0} cheat(s)`:(d.message||"Synced!")):(d.message||"Sync failed");
  toast($("brgSyncStat").textContent);
}
$("brgPeekBtn").onclick=()=>{
  if(!bridgePeerIp)return toast("Connect a peer console first");
  const img=$("brgPeerImg");img.classList.remove("hidden");img.src="http://"+bridgePeerIp+":9080/api/screen/latest?t="+Date.now();
};
$("brgLoadPkgsBtn").onclick=async()=>{
  if(!bridgePeerIp)return toast("Connect a peer console first");
  const pl=$("brgPkgList");pl.innerHTML='<div class="sub">Scanning /data/pkg &amp; /mnt/usb0 on '+escHtml(bridgePeerIp)+'...</div>';
  const dirs=["/data/pkg","/mnt/usb0"];let found=[];
  for(const dir of dirs){
    try{const r=await fetch("/api/bridge/list?ip="+encodeURIComponent(bridgePeerIp)+"&path="+encodeURIComponent(dir));const d=await r.json();
      for(const e of (d.entries||[])){if(!e.dir&&e.name.toLowerCase().endsWith(".pkg"))found.push({name:e.name,size:e.size,path:dir+"/"+e.name});}
    }catch{}
  }
  pl.innerHTML="";if(!found.length){pl.innerHTML='<div class="sub">No .pkg files found in /data/pkg or /mnt/usb0</div>';return;}
  for(const f of found){
    const el=document.createElement("div");el.className="item";el.style.padding="6px 10px";
    el.innerHTML=`<div style="min-width:0;flex:1"><div class="name">📦 ${escHtml(f.name)}</div><div class="meta">${escHtml(f.path)} • ${fmtBytes(f.size)}</div></div>`;
    const ib=document.createElement("button");ib.className="btn";ib.style.cssText="padding:4px 9px;font-size:11px";ib.textContent="Install";
    ib.onclick=async()=>{const u="http://"+bridgePeerIp+":9080/api/fs/download?path="+encodeURIComponent(f.path);const rr=await fetch("/api/install-url",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({url:u,install:true})});const dd=await rr.json();toast(dd.message||(dd.ok?"Installing...":"Failed"));};
    el.appendChild(ib);pl.appendChild(el);
  }
};

/* ---- QoL: After-Task Power, PKG Auto-Rename, Vault USB Mirror, Safety Guard, Guide & i18n ---- */
$("afterTaskSel").onchange=async()=>{
  const mode=$("afterTaskSel").value;
  await fetch("/api/system/after_task_power",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({mode})});
  toast(mode==="none"?"Auto power-off disabled":("Will "+mode+" after task finishes"));
};
$("pkgAutoRenameBtn").onclick=async()=>{
  const r=await fetch("/api/pkgs/auto_rename",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"});
  const d=await r.json();toast(d.ok?(`Renamed ${d.renamed} PKG(s)`):(d.message||"Rename failed"));
  if(d.ok)refresh();
};
$("savMirrorUsbBtn").onclick=async()=>{
  const r=await fetch("/api/saves/vault_mirror_usb",{method:"POST"});
  const d=await r.json();toast(d.ok?(`Mirrored ${d.mirrored} save(s) to USB`):(d.message||"Mirror failed"));
};
const origRefreshSafety=refresh;
refresh=async function(){
  await origRefreshSafety();
  try{
    const r=await fetch("/api/info");const d=await r.json();
    const sp=$("safetyPill");
    if(d.unmountDeadlock){
      sp.classList.remove("hidden");sp.textContent=`🚨 Unmount Freeze (${d.unmountDeadlockTid||"PFS"}) — Power Off`;
      sp.onclick=emergencyPoweroff;
    }else if(d.thermalWarn){
      sp.classList.remove("hidden");sp.textContent=`🔥 ${d.cpuTemp}°C Boost Fan`;
      sp.onclick=async()=>{await fetch("/api/config",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({enable_fan_speed:true,fan_threshold:62})});toast("Fan boosted to 62°C target");refresh();};
    }else if(d.lowSpaceWarn){
      sp.classList.remove("hidden");sp.textContent="⚠️ Low Space (<5GB) Clean";
      sp.onclick=async()=>{const cr=await fetch("/api/storage/clean_orphans",{method:"POST"});const cd=await cr.json();toast(`Freed ${cd.freed_mb||0} MB`);refresh();};
    }else if(d.lastCrashReason){
      sp.classList.remove("hidden");sp.textContent=`🛡️ Crash Saved (${d.lastCrashReason})`;
      sp.onclick=()=>setTab("logs");
    }else sp.classList.add("hidden");
  }catch{}
};
$("guideBtn").onclick=()=>{
  alert("MaxHEN Studio (:9080) Quick-Start:\n\n1. Remote PKG: Drop .pkg or queue http:// URLs (with Auto Rest Mode).\n2. File Manager: Drag/drop files (>4MB resumes), click Scan NTFS for NTFS USB drives & direct PKG install.\n3. Bridge: Auto-scan LAN to connect PS4 <-> PS5 and transfer files/PKGs.\n4. Saves: Auto-backups on exit & auto-restores on reinstall; scan USB for PS4 -> PS5 saves.\n5. Cheats: Scan values or AOB patterns, and click Adopt on .json cheats for new versions.");
};
const mhI18n={
  en:{pkg:"📦 Remote PKG",fm:"📂 File Manager",bridge:"🌉 Bridge",games:"🕹️ Games",saves:"💾 Saves",media:"📸 Media",music:"🎵 Remote Music",cheats:"🎮 Cheats & Patches",tools:"🔌 Payloads & Plugins",logs:"📜 Logs",cfg:"⚙️ Console Settings",ui:"🎨 Themes & UI",screen:"📺 Screen",browser:"🌐 Browser"},
  zh:{pkg:"📦 远程安装",fm:"📂 文件管理",bridge:"🌉 双机互联",games:"🕹️ 游戏",saves:"💾 存档",media:"📸 媒体",music:"🎵 远程音乐",cheats:"🎮 金手指与补丁",tools:"🔌 载荷与插件",logs:"📜 日志",cfg:"⚙️ 系统设置",ui:"🎨 主题界面",screen:"📺 屏幕",browser:"🌐 浏览器"},
  es:{pkg:"📦 PKG Remoto",fm:"📂 Archivos",bridge:"🌉 Puente",games:"🕹️ Juegos",saves:"💾 Partidas",media:"📸 Medios",music:"🎵 Música",cheats:"🎮 Trucos y Parches",tools:"🔌 Payloads",logs:"📜 Registros",cfg:"⚙️ Ajustes",ui:"🎨 Temas",screen:"📺 Pantalla",browser:"🌐 Navegador"}
};
function applyLang(l){
  const m=mhI18n[l]||mhI18n.en;
  document.querySelectorAll(".tab").forEach(b=>{if(m[b.dataset.tab])b.textContent=m[b.dataset.tab];});
}
$("langSel").value=localStorage.getItem("mh_lang")||"en";
applyLang($("langSel").value);
$("langSel").onchange=()=>{localStorage.setItem("mh_lang",$("langSel").value);applyLang($("langSel").value);};
</script>
</body>
</html>
)HTML";

void send_response(int fd, int status, const char *status_text,
                   const char *content_type, const char *body, size_t len) {
  char hdr[512];
  const int n = std::snprintf(
      hdr, sizeof(hdr),
      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
      "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
      status, status_text, content_type, len);
  if (n > 0) {
    (void)send(fd, hdr, static_cast<size_t>(n), 0);
  }
  size_t off = 0;
  while (off < len) {
    const ssize_t w = send(fd, body + off, len - off, 0);
    if (w <= 0)
      break;
    off += static_cast<size_t>(w);
  }
}

void send_json(int fd, int status, const std::string &json) {
  send_response(fd, status, status == 200 ? "OK" : "Bad Request",
                "application/json", json.data(), json.size());
}

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (static_cast<unsigned char>(c) >= 0x20) {
      out.push_back(c);
    }
  }
  return out;
}

std::string url_encode(std::string_view s) {
  std::string out;
  out.reserve(s.size() * 2);
  char hex[4]{};
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
      out.push_back(static_cast<char>(c));
    } else {
      std::snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

std::string url_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() &&
        std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      char hex[3] = {s[i + 1], s[i + 2], '\0'};
      out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
      i += 2;
    } else if (s[i] == '+') {
      out.push_back(' ');
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string query_param(std::string_view query, std::string_view key) {
  size_t pos = 0;
  while (pos < query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string_view pair =
        query.substr(pos, amp == std::string_view::npos ? query.size() - pos
                                                        : amp - pos);
    const size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
      return url_decode(pair.substr(eq + 1));
    }
    if (amp == std::string_view::npos)
      break;
    pos = amp + 1;
  }
  return {};
}

std::string sanitize_file_name(std::string raw) {
  const size_t slash = raw.find_last_of("/\\");
  if (slash != std::string::npos)
    raw = raw.substr(slash + 1);
  std::string out;
  for (char c : raw) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' ||
        c == '_' || c == ' ') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..")
    out = "upload.bin";
  return out;
}

std::string sanitize_pkg_name(std::string raw) {
  std::string out = sanitize_file_name(std::move(raw));
  if (out.size() < 5 || out.substr(out.size() - 4) != ".pkg") {
    out += ".pkg";
  }
  return out;
}

bool is_valid_tid(std::string_view tid) {
  if (tid.size() != 9)
    return false;
  for (unsigned char c : tid) {
    if (!std::isalnum(c))
      return false;
  }
  return true;
}

bool is_safe_segment(std::string_view s) {
  return !s.empty() && s != "." && s != ".." &&
         s.find('/') == std::string_view::npos &&
         s.find('\\') == std::string_view::npos &&
         s.find("..") == std::string_view::npos;
}

bool is_safe_abs_path(const std::string &p) {
  if (p.empty() || p.front() != '/' || p.size() >= 1024)
    return false;
  if (p.find("..") != std::string::npos) {
    size_t i = 0;
    while (i < p.size()) {
      const size_t sl = p.find('/', i);
      const std::string_view seg(
          p.data() + i, (sl == std::string::npos ? p.size() : sl) - i);
      if (seg == "." || seg == "..")
        return false;
      if (sl == std::string::npos)
        break;
      i = sl + 1;
    }
  }
  return true;
}

bool is_protected_root(const std::string &p) {
  return p == "/" || p == "/data" || p == "/user" || p == "/mnt" ||
         p == "/system" || p == "/system_ex" || p == "/dev";
}

bool path_exists(const std::string &p) {
  struct stat st {};
  return ::lstat(p.c_str(), &st) == 0;
}

bool is_same_or_subpath(const std::string &src, const std::string &dst) {
  if (src == dst)
    return true;
  if (src == "/")
    return true;
  return dst.size() > src.size() && dst.compare(0, src.size(), src) == 0 &&
         dst[src.size()] == '/';
}

uint64_t mono_ns() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

void get_fs_space(const std::string &p, uint64_t &free_b, uint64_t &total_b) {
  free_b = 0;
  total_b = 0;
  struct statvfs sv {};
  if (::statvfs(p.c_str(), &sv) == 0) {
    free_b = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    total_b = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
}

struct FsTaskItem {
  std::string from;
  std::string to;
};

struct FsTaskState {
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  bool active = false;
  std::atomic<bool> cancel{false};
  std::string op;
  bool overwrite = false;
  bool auto_install = false;
  std::vector<FsTaskItem> items;
  uint64_t total_bytes = 0;
  uint64_t done_bytes = 0;
  uint64_t total_files = 0;
  uint64_t done_files = 0;
  std::string current_file;
  std::string error;
  bool ok = true;
  uint64_t start_ns = 0;
};

FsTaskState g_fs_task;

void *fs_task_worker(void *);
void maybe_trigger_post_task_power();

bool start_fs_task(const std::string &op, bool overwrite,
                   std::vector<FsTaskItem> items, bool auto_install,
                   int &http_status, std::string &err_out) {
  pthread_mutex_lock(&g_fs_task.mu);
  if (g_fs_task.active) {
    pthread_mutex_unlock(&g_fs_task.mu);
    http_status = 409;
    err_out = "Another transfer is already running";
    return false;
  }
  g_fs_task.active = true;
  g_fs_task.cancel.store(false, std::memory_order_release);
  g_fs_task.op = op;
  g_fs_task.overwrite = overwrite;
  g_fs_task.auto_install = auto_install;
  g_fs_task.items = std::move(items);
  g_fs_task.total_bytes = 0;
  g_fs_task.done_bytes = 0;
  g_fs_task.total_files = 0;
  g_fs_task.done_files = 0;
  g_fs_task.current_file.clear();
  g_fs_task.error.clear();
  g_fs_task.ok = true;
  g_fs_task.start_ns = 0;
  pthread_mutex_unlock(&g_fs_task.mu);

  pthread_t wt{};
  if (pthread_create(&wt, nullptr, fs_task_worker, nullptr) != 0) {
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.active = false;
    pthread_mutex_unlock(&g_fs_task.mu);
    http_status = 500;
    err_out = "Failed to start worker";
    return false;
  }
  pthread_detach(wt);
  return true;
}

void fs_task_set_file(const std::string &name) {
  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.current_file = name;
  pthread_mutex_unlock(&g_fs_task.mu);
}

void fs_task_add_progress(uint64_t bytes, uint64_t files) {
  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.done_bytes += bytes;
  g_fs_task.done_files += files;
  pthread_mutex_unlock(&g_fs_task.mu);
}

void scan_size_recursive(const std::string &path, uint64_t &bytes,
                         uint64_t &files) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      scan_size_recursive((path == "/" ? "/" : path + "/") + de->d_name, bytes,
                          files);
    }
    ::closedir(d);
    return;
  }
  bytes += static_cast<uint64_t>(st.st_size);
  files += 1;
}

bool write_all_fd(int fd, const void *buf, size_t len);

struct PipeRing {
  static constexpr int kSlots = 4;
  int in_fd = -1;
  bool track_task = false;
  std::vector<std::vector<char>> bufs;
  size_t len[kSlots] = {};
  int head = 0;
  int tail = 0;
  int count = 0;
  bool eof = false;
  bool read_err = false;
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t not_full = PTHREAD_COND_INITIALIZER;
  pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
};

void *copy_reader_thread(void *arg) {
  auto *r = static_cast<PipeRing *>(arg);
  off_t read_off = 0;
  for (;;) {
    pthread_mutex_lock(&r->mu);
    while (r->count == PipeRing::kSlots && !r->read_err &&
           !(r->track_task && g_fs_task.cancel.load(std::memory_order_acquire))) {
      pthread_cond_wait(&r->not_full, &r->mu);
    }
    if (r->read_err ||
        (r->track_task && g_fs_task.cancel.load(std::memory_order_acquire))) {
      r->eof = true;
      pthread_cond_signal(&r->not_empty);
      pthread_mutex_unlock(&r->mu);
      break;
    }
    const int slot = r->head;
    pthread_mutex_unlock(&r->mu);

    char *dst_buf = r->bufs[static_cast<size_t>(slot)].data();
    size_t got = 0;
    bool hit_eof = false;
    bool err = false;
    while (got < kCopyBufBytes) {
      if (r->track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        err = true;
        break;
      }
      const ssize_t n =
          ::read(r->in_fd, dst_buf + got, kCopyBufBytes - got);
      if (n == 0) {
        hit_eof = true;
        break;
      }
      if (n < 0) {
        if (errno == EINTR)
          continue;
        err = true;
        break;
      }
      got += static_cast<size_t>(n);
    }
    if (got > 0) {
      (void)posix_fadvise(r->in_fd, read_off, static_cast<off_t>(got),
                          POSIX_FADV_DONTNEED);
      read_off += static_cast<off_t>(got);
    }

    pthread_mutex_lock(&r->mu);
    if (got > 0) {
      r->len[slot] = got;
      r->head = (r->head + 1) % PipeRing::kSlots;
      r->count++;
    }
    if (err)
      r->read_err = true;
    if (hit_eof || err)
      r->eof = true;
    pthread_cond_signal(&r->not_empty);
    pthread_mutex_unlock(&r->mu);
    if (hit_eof || err)
      break;
  }
  return nullptr;
}

bool copy_file_buf(const std::string &src, const std::string &dst,
                   bool overwrite = true, bool track_task = false) {
  if (!overwrite && path_exists(dst))
    return false;
  const int in_fd = ::open(src.c_str(), O_RDONLY);
  if (in_fd < 0)
    return false;
  struct stat src_st {};
  const off_t src_size = (::fstat(in_fd, &src_st) == 0) ? src_st.st_size : 0;
  (void)posix_fadvise(in_fd, 0, 0, POSIX_FADV_SEQUENTIAL);

  const int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    ::close(in_fd);
    return false;
  }
  if (src_size > 0)
    (void)posix_fallocate(out_fd, 0, src_size);

  if (track_task) {
    const size_t sl = src.find_last_of('/');
    fs_task_set_file(sl == std::string::npos ? src : src.substr(sl + 1));
  }

  bool ok = true;
  if (src_size < static_cast<off_t>(kCopyBufBytes)) {
    std::vector<char> buf(
        src_size > 0 ? static_cast<size_t>(src_size) : 65536);
    for (;;) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      const ssize_t n = ::read(in_fd, buf.data(), buf.size());
      if (n == 0)
        break;
      if (n < 0) {
        if (errno == EINTR)
          continue;
        ok = false;
        break;
      }
      if (!write_all_fd(out_fd, buf.data(), static_cast<size_t>(n))) {
        ok = false;
        break;
      }
      if (track_task)
        fs_task_add_progress(static_cast<uint64_t>(n), 0);
    }
  } else {
    constexpr off_t kSyncWindowBytes = 256 * 1024 * 1024;
    PipeRing ring;
    ring.in_fd = in_fd;
    ring.track_task = track_task;
    ring.bufs.resize(PipeRing::kSlots);
    for (int i = 0; i < PipeRing::kSlots; ++i)
      ring.bufs[static_cast<size_t>(i)].resize(kCopyBufBytes);

    pthread_t rt{};
    if (pthread_create(&rt, nullptr, copy_reader_thread, &ring) != 0) {
      ::close(out_fd);
      ::close(in_fd);
      (void)::unlink(dst.c_str());
      return false;
    }

    off_t sync_off = 0;
    off_t since_sync = 0;
    for (;;) {
      pthread_mutex_lock(&ring.mu);
      while (ring.count == 0 && !ring.eof)
        pthread_cond_wait(&ring.not_empty, &ring.mu);
      if (ring.count == 0 && ring.eof) {
        if (ring.read_err)
          ok = false;
        pthread_mutex_unlock(&ring.mu);
        break;
      }
      const int slot = ring.tail;
      const size_t n = ring.len[slot];
      pthread_mutex_unlock(&ring.mu);

      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      if (!write_all_fd(out_fd, ring.bufs[static_cast<size_t>(slot)].data(),
                        n)) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      pthread_mutex_lock(&ring.mu);
      ring.tail = (ring.tail + 1) % PipeRing::kSlots;
      ring.count--;
      pthread_cond_signal(&ring.not_full);
      pthread_mutex_unlock(&ring.mu);

      if (track_task)
        fs_task_add_progress(static_cast<uint64_t>(n), 0);

      since_sync += static_cast<off_t>(n);
      if (since_sync >= kSyncWindowBytes) {
        (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
        sync_off += since_sync;
        since_sync = 0;
      }
    }
    pthread_join(rt, nullptr);
    if (ok && since_sync > 0) {
#if defined(__ORBIS__) || defined(PS4)
      (void)fsync(out_fd);
#else
      (void)fdatasync(out_fd);
#endif
      (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
    }
  }

  ::close(out_fd);
  ::close(in_fd);
  if (!ok) {
    (void)::unlink(dst.c_str());
  } else if (track_task) {
    fs_task_add_progress(0, 1);
  }
  return ok;
}

bool copy_recursive(const std::string &src, const std::string &dst,
                    bool overwrite = true, bool track_task = false) {
  if (is_same_or_subpath(src, dst))
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    (void)::mkdir(dst.c_str(), 0777);
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      const std::string sp = (src == "/" ? "/" : src + "/") + de->d_name;
      const std::string dp = (dst == "/" ? "/" : dst + "/") + de->d_name;
      if (!copy_recursive(sp, dp, overwrite, track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  return copy_file_buf(src, dst, overwrite, track_task);
}

bool remove_recursive(const std::string &path, bool track_task = false) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      if (!remove_recursive((path == "/" ? "/" : path + "/") + de->d_name,
                            track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok && (::rmdir(path.c_str()) == 0);
  }
  if (track_task) {
    const size_t sl = path.find_last_of('/');
    fs_task_set_file(sl == std::string::npos ? path : path.substr(sl + 1));
  }
  const bool ok = (::unlink(path.c_str()) == 0);
  if (ok && track_task)
    fs_task_add_progress(static_cast<uint64_t>(st.st_size), 1);
  return ok;
}

bool unzip_archive(const std::string &zip_path_in, const std::string &dest_dir,
                   int &out_files, std::string &err, bool track_task = false);
bool zip_create_archive(const std::string &src, const std::string &dst_zip,
                        std::string &err, bool track_task = false);
bool download_http_pkg(const std::string &url, const std::string &dest_path,
                       std::string &err_out, bool track_task = false);

void *fs_task_worker(void *) {
  pthread_mutex_lock(&g_fs_task.mu);
  const std::string op = g_fs_task.op;
  const bool overwrite = g_fs_task.overwrite;
  const bool auto_install = g_fs_task.auto_install;
  const std::vector<FsTaskItem> items = g_fs_task.items;
  pthread_mutex_unlock(&g_fs_task.mu);

  uint64_t tot_b = 0, tot_f = 0;
  if (op == "copy" || op == "move" || op == "delete" || op == "zip") {
    for (const auto &it : items)
      scan_size_recursive(it.from, tot_b, tot_f);
  }

  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.total_bytes = tot_b;
  g_fs_task.total_files = tot_f;
  g_fs_task.start_ns = mono_ns();
  pthread_mutex_unlock(&g_fs_task.mu);

  bool ok = true;
  std::string err;
  for (const auto &it : items) {
    if (g_fs_task.cancel.load(std::memory_order_acquire)) {
      ok = false;
      err = "Cancelled";
      break;
    }
    if (op == "delete") {
      if (!remove_recursive(it.from, true)) {
        ok = false;
        err = "Delete failed: " + it.from;
        break;
      }
    } else if (op == "copy") {
      if (!copy_recursive(it.from, it.to, overwrite, true)) {
        ok = false;
        err = g_fs_task.cancel.load(std::memory_order_acquire)
                  ? "Cancelled"
                  : ("Copy failed: " + it.from);
        break;
      }
    } else if (op == "move") {
      if (!overwrite && path_exists(it.to)) {
        ok = false;
        err = "Destination exists: " + it.to;
        break;
      }
      if (overwrite && path_exists(it.to) && it.from != it.to)
        (void)remove_recursive(it.to, false);
      if (::rename(it.from.c_str(), it.to.c_str()) == 0) {
        uint64_t b = 0, f = 0;
        scan_size_recursive(it.to, b, f);
        fs_task_add_progress(b, f);
      } else if (errno == EXDEV) {
        if (!copy_recursive(it.from, it.to, overwrite, true) ||
            !remove_recursive(it.from, false)) {
          ok = false;
          err = g_fs_task.cancel.load(std::memory_order_acquire)
                    ? "Cancelled"
                    : ("Move failed: " + it.from);
          break;
        }
      } else {
        ok = false;
        err = "Move failed: " + it.from;
        break;
      }
    } else if (op == "unzip") {
      int cnt = 0;
      if (!unzip_archive(it.from, it.to, cnt, err, true)) {
        ok = false;
        break;
      }
    } else if (op == "zip") {
      if (!zip_create_archive(it.from, it.to, err, true)) {
        ok = false;
        break;
      }
    } else if (op == "url_dl") {
      fs_task_set_file(it.to);
      if (!download_http_pkg(it.from, it.to, err, true)) {
        ok = false;
        break;
      }
      fs_task_add_progress(0, 1);
      if (auto_install)
        (void)plugin_ui_bridge::install_pkg(it.to);
    }
  }

  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.ok = ok;
  g_fs_task.error = err;
  g_fs_task.active = false;
  pthread_mutex_unlock(&g_fs_task.mu);
  maybe_trigger_post_task_power();
  return nullptr;
}

std::atomic<int> g_post_task_power{0}; // 0=none, 1=rest_mode, 2=shutdown

void maybe_trigger_post_task_power() {
  const int mode = g_post_task_power.exchange(0, std::memory_order_acq_rel);
  if (mode <= 0)
    return;
  max_notify(1, "MaxHEN: Task complete — %s in 5s",
             mode == 1 ? "entering Rest Mode" : "shutting down");
  ::sleep(5);
  using PowerFn = int (*)(void);
  const char *sym = (mode == 1) ? "sceSystemServiceEnterSuspend" : "sceSystemServicePowerOff";
  PowerFn fn = reinterpret_cast<PowerFn>(::dlsym(RTLD_DEFAULT, sym));
  if (fn) {
    (void)fn();
  }
}

bool write_all_fd(int fd, const void *buf, size_t len) {
  const auto *p = static_cast<const unsigned char *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool extract_json_string(std::string_view json, std::string_view key,
                         std::string &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  const size_t q1 = json.find('"', colon + 1);
  if (q1 == std::string_view::npos)
    return false;
  out.clear();
  for (size_t i = q1 + 1; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '"')
      return true;
    if (c == '\\' && i + 1 < json.size()) {
      const char esc = json[++i];
      if (esc == 'n')
        out.push_back('\n');
      else if (esc == 'r')
        out.push_back('\r');
      else if (esc == 't')
        out.push_back('\t');
      else
        out.push_back(esc);
    } else {
      out.push_back(c);
    }
  }
  return false;
}

bool extract_json_bool(std::string_view json, std::string_view key, bool &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  const std::string_view rest = json.substr(colon + 1);
  const size_t t = rest.find("true");
  const size_t f = rest.find("false");
  const size_t comma = rest.find_first_of(",}");
  if (t != std::string_view::npos && (comma == std::string_view::npos || t < comma)) {
    out = true;
    return true;
  }
  if (f != std::string_view::npos && (comma == std::string_view::npos || f < comma)) {
    out = false;
    return true;
  }
  return false;
}

bool extract_json_int(std::string_view json, std::string_view key, int &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  char *end = nullptr;
  const long v = std::strtol(json.data() + colon + 1, &end, 10);
  if (end == json.data() + colon + 1)
    return false;
  out = static_cast<int>(v);
  return true;
}

bool extract_json_u64(std::string_view json, std::string_view key, uint64_t &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  char *end = nullptr;
  const unsigned long long v = std::strtoull(json.data() + colon + 1, &end, 10);
  if (end == json.data() + colon + 1)
    return false;
  out = static_cast<uint64_t>(v);
  return true;
}

struct PkgStreamReq {
  uint64_t id = 0;
  uint64_t offset = 0;
  uint64_t length = 0;
  bool done = false;
  std::string data;
};

struct PkgStreamSession {
  std::string id;
  std::string name;
  uint64_t size = 0;
  bool active = true;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<uint64_t> pending_q;
  std::unordered_map<uint64_t, std::shared_ptr<PkgStreamReq>> reqs;
  uint64_t next_req_id = 1;
  std::time_t last_activity = 0;
};

std::mutex g_pkg_streams_mu;
std::unordered_map<std::string, std::shared_ptr<PkgStreamSession>> g_pkg_streams;
std::atomic<uint64_t> g_pkg_stream_seq{1};

std::shared_ptr<PkgStreamSession> find_pkg_stream(const std::string &id) {
  std::lock_guard<std::mutex> lk(g_pkg_streams_mu);
  auto it = g_pkg_streams.find(id);
  return (it == g_pkg_streams.end()) ? nullptr : it->second;
}

bool download_http_pkg(const std::string &url, const std::string &dest_path,
                       std::string &err_out, bool track_task) {
  if (url.rfind("http://", 0) != 0) {
    err_out = "Only http:// local network URLs are supported";
    return false;
  }
  const std::string_view rest = std::string_view(url).substr(7);
  const size_t slash = rest.find('/');
  const std::string_view hostport =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  const std::string req_path =
      slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
  const size_t colon = hostport.find(':');
  const std::string host(
      colon == std::string_view::npos ? hostport : hostport.substr(0, colon));
  const std::string port(
      colon == std::string_view::npos ? "80" : hostport.substr(colon + 1));

  struct addrinfo hints {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
    err_out = "DNS/host lookup failed";
    return false;
  }
  const int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    if (s >= 0)
      close(s);
    freeaddrinfo(res);
    err_out = "Connection failed";
    return false;
  }
  freeaddrinfo(res);

  char req[1024];
  const int rn = std::snprintf(
      req, sizeof(req),
      "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
      req_path.c_str(), host.c_str());
  if (rn <= 0 || static_cast<size_t>(rn) >= sizeof(req) ||
      send(s, req, static_cast<size_t>(rn), 0) != rn) {
    close(s);
    err_out = "Send failed";
    return false;
  }

  std::vector<char> buf(kIoBufBytes);
  std::string hdr;
  ssize_t first_n = 0;
  size_t body_start = std::string::npos;
  while (hdr.size() < kMaxHeaderBytes) {
    first_n = recv(s, buf.data(), 4096, 0);
    if (first_n <= 0)
      break;
    hdr.append(buf.data(), static_cast<size_t>(first_n));
    body_start = hdr.find("\r\n\r\n");
    if (body_start != std::string::npos)
      break;
  }
  if (body_start == std::string::npos) {
    close(s);
    err_out = "Invalid HTTP response";
    return false;
  }
  const size_t sp = hdr.find(' ');
  const int http_status =
      sp != std::string::npos ? std::atoi(hdr.c_str() + sp + 1) : 0;
  if (http_status != 200 && http_status != 206) {
    close(s);
    err_out = "HTTP status " + std::to_string(http_status);
    return false;
  }
  const size_t body_off = body_start + 4;
  if (track_task) {
    uint64_t cl = 0;
    size_t cl_pos = hdr.find("Content-Length:");
    if (cl_pos == std::string::npos)
      cl_pos = hdr.find("content-length:");
    if (cl_pos != std::string::npos)
      cl = std::strtoull(hdr.c_str() + cl_pos + 15, nullptr, 10);
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.total_bytes = cl;
    g_fs_task.total_files = 1;
    pthread_mutex_unlock(&g_fs_task.mu);
  }
  (void)mkdir(kPkgStageDir, 0777);
  const int fd =
      ::open(dest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) {
    close(s);
    err_out = "Failed to open destination file";
    return false;
  }
  bool ok = true;
  if (hdr.size() > body_off) {
    const size_t init_len = hdr.size() - body_off;
    ok = write_all_fd(fd, hdr.data() + body_off, init_len);
    if (ok && track_task)
      fs_task_add_progress(static_cast<uint64_t>(init_len), 0);
  }
  while (ok) {
    if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
      ok = false;
      err_out = "Cancelled";
      break;
    }
    const ssize_t n = recv(s, buf.data(), buf.size(), 0);
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    ok = write_all_fd(fd, buf.data(), static_cast<size_t>(n));
    if (ok && track_task)
      fs_task_add_progress(static_cast<uint64_t>(n), 0);
  }
  close(fd);
  close(s);
  if (!ok) {
    (void)::unlink(dest_path.c_str());
    err_out = "Download write failed";
  }
  return ok;
}

bool is_port_open_local(uint16_t port) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return false;
  int flags = fcntl(s, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(s, F_SETFL, flags | O_NONBLOCK);
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int rc = connect(s, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
  bool ok = (rc == 0);
  if (!ok && rc < 0 && errno == EINPROGRESS) {
    struct pollfd pfd {s, POLLOUT, 0};
    if (poll(&pfd, 1, 25) > 0 && (pfd.revents & POLLOUT)) {
      int soerr = 0;
      socklen_t sl = sizeof(soerr);
      if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0)
        ok = true;
    }
  }
  close(s);
  return ok;
}

void handle_info(int fd) {
  struct statvfs sv {};
  uint64_t disk_free = 0;
  uint64_t disk_total = 0;
  if (statvfs("/data", &sv) == 0) {
    disk_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    disk_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  uint64_t user_free = 0, user_total = 0, usb_free = 0, usb_total = 0;
  if (statvfs("/user", &sv) == 0) {
    user_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    user_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  struct stat st_usb {}, st_mnt {};
  if (::stat("/mnt/usb0", &st_usb) == 0 && ::stat("/mnt", &st_mnt) == 0 &&
      st_usb.st_dev != st_mnt.st_dev && statvfs("/mnt/usb0", &sv) == 0) {
    usb_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    usb_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  const max::Settings cfg = g_settings.snapshot();
  std::string json = "{";
  json += "\"ok\":true,\"version\":\"" + json_escape(MAXHEN_VERSION) +
          "\",";
  json += "\"fw\":\"PS5\",";
  json += "\"uptimeSec\":" + std::to_string(g_start_time > 0 ? static_cast<long long>(std::time(nullptr) - g_start_time) : 0LL) + ",";
  json += "\"daemonPid\":" + std::to_string(static_cast<long long>(::getpid())) + ",";
  json += "\"diskFree\":" + std::to_string(disk_free) + ",";
  json += "\"diskTotal\":" + std::to_string(disk_total) + ",";
  json += "\"userFree\":" + std::to_string(user_free) + ",";
  json += "\"userTotal\":" + std::to_string(user_total) + ",";
  json += "\"usbFree\":" + std::to_string(usb_free) + ",";
  json += "\"usbTotal\":" + std::to_string(usb_total) + ",";
  json += std::string("\"shelluiConnected\":") +
          (plugin_ui_bridge::is_client_connected() ? "true" : "false") + ",";
  std::string gtid;
  int gappid = 0;
  const bool has_game = get_running_app_tid(gtid, gappid);
  const int gpid = has_game ? get_game_pid() : -1;
  MaxFpsSample fps_s{};
  const bool fps_ok = (max_fps_read(&fps_s) == 0 && fps_s.valid != 0);
  json += "\"gameTid\":\"" + json_escape(gtid) + "\",";
  json += "\"gamePid\":" + std::to_string(gpid) + ",";
  json += "\"fpsValid\":" + std::string(fps_ok ? "true" : "false") + ",";
  json += "\"fps\":" + std::to_string(fps_ok ? static_cast<int>(fps_s.fps + 0.5f) : 0) + ",";
  int cpu_t = 0, soc_t = 0;
  (void)sceKernelGetCpuTemperature(&cpu_t);
  (void)sceKernelGetSocSensorTemperature(0, &soc_t);
  json += "\"cpuTemp\":" + std::to_string(cpu_t) + ",";
  json += "\"socTemp\":" + std::to_string(soc_t) + ",";
  const bool low_space = (disk_total > 0 && disk_free < 5ULL * 1024ULL * 1024ULL * 1024ULL);
  const bool thermal_warn = (cpu_t >= 80 || soc_t >= 80);
  if (cpu_t >= 82) {
    static std::atomic<int64_t> g_last_therm_toast{0};
    const int64_t now_s = static_cast<int64_t>(std::time(nullptr));
    if (now_s - g_last_therm_toast.load(std::memory_order_relaxed) >= 300) {
      g_last_therm_toast.store(now_s, std::memory_order_relaxed);
      max_notify(1, "Thermal Guard: CPU %dC! Consider boosting fan.", cpu_t);
    }
  }
  json += std::string("\"lowSpaceWarn\":") + (low_space ? "true" : "false") + ",";
  json += std::string("\"thermalWarn\":") + (thermal_warn ? "true" : "false") + ",";
  json += std::string("\"unmountDeadlock\":") +
          (max::daemon::klog::unmount_deadlock_active() ? "true" : "false") + ",";
  json += "\"unmountDeadlockTid\":\"" +
          json_escape(max::daemon::klog::unmount_deadlock_tid()) + "\",";
  json += "\"lastCrashReason\":\"" +
          json_escape(max::daemon::klog::last_crash_reason()) + "\",";
  json += "\"lastCrashTs\":" +
          std::to_string(static_cast<long long>(max::daemon::klog::last_crash_ts())) + ",";
  json += std::string("\"autoPoweroffOnFreeze\":") +
          (get_auto_poweroff_on_freeze() ? "true" : "false") + ",";
  json += "\"ps4mountActive\":" + std::string(is_port_open_local(8770) ? "true" : "false") + ",";
  json += "\"pldMgrActive\":" + std::string(is_port_open_local(8084) ? "true" : "false") + ",";
  json += "\"cheatRunnerActive\":" + std::string(is_port_open_local(9999) ? "true" : "false") + ",";
  json += "\"cfg\":{";
  json += "\"enable_fan_speed\":" +
          std::string(cfg.enable_fan_speed ? "true" : "false") + ",";
  json += "\"fan_threshold\":" + std::to_string(cfg.fan_threshold) + ",";
  json += "\"fan_curve_enabled\":" +
          std::string(cfg.fan_curve_enabled ? "true" : "false") + ",";
  json += "\"fan_curve\":\"" + json_escape(cfg.fan_curve.data()) + "\",";
  json += "\"klog_server_enabled\":" +
          std::string(cfg.klog_server_enabled ? "true" : "false") + ",";
  json += "\"quick_menu_shortcut_opt\":" +
          std::to_string(cfg.quick_menu_shortcut_opt) + ",";
  json +=
      "\"force_120hz\":" + std::string(cfg.force_120hz ? "true" : "false") + ",";
  json +=
      "\"unlock_hfr_vrr\":" + std::string(cfg.unlock_hfr_vrr ? "true" : "false") + ",";
  json += "\"display_tids\":" +
          std::string(cfg.display_tids ? "true" : "false") + ",";
  json += "\"overlay_enabled\":" +
          std::string(cfg.overlay_enabled ? "true" : "false") + ",";
  json += "\"overlay_offset_x\":" + std::to_string(cfg.overlay_offset_x) + ",";
  json += "\"overlay_offset_y\":" + std::to_string(cfg.overlay_offset_y) + ",";
  json += "\"overlay_fps\":" + std::string(cfg.overlay_fps ? "true" : "false") + ",";
  json += "\"overlay_cpu\":" + std::string(cfg.overlay_cpu ? "true" : "false") + ",";
  json += "\"overlay_gpu\":" + std::string(cfg.overlay_gpu ? "true" : "false") + ",";
  json += "\"overlay_ram\":" + std::string(cfg.overlay_ram ? "true" : "false") + ",";
  json += "\"overlay_fan\":" + std::string(cfg.overlay_fan ? "true" : "false") + ",";
  json += "\"overlay_ip\":" + std::string(cfg.overlay_ip ? "true" : "false") + ",";
  json += "\"overlay_uptime\":" + std::string(cfg.overlay_uptime ? "true" : "false") + ",";
  json += "\"overlay_fahrenheit\":" + std::string(cfg.overlay_fahrenheit ? "true" : "false") + ",";
  json += "\"overlay_background\":" + std::string(cfg.overlay_background ? "true" : "false") + ",";
  json += "\"overlay_font_size\":" + std::to_string(cfg.overlay_font_size) + ",";
  json += "\"overlay_pos\":" + std::to_string(cfg.overlay_pos) + ",";
  json += "\"overlay_align\":" + std::to_string(cfg.overlay_align) + ",";
  json += "\"overlay_label_r\":" + std::to_string(cfg.overlay_label_r) + ",";
  json += "\"overlay_label_g\":" + std::to_string(cfg.overlay_label_g) + ",";
  json += "\"overlay_label_b\":" + std::to_string(cfg.overlay_label_b) + ",";
  json += "\"overlay_value_r\":" + std::to_string(cfg.overlay_value_r) + ",";
  json += "\"overlay_value_g\":" + std::to_string(cfg.overlay_value_g) + ",";
  json += "\"overlay_value_b\":" + std::to_string(cfg.overlay_value_b) + ",";
  json += "\"overlay_bg_r\":" + std::to_string(cfg.overlay_bg_r) + ",";
  json += "\"overlay_bg_g\":" + std::to_string(cfg.overlay_bg_g) + ",";
  json += "\"overlay_bg_b\":" + std::to_string(cfg.overlay_bg_b) + ",";
  json += "\"overlay_bg_a\":" + std::to_string(cfg.overlay_bg_a) + ",";
  json += "\"pkg_delete_after\":" + std::string(cfg.pkg_delete_after ? "true" : "false") + ",";
  json += "\"disc_close_player\":" + std::string(cfg.disc_close_player ? "true" : "false") + ",";
  json += "\"disc_eject\":" + std::string(cfg.disc_eject ? "true" : "false") + ",";
  json += "\"ntp_auto_sync\":" + std::string(cfg.ntp_auto_sync ? "true" : "false") + ",";
  json += "\"svc_binsrv\":" + std::string(cfg.svc_binsrv ? "true" : "false") + ",";
  json += "\"svc_ftpsrv\":" + std::string(cfg.svc_ftpsrv ? "true" : "false") + ",";
  json += "\"svc_shsrv\":" + std::string(cfg.svc_shsrv ? "true" : "false") + ",";
  json += "\"svc_gdbsrv\":" + std::string(cfg.svc_gdbsrv ? "true" : "false") + ",";
  json += "\"svc_rpcsrv\":" + std::string(cfg.svc_rpcsrv ? "true" : "false") + ",";
  json += "\"app_jailbreak_enabled\":" +
          std::string(cfg.app_jailbreak_enabled ? "true" : "false");
  json += "},\"pkgs\":[";

  (void)mkdir(kPkgStageDir, 0777);
  DIR *dir = opendir(kPkgStageDir);
  bool first = true;
  if (dir) {
    struct dirent *de = nullptr;
    while ((de = readdir(dir)) != nullptr) {
      const std::string name = de->d_name;
      if (name.size() < 5 || name == "." || name == "..")
        continue;
      const size_t ext_off = name.size() - 4;
      if (std::tolower(static_cast<unsigned char>(name[ext_off])) != '.' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 1])) != 'p' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 2])) != 'k' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 3])) != 'g')
        continue;
      const std::string full = std::string(kPkgStageDir) + "/" + name;
      struct stat st {};
      if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        continue;
      if (!first)
        json += ",";
      first = false;
      json += "{\"name\":\"" + json_escape(name) + "\",\"path\":\"" +
              json_escape(full) + "\",\"size\":" +
              std::to_string(static_cast<uint64_t>(st.st_size)) + "}";
    }
    closedir(dir);
  }
  json += "]}";
  send_json(fd, 200, json);
}

// Compact self-contained SHA-256 for verifying large PKGs/files on PS5.
struct Sha256 {
  uint32_t s[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  uint64_t total = 0;
  uint8_t buf[64] = {};
  size_t len = 0;

  static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

  void block(const uint8_t *p) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
             (uint32_t(p[i * 4 + 2]) << 8) | uint32_t(p[i * 4 + 3]);
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = h + S1 + ch + K[i] + w[i];
      const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = S0 + maj;
      h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
    s[4] += e; s[5] += f; s[6] += g; s[7] += h;
  }

  void update(const uint8_t *data, size_t n) {
    total += n;
    while (n > 0) {
      const size_t take = std::min(n, 64 - len);
      std::memcpy(buf + len, data, take);
      len += take;
      data += take;
      n -= take;
      if (len == 64) {
        block(buf);
        len = 0;
      }
    }
  }

  std::string finish() {
    const uint64_t bits = total * 8;
    const uint8_t pad = 0x80;
    update(&pad, 1);
    const uint8_t zero = 0;
    while (len != 56)
      update(&zero, 1);
    uint8_t lbuf[8];
    for (int i = 0; i < 8; ++i)
      lbuf[i] = static_cast<uint8_t>(bits >> ((7 - i) * 8));
    update(lbuf, 8);
    char hex[65];
    for (int i = 0; i < 8; ++i)
      std::snprintf(hex + i * 8, 9, "%08x", s[i]);
    hex[64] = '\0';
    return std::string(hex);
  }
};

bool sha256_file_hex(const std::string &path, std::string &out_hex) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
  Sha256 ctx;
  std::vector<uint8_t> buf(kCopyBufBytes);
  off_t off = 0;
  for (;;) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ::close(fd);
      return false;
    }
    ctx.update(buf.data(), static_cast<size_t>(n));
    (void)posix_fadvise(fd, off, static_cast<off_t>(n), POSIX_FADV_DONTNEED);
    off += static_cast<off_t>(n);
  }
  ::close(fd);
  out_hex = ctx.finish();
  return true;
}

void mkdirs_for_parent(const std::string &file_path) {
  for (size_t i = 1; i < file_path.size(); ++i) {
    if (file_path[i] == '/')
      (void)::mkdir(file_path.substr(0, i).c_str(), 0777);
  }
}

bool unzip_archive(const std::string &zip_path_in, const std::string &dest_dir,
                   int &out_files, std::string &err, bool track_task) {
  out_files = 0;
  mz_zip_archive za{};
  if (!mz_zip_reader_init_file(&za, zip_path_in.c_str(), 0)) {
    err = "Cannot open ZIP archive";
    return false;
  }
  (void)::mkdir(dest_dir.c_str(), 0777);
  const mz_uint num = mz_zip_reader_get_num_files(&za);
  if (track_task) {
    uint64_t tot_b = 0;
    for (mz_uint i = 0; i < num; ++i) {
      mz_zip_archive_file_stat st{};
      if (mz_zip_reader_file_stat(&za, i, &st) && !mz_zip_reader_is_file_a_directory(&za, i))
        tot_b += st.m_uncomp_size;
    }
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.total_bytes = tot_b;
    g_fs_task.total_files = num;
    pthread_mutex_unlock(&g_fs_task.mu);
  }
  bool ok = true;
  for (mz_uint i = 0; i < num; ++i) {
    if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
      err = "Cancelled";
      ok = false;
      break;
    }
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&za, i, &st))
      continue;
    std::string rel = st.m_filename;
    while (!rel.empty() && rel.front() == '/')
      rel.erase(rel.begin());
    if (rel.empty() || rel.find("..") != std::string::npos)
      continue;
    const std::string full =
        (dest_dir == "/" ? "/" : dest_dir + "/") + rel;
    if (mz_zip_reader_is_file_a_directory(&za, i)) {
      mkdirs_for_parent(full + "/x");
      (void)::mkdir(full.c_str(), 0777);
      if (track_task)
        fs_task_add_progress(0, 1);
      continue;
    }
    if (track_task)
      fs_task_set_file(rel);
    mkdirs_for_parent(full);
    if (!mz_zip_reader_extract_to_file(&za, i, full.c_str(), 0)) {
      err = "Extract failed: " + rel;
      ok = false;
      break;
    }
    if (track_task)
      fs_task_add_progress(st.m_uncomp_size, 1);
    out_files++;
  }
  mz_zip_reader_end(&za);
  return ok;
}

bool zip_add_recursive(mz_zip_archive &za, const std::string &src,
                       const std::string &rel_base, bool track_task) {
  if (track_task && g_fs_task.cancel.load(std::memory_order_acquire))
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      const std::string sp = (src == "/" ? "/" : src + "/") + de->d_name;
      const std::string rp = rel_base.empty() ? de->d_name : (rel_base + "/" + de->d_name);
      if (!zip_add_recursive(za, sp, rp, track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  if (track_task)
    fs_task_set_file(rel_base);
  const bool ok = mz_zip_writer_add_file(&za, rel_base.c_str(), src.c_str(), nullptr, 0,
                                         MZ_DEFAULT_COMPRESSION) != 0;
  if (ok && track_task)
    fs_task_add_progress(static_cast<uint64_t>(st.st_size), 1);
  return ok;
}

bool zip_create_archive(const std::string &src, const std::string &dst_zip,
                        std::string &err, bool track_task) {
  mz_zip_archive za{};
  if (!mz_zip_writer_init_file(&za, dst_zip.c_str(), 0)) {
    err = "Cannot create ZIP file";
    return false;
  }
  const size_t sl = src.find_last_of('/');
  const std::string base = sl == std::string::npos ? src : src.substr(sl + 1);
  const bool ok = zip_add_recursive(za, src, base, track_task) &&
                  mz_zip_writer_finalize_archive(&za);
  mz_zip_writer_end(&za);
  if (!ok) {
    (void)::unlink(dst_zip.c_str());
    err = (track_task && g_fs_task.cancel.load(std::memory_order_acquire))
              ? "Cancelled"
              : "ZIP compression failed";
  }
  return ok;
}

void handle_fs_list(int fd, std::string dir_path) {
  if (dir_path.empty())
    dir_path = "/data";
  while (dir_path.size() > 1 && dir_path.back() == '/' &&
         !(dir_path.size() >= 3 && dir_path[dir_path.size() - 2] == ':'))
    dir_path.pop_back();

  struct RootMeta {
    std::string path;
    std::string label;
    uint64_t free_b;
    uint64_t total_b;
  };
  auto append_ntfs_roots = [&](std::vector<RootMeta> &rm) {
    for (const auto &nv : max::daemon::ntfs_mgr::list_volumes()) {
      rm.push_back({nv.id + ":/", "NTFS: " + nv.label, nv.free_bytes, nv.total_bytes});
    }
  };

  if (dir_path.rfind("ntfs", 0) == 0) {
    const size_t colon = dir_path.find(":/");
    if (colon != std::string::npos) {
      const std::string vol_id = dir_path.substr(0, colon);
      const std::string sub = dir_path.substr(colon + 1);
      std::vector<max::daemon::ntfs_mgr::NtfsEntry> nents;
      std::string nerr;
      if (!max::daemon::ntfs_mgr::list_dir(vol_id, sub, nents, nerr)) {
        send_json(fd, 404, "{\"ok\":false,\"message\":\"" + json_escape(nerr) + "\"}");
        return;
      }
      std::vector<RootMeta> rmetas;
      rmetas.push_back({"/data", "/data", 0, 0});
      rmetas.push_back({"/user", "/user", 0, 0});
      append_ntfs_roots(rmetas);
      uint64_t nf = 0, nt = 0;
      for (const auto &nv : max::daemon::ntfs_mgr::list_volumes()) {
        if (nv.id == vol_id) { nf = nv.free_bytes; nt = nv.total_bytes; break; }
      }
      std::string json = "{\"ok\":true,\"path\":\"" + json_escape(dir_path) +
                         "\",\"free_bytes\":" + std::to_string(nf) +
                         ",\"total_bytes\":" + std::to_string(nt) +
                         ",\"roots\":[";
      for (size_t i = 0; i < rmetas.size(); ++i) {
        if (i > 0) json += ",";
        json += "\"" + json_escape(rmetas[i].path) + "\"";
      }
      json += "],\"root_info\":[";
      for (size_t i = 0; i < rmetas.size(); ++i) {
        if (i > 0) json += ",";
        json += "{\"path\":\"" + json_escape(rmetas[i].path) +
                "\",\"label\":\"" + json_escape(rmetas[i].label) +
                "\",\"free_bytes\":" + std::to_string(rmetas[i].free_b) +
                ",\"total_bytes\":" + std::to_string(rmetas[i].total_b) + "}";
      }
      json += "],\"entries\":[";
      for (size_t i = 0; i < nents.size(); ++i) {
        if (i > 0) json += ",";
        json += "{\"name\":\"" + json_escape(nents[i].name) + "\",\"dir\":" +
                (nents[i].is_dir ? "true" : "false") +
                ",\"size\":" + std::to_string(nents[i].size) + "}";
      }
      json += "]}";
      send_json(fd, 200, json);
      return;
    }
  }

  if (!is_safe_abs_path(dir_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }

  DIR *d = ::opendir(dir_path.c_str());
  if (!d) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"Cannot open directory\"}");
    return;
  }

  struct FsItem {
    std::string name;
    bool is_dir;
    uint64_t size;
  };
  std::vector<FsItem> items;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string full =
        (dir_path == "/" ? "/" : dir_path + "/") + de->d_name;
    struct stat st {};
    bool is_dir = (de->d_type == DT_DIR);
    uint64_t sz = 0;
    if (::stat(full.c_str(), &st) == 0) {
      is_dir = S_ISDIR(st.st_mode);
      sz = is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    }
    items.push_back({de->d_name, is_dir, sz});
  }
  ::closedir(d);

  std::sort(items.begin(), items.end(), [](const FsItem &a, const FsItem &b) {
    if (a.is_dir != b.is_dir)
      return a.is_dir > b.is_dir;
    return a.name < b.name;
  });

  uint64_t cur_free = 0, cur_total = 0;
  get_fs_space(dir_path, cur_free, cur_total);

  std::vector<RootMeta> rmetas;
  struct stat st_mnt {};
  const bool has_mnt = (::stat("/mnt", &st_mnt) == 0);
  auto add_root = [&](const std::string &rp, const std::string &lbl) {
    struct stat st {};
    if (::stat(rp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      if (rp.rfind("/mnt/", 0) == 0 && has_mnt && st.st_dev == st_mnt.st_dev)
        return;
      uint64_t fb = 0, tb = 0;
      get_fs_space(rp, fb, tb);
      rmetas.push_back({rp, lbl, fb, tb});
    }
  };
  add_root("/", "/");
  add_root("/data", "/data");
  add_root("/data/MaxHEN", "MaxHEN");
  add_root("/user", "/user");
  for (int i = 0; i <= 7; ++i)
    add_root("/mnt/usb" + std::to_string(i), "USB" + std::to_string(i));
  for (int i = 0; i <= 3; ++i)
    add_root("/mnt/ext" + std::to_string(i), "EXT" + std::to_string(i));
  append_ntfs_roots(rmetas);

  std::string json = "{\"ok\":true,\"path\":\"" + json_escape(dir_path) +
                     "\",\"free_bytes\":" + std::to_string(cur_free) +
                     ",\"total_bytes\":" + std::to_string(cur_total) +
                     ",\"roots\":[";
  for (size_t i = 0; i < rmetas.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "\"" + json_escape(rmetas[i].path) + "\"";
  }
  json += "],\"root_info\":[";
  for (size_t i = 0; i < rmetas.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "{\"path\":\"" + json_escape(rmetas[i].path) +
            "\",\"label\":\"" + json_escape(rmetas[i].label) +
            "\",\"free_bytes\":" + std::to_string(rmetas[i].free_b) +
            ",\"total_bytes\":" + std::to_string(rmetas[i].total_b) + "}";
  }
  json += "],\"entries\":[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "{\"name\":\"" + json_escape(items[i].name) + "\",\"dir\":" +
            (items[i].is_dir ? "true" : "false") +
            ",\"size\":" + std::to_string(items[i].size) + "}";
  }
  json += "]}";
  send_json(fd, 200, json);
}

const char *guess_mime(const std::string &p) {
  auto ends = [&](const char *ext) {
    const size_t el = std::strlen(ext);
    if (p.size() < el)
      return false;
    for (size_t i = 0; i < el; ++i) {
      if (std::tolower(static_cast<unsigned char>(p[p.size() - el + i])) != ext[i])
        return false;
    }
    return true;
  };
  if (ends(".png")) return "image/png";
  if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
  if (ends(".webp")) return "image/webp";
  if (ends(".gif")) return "image/gif";
  if (ends(".bmp")) return "image/bmp";
  if (ends(".svg")) return "image/svg+xml";
  if (ends(".ico")) return "image/x-icon";
  if (ends(".avif")) return "image/avif";
  if (ends(".mp4") || ends(".m4v")) return "video/mp4";
  if (ends(".webm")) return "video/webm";
  if (ends(".mkv")) return "video/x-matroska";
  if (ends(".mov")) return "video/quicktime";
  if (ends(".avi")) return "video/x-msvideo";
  if (ends(".ogv")) return "video/ogg";
  if (ends(".mp3")) return "audio/mpeg";
  if (ends(".wav")) return "audio/wav";
  if (ends(".ogg") || ends(".opus")) return "audio/ogg";
  if (ends(".flac")) return "audio/flac";
  if (ends(".m4a") || ends(".aac")) return "audio/mp4";
  if (ends(".pdf")) return "application/pdf";
  if (ends(".html") || ends(".htm")) return "text/html; charset=utf-8";
  if (ends(".json")) return "application/json; charset=utf-8";
  if (ends(".xml")) return "application/xml; charset=utf-8";
  if (ends(".txt") || ends(".log") || ends(".ini") || ends(".cfg") ||
      ends(".conf") || ends(".sh") || ends(".md") || ends(".yml") ||
      ends(".yaml") || ends(".csv"))
    return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

void handle_fs_download(int fd, const std::string &file_path, bool inline_view = false,
                        const std::string &range_hdr = "") {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
    return;
  }
  const uint64_t total_sz = static_cast<uint64_t>(st.st_size);
  uint64_t r_start = 0;
  uint64_t r_end = total_sz > 0 ? (total_sz - 1) : 0;
  bool is_range = false;
  if (total_sz > 0 && range_hdr.rfind("bytes=", 0) == 0) {
    const std::string spec = range_hdr.substr(6);
    const size_t dash = spec.find('-');
    if (dash != std::string::npos) {
      const std::string s1 = spec.substr(0, dash);
      const std::string s2 = spec.substr(dash + 1);
      if (!s1.empty()) {
        r_start = std::strtoull(s1.c_str(), nullptr, 10);
        r_end = s2.empty() ? (total_sz - 1) : std::strtoull(s2.c_str(), nullptr, 10);
      } else if (!s2.empty()) {
        const uint64_t suf = std::strtoull(s2.c_str(), nullptr, 10);
        r_start = suf >= total_sz ? 0 : (total_sz - suf);
        r_end = total_sz - 1;
      }
      if (r_start <= r_end && r_end < total_sz)
        is_range = true;
    }
  }
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to open file\"}");
    return;
  }
  if (is_range && r_start > 0 && ::lseek(in_fd, static_cast<off_t>(r_start), SEEK_SET) < 0) {
    ::close(in_fd);
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Seek failed\"}");
    return;
  }
  const uint64_t send_len = total_sz == 0 ? 0 : (is_range ? (r_end - r_start + 1) : total_sz);
  const size_t sl = file_path.find_last_of('/');
  const std::string fname =
      sl == std::string::npos ? file_path : file_path.substr(sl + 1);
  char hdr[640];
  int hn = 0;
  if (is_range) {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\n"
        "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
        "Content-Length: %llu\r\nCache-Control: max-age=60\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        guess_mime(file_path), static_cast<unsigned long long>(r_start),
        static_cast<unsigned long long>(r_end), static_cast<unsigned long long>(total_sz),
        static_cast<unsigned long long>(send_len));
  } else if (inline_view) {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\n"
        "Content-Length: %llu\r\nCache-Control: max-age=60\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        guess_mime(file_path), static_cast<unsigned long long>(send_len));
  } else {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
        "Content-Length: %llu\r\nContent-Disposition: attachment; filename=\"%s\"\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        static_cast<unsigned long long>(send_len), fname.c_str());
  }
  if (hn > 0 && !write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
    ::close(in_fd);
    return;
  }

  std::vector<char> buf(kIoBufBytes);
  uint64_t rem = send_len;
  while (rem > 0) {
    const size_t want = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
    const ssize_t n = ::read(in_fd, buf.data(), want);
    if (n <= 0)
      break;
    size_t off = 0;
    while (off < static_cast<size_t>(n)) {
      const ssize_t w = send(fd, buf.data() + off, static_cast<size_t>(n) - off, 0);
      if (w <= 0) {
        ::close(in_fd);
        return;
      }
      off += static_cast<size_t>(w);
    }
    rem -= static_cast<uint64_t>(n);
  }
  ::close(in_fd);
}

inline uint32_t read_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline uint16_t read_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t read_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

bool read_at(int fd, uint64_t offset, void *buf, size_t len) {
  if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0)
    return false;
  size_t got = 0;
  auto *dst = static_cast<uint8_t *>(buf);
  while (got < len) {
    const ssize_t n = ::read(fd, dst + got, len - got);
    if (n <= 0)
      return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

struct SfoFields {
  std::string title;
  std::string title_id;
  std::string category;
  std::string version;
};

void parse_sfo_bytes(const uint8_t *sfo, size_t sfo_sz, SfoFields &out) {
  if (!sfo || sfo_sz < 20u || read_le32(sfo) != 0x46535000u)
    return;
  const uint32_t key_tbl = read_le32(sfo + 8);
  const uint32_t data_tbl = read_le32(sfo + 12);
  const uint32_t cnt = read_le32(sfo + 16);
  std::string app_ver;
  std::string pkg_ver;
  for (uint32_t i = 0; i < cnt; ++i) {
    const size_t idx_off = 20u + static_cast<size_t>(i) * 16u;
    if (idx_off + 16u > sfo_sz)
      break;
    const uint16_t k_off = read_le16(sfo + idx_off);
    const uint16_t fmt = read_le16(sfo + idx_off + 2);
    const uint32_t d_len = read_le32(sfo + idx_off + 4);
    const uint32_t d_off = read_le32(sfo + idx_off + 12);
    const size_t k_abs = static_cast<size_t>(key_tbl) + k_off;
    const size_t d_abs = static_cast<size_t>(data_tbl) + d_off;
    if (k_abs >= sfo_sz || d_abs >= sfo_sz)
      continue;
    size_t k_end = k_abs;
    while (k_end < sfo_sz && sfo[k_end] != 0)
      ++k_end;
    const std::string key(reinterpret_cast<const char *>(sfo + k_abs), k_end - k_abs);
    if (fmt == 0x0204u && d_abs + d_len <= sfo_sz) {
      size_t v_len = d_len;
      while (v_len > 0 && sfo[d_abs + v_len - 1] == 0)
        --v_len;
      const std::string val(reinterpret_cast<const char *>(sfo + d_abs), v_len);
      if (key == "TITLE")
        out.title = val;
      else if (key == "TITLE_ID" && !val.empty())
        out.title_id = val;
      else if (key == "CATEGORY")
        out.category = val;
      else if (key == "APP_VER")
        app_ver = val;
      else if (key == "VERSION")
        pkg_ver = val;
    }
  }
  out.version = !app_ver.empty() ? app_ver : pkg_ver;
}

const char *pkg_entry_name(uint32_t id) {
  switch (id) {
    case 0x1000u: return "param.sfo";
    case 0x1001u: return "playgo-chunk.dat";
    case 0x1002u: return "playgo-chunk.sha";
    case 0x1003u: return "playgo-manifest.xml";
    case 0x1004u: return "pronunciation.xml";
    case 0x1005u: return "pronunciation.sig";
    case 0x1006u: return "pic1.png";
    case 0x1007u: return "pubtoolinfo.dat";
    case 0x1008u: return "app_playgo-chunk.dat";
    case 0x1200u: return "icon0.png";
    case 0x1220u: return "pic0.png";
    case 0x1240u: return "pic1.png";
    case 0x1260u: return "snd0.at9";
    case 0x1280u: return "changeinfo.xml";
    default: return nullptr;
  }
}

struct PkgEntryInfo {
  uint32_t id = 0;
  std::string name;
  uint32_t offset = 0;
  uint32_t size = 0;
};

struct PkgMeta {
  bool valid = false;
  uint64_t file_size = 0;
  std::string content_id;
  std::string title_id;
  std::string title;
  std::string category;
  std::string version;
  bool has_sfo = false;
  uint32_t sfo_off = 0;
  uint32_t sfo_size = 0;
  bool has_icon = false;
  uint32_t icon_off = 0;
  uint32_t icon_size = 0;
  std::vector<PkgEntryInfo> entries;
};

PkgMeta inspect_pkg_file(const std::string &file_path) {
  PkgMeta meta;
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return meta;
  meta.file_size = static_cast<uint64_t>(st.st_size);
  if (meta.file_size < 0x80)
    return meta;

  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0)
    return meta;

  uint8_t hdr[0x80] = {};
  if (!read_at(in_fd, 0, hdr, sizeof(hdr)) || read_be32(hdr) != 0x7F434E54u) {
    ::close(in_fd);
    return meta;
  }
  meta.valid = true;

  const char *cid_ptr = reinterpret_cast<const char *>(hdr + 0x40);
  size_t cid_len = 0;
  while (cid_len < 36 && cid_ptr[cid_len] != '\0')
    ++cid_len;
  meta.content_id.assign(cid_ptr, cid_len);

  const char *tid_ptr = reinterpret_cast<const char *>(hdr + 0x47);
  size_t tid_len = 0;
  while (tid_len < 9 && tid_ptr[tid_len] != '\0')
    ++tid_len;
  meta.title_id.assign(tid_ptr, tid_len);

  const uint32_t entry_count = read_be32(hdr + 0x10);
  const uint32_t table_off = read_be32(hdr + 0x18);
  const uint32_t max_entries = entry_count > 4096u ? 4096u : entry_count;
  if (static_cast<uint64_t>(table_off) + static_cast<uint64_t>(max_entries) * 32ULL <= meta.file_size) {
    std::vector<uint8_t> table(static_cast<size_t>(max_entries) * 32u);
    if (read_at(in_fd, table_off, table.data(), table.size())) {
      for (uint32_t i = 0; i < max_entries; ++i) {
        const uint8_t *e = table.data() + static_cast<size_t>(i) * 32u;
        const uint32_t id = read_be32(e);
        const uint32_t off = read_be32(e + 16);
        const uint32_t sz = read_be32(e + 20);
        if (id == 0x1000u && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size) {
          meta.has_sfo = true;
          meta.sfo_off = off;
          meta.sfo_size = sz;
        } else if (id == 0x1200u && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size) {
          meta.has_icon = true;
          meta.icon_off = off;
          meta.icon_size = sz;
        }
        const char *ename = pkg_entry_name(id);
        if (ename && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size &&
            meta.entries.size() < 32u) {
          meta.entries.push_back({id, ename, off, sz});
        }
      }
    }
  }

  if (meta.has_sfo && meta.sfo_size >= 20u && meta.sfo_size <= 262144u) {
    std::vector<uint8_t> sfo(meta.sfo_size);
    if (read_at(in_fd, meta.sfo_off, sfo.data(), sfo.size())) {
      SfoFields sf{};
      parse_sfo_bytes(sfo.data(), sfo.size(), sf);
      meta.title = sf.title;
      if (!sf.title_id.empty()) meta.title_id = sf.title_id;
      meta.category = sf.category;
      meta.version = sf.version;
    }
  }

  ::close(in_fd);
  return meta;
}

void stream_pkg_range(int fd, const std::string &file_path, uint32_t offset,
                      uint32_t size, const char *ctype,
                      const std::string &attach_name) {
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_response(fd, 500, "Internal Server Error", "text/plain", "Open failed", 11);
    return;
  }
  if (::lseek(in_fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
    ::close(in_fd);
    send_response(fd, 500, "Internal Server Error", "text/plain", "Seek failed", 11);
    return;
  }
  char hdr[512];
  const int hn = attach_name.empty()
      ? std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %u\r\nCache-Control: public, max-age=300\r\n"
            "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
            ctype, size)
      : std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %u\r\nContent-Disposition: attachment; filename=\"%s\"\r\n"
            "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
            ctype, size, attach_name.c_str());
  if (hn <= 0 || !write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
    ::close(in_fd);
    return;
  }
  std::vector<uint8_t> buf(65536);
  uint32_t rem = size;
  while (rem > 0) {
    const size_t to_read = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
    const ssize_t n = ::read(in_fd, buf.data(), to_read);
    if (n <= 0)
      break;
    size_t off = 0;
    while (off < static_cast<size_t>(n)) {
      const ssize_t w = send(fd, buf.data() + off, static_cast<size_t>(n) - off, 0);
      if (w <= 0) {
        ::close(in_fd);
        return;
      }
      off += static_cast<size_t>(w);
    }
    rem -= static_cast<uint32_t>(n);
  }
  ::close(in_fd);
}

void handle_pkg_preview(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Not a valid PS4 PKG\"}");
    return;
  }
  std::string json = "{\"ok\":true";
  json += ",\"title\":\"" + json_escape(m.title) + "\"";
  json += ",\"title_id\":\"" + json_escape(m.title_id) + "\"";
  json += ",\"content_id\":\"" + json_escape(m.content_id) + "\"";
  json += ",\"category\":\"" + json_escape(m.category) + "\"";
  json += ",\"version\":\"" + json_escape(m.version) + "\"";
  json += ",\"size\":" + std::to_string(m.file_size);
  json += ",\"has_icon\":" + std::string(m.has_icon ? "true" : "false");
  json += ",\"entries\":[";
  for (size_t i = 0; i < m.entries.size(); ++i) {
    if (i > 0) json += ",";
    json += "{\"id\":" + std::to_string(m.entries[i].id) +
            ",\"name\":\"" + json_escape(m.entries[i].name) +
            "\",\"size\":" + std::to_string(m.entries[i].size) + "}";
  }
  json += "]}";
  send_json(fd, 200, json);
}

void handle_pkg_icon(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_response(fd, 400, "Bad Request", "text/plain", "Invalid path", 12);
    return;
  }
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid || !m.has_icon || m.icon_size > 16u * 1024u * 1024u) {
    send_response(fd, 404, "Not Found", "text/plain", "No icon", 7);
    return;
  }
  stream_pkg_range(fd, file_path, m.icon_off, m.icon_size, "image/png", "");
}

void handle_pkg_entry(int fd, const std::string &file_path, const std::string &id_str) {
  if (!is_safe_abs_path(file_path) || id_str.empty()) {
    send_response(fd, 400, "Bad Request", "text/plain", "Invalid request", 15);
    return;
  }
  const uint32_t req_id = static_cast<uint32_t>(std::strtoul(id_str.c_str(), nullptr, 0));
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid) {
    send_response(fd, 404, "Not Found", "text/plain", "Invalid PKG", 11);
    return;
  }
  for (const auto &e : m.entries) {
    if (e.id == req_id && e.size <= 32u * 1024u * 1024u) {
      stream_pkg_range(fd, file_path, e.offset, e.size, guess_mime(e.name), e.name);
      return;
    }
  }
  send_response(fd, 404, "Not Found", "text/plain", "Entry not found", 15);
}

void handle_fs_read(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
    return;
  }
  if (static_cast<size_t>(st.st_size) > kMaxTextEditBytes) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"File too large for text editor (max 512 KB)\"}");
    return;
  }
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot open file\"}");
    return;
  }
  std::string content(static_cast<size_t>(st.st_size), '\0');
  size_t off = 0;
  while (off < content.size()) {
    const ssize_t n = ::read(in_fd, content.data() + off, content.size() - off);
    if (n <= 0)
      break;
    off += static_cast<size_t>(n);
  }
  content.resize(off);
  ::close(in_fd);
  send_json(fd, 200, "{\"ok\":true,\"content\":\"" + json_escape(content) + "\"}");
}

bool stream_upload_to_file(int fd, const std::string &req, size_t body_off,
                           uint64_t content_len, const std::string &dest) {
  const int out_fd = ::open(dest.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0)
    return false;
  uint64_t written = 0;
  bool ok = true;
  if (req.size() > body_off) {
    const size_t avail = req.size() - body_off;
    const size_t take = content_len > 0 ? std::min<uint64_t>(avail, content_len) : avail;
    ok = write_all_fd(out_fd, req.data() + body_off, take);
    written += take;
  }
  std::vector<char> io_buf(kIoBufBytes);
  while (ok && (content_len == 0 || written < content_len)) {
    const size_t want = content_len > 0
                            ? static_cast<size_t>(std::min<uint64_t>(io_buf.size(), content_len - written))
                            : io_buf.size();
    const ssize_t n = recv(fd, io_buf.data(), want, 0);
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    ok = write_all_fd(out_fd, io_buf.data(), static_cast<size_t>(n));
    written += static_cast<size_t>(n);
  }
  ::close(out_fd);
  if (!ok || (content_len > 0 && written < content_len)) {
    (void)::unlink(dest.c_str());
    return false;
  }
  return true;
}

bool proxy_http_host(const std::string &host_ip, uint16_t port,
                     const std::string &method,
                     const std::string &path_and_query,
                     const std::string &req_body, int &out_status,
                     std::string &out_body) {
  out_status = 502;
  out_body.clear();
  const int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return false;
  struct timeval tv {3, 0};
  (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in sin {};
  sin.sin_family = AF_INET;
  sin.sin_port = htons(port);
  if (::inet_pton(AF_INET, host_ip.c_str(), &sin.sin_addr) != 1) {
    ::close(s);
    return false;
  }
  if (::connect(s, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) != 0) {
    ::close(s);
    return false;
  }
  std::string req = method + " " + path_and_query + " HTTP/1.0\r\n"
                    "Host: " + host_ip + "\r\nConnection: close\r\n";
  if (!req_body.empty()) {
    req += "Content-Type: application/json\r\nContent-Length: " +
           std::to_string(req_body.size()) + "\r\n";
  }
  req += "\r\n" + req_body;
  size_t off = 0;
  while (off < req.size()) {
    const ssize_t w = ::send(s, req.data() + off, req.size() - off, 0);
    if (w <= 0) {
      ::close(s);
      return false;
    }
    off += static_cast<size_t>(w);
  }
  std::string raw;
  char buf[4096];
  while (raw.size() < 2u * 1024u * 1024u) {
    const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
    if (n <= 0)
      break;
    raw.append(buf, static_cast<size_t>(n));
  }
  ::close(s);
  const size_t sep = raw.find("\r\n\r\n");
  if (sep == std::string::npos)
    return false;
  out_status = 200;
  const size_t sp = raw.find(' ');
  if (sp != std::string::npos && sp + 1 < sep) {
    out_status = std::atoi(raw.c_str() + sp + 1);
    if (out_status <= 0)
      out_status = 200;
  }
  out_body = raw.substr(sep + 4);
  return true;
}

bool proxy_local_http(uint16_t port, const std::string &method,
                      const std::string &path_and_query,
                      const std::string &req_body, int &out_status,
                      std::string &out_body) {
  return proxy_http_host("127.0.0.1", port, method, path_and_query, req_body,
                         out_status, out_body);
}

struct DlQueueItem {
  uint64_t id = 0;
  std::string url;
  std::string name;
  std::string dest;
  std::string status = "queued"; // queued, downloading, installing, done, error, cancelled
  std::string error;
  bool auto_install = true;
  bool delete_after = false;
  bool cancelled = false;
};

std::mutex g_dlq_mu;
std::vector<DlQueueItem> g_dlq;
uint64_t g_dlq_next_id = 1;
bool g_dlq_worker_running = false;

void *dlq_worker(void *) {
  for (;;) {
    DlQueueItem cur{};
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      bool found = false;
      for (auto &it : g_dlq) {
        if (it.status == "queued" && !it.cancelled) {
          it.status = "downloading";
          cur = it;
          found = true;
          break;
        }
      }
      if (!found) {
        g_dlq_worker_running = false;
        maybe_trigger_post_task_power();
        return nullptr;
      }
    }
    (void)::mkdir(kPkgStageDir, 0777);
    std::string err;
    const bool ok = download_http_pkg(cur.url, cur.dest, err, false);
    bool was_cancelled = false;
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) {
          was_cancelled = it.cancelled;
          break;
        }
      }
    }
    if (was_cancelled) {
      (void)::unlink(cur.dest.c_str());
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) { it.status = "cancelled"; break; }
      }
      continue;
    }
    if (!ok) {
      (void)::unlink(cur.dest.c_str());
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) {
          it.status = "error";
          it.error = err.empty() ? "Download failed" : err;
          break;
        }
      }
      continue;
    }
    bool installed_ok = true;
    if (cur.auto_install && cur.dest.size() >= 4 &&
        strcasecmp(cur.dest.c_str() + cur.dest.size() - 4, ".pkg") == 0) {
      {
        std::lock_guard<std::mutex> lock(g_dlq_mu);
        for (auto &it : g_dlq) {
          if (it.id == cur.id) { it.status = "installing"; break; }
        }
      }
      installed_ok = plugin_ui_bridge::install_pkg(cur.dest);
      if (installed_ok && cur.delete_after)
        (void)::unlink(cur.dest.c_str());
    }
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    for (auto &it : g_dlq) {
      if (it.id == cur.id) {
        it.status = installed_ok ? "done" : "error";
        if (!installed_ok) it.error = "ShellUI install failed";
        break;
      }
    }
  }
}

void ensure_dlq_worker_locked() {
  if (g_dlq_worker_running)
    return;
  g_dlq_worker_running = true;
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, dlq_worker, nullptr) != 0)
    g_dlq_worker_running = false;
  pthread_attr_destroy(&attr);
}

void handle_system_diag_zip(int fd) {
  static std::atomic<uint64_t> g_diag_seq{0};
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  const std::string zip_path = "/data/MaxHEN/tmp/maxhen_diag_" +
                               std::to_string(g_diag_seq.fetch_add(1, std::memory_order_relaxed)) + ".zip";
  (void)::unlink(zip_path.c_str());

  mz_zip_archive za{};
  if (!mz_zip_writer_init_file(&za, zip_path.c_str(), 0)) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot init diag zip\"}");
    return;
  }

  int cpu_t = 0, soc_t = 0;
  (void)sceKernelGetCpuTemperature(&cpu_t);
  (void)sceKernelGetSocSensorTemperature(0, &soc_t);
  struct statvfs sv_data {}, sv_user {}, sv_usb {};
  const uint64_t df = (::statvfs("/data", &sv_data) == 0) ? static_cast<uint64_t>(sv_data.f_bavail) * sv_data.f_frsize : 0;
  const uint64_t uf = (::statvfs("/user", &sv_user) == 0) ? static_cast<uint64_t>(sv_user.f_bavail) * sv_user.f_frsize : 0;
  const uint64_t usbf = (::statvfs("/mnt/usb0", &sv_usb) == 0) ? static_cast<uint64_t>(sv_usb.f_bavail) * sv_usb.f_frsize : 0;
  std::string gtid;
  int gappid = 0;
  const bool has_game = get_running_app_tid(gtid, gappid);
  std::string summary = std::string("MaxHEN Diagnostics\nVersion: ") + MAXHEN_VERSION +
                        "\nCPU Temp: " + std::to_string(cpu_t) + " C\n" +
                        "SoC Temp: " + std::to_string(soc_t) + " C\n" +
                        "Game TID: " + (has_game ? gtid : "none") + "\n" +
                        "Game PID: " + std::to_string(has_game ? get_game_pid() : -1) + "\n" +
                        "ps4mount(:8770): " + (is_port_open_local(8770) ? "online" : "offline") + "\n" +
                        "/data free: " + std::to_string(df) + "\n" +
                        "/user free: " + std::to_string(uf) + "\n" +
                        "/mnt/usb0 free: " + std::to_string(usbf) + "\n";
  (void)mz_zip_writer_add_mem(&za, "summary.txt", summary.data(), summary.size(), MZ_DEFAULT_COMPRESSION);

  const char *single_files[] = {"/data/MaxHEN/config.ini", "/data/MaxHEN/daemon.log", "/data/MaxHEN/shellui.log"};
  for (const char *fp : single_files) {
    struct stat st {};
    if (::stat(fp, &st) == 0 && S_ISREG(st.st_mode)) {
      const char *base = std::strrchr(fp, '/');
      (void)mz_zip_writer_add_file(&za, base ? base + 1 : fp, fp, nullptr, 0, MZ_DEFAULT_COMPRESSION);
    }
  }
  const bool ok = mz_zip_writer_finalize_archive(&za);
  mz_zip_writer_end(&za);
  if (!ok) {
    (void)::unlink(zip_path.c_str());
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to finalize diag zip\"}");
    return;
  }
  handle_fs_download(fd, zip_path, false);
  (void)::unlink(zip_path.c_str());
}

std::mutex g_np_mu;
std::string g_np_title;
std::string g_np_artist;
std::string g_np_album;
std::string g_np_cover;

void write_now_playing_locked() {
  if (FILE *fp = std::fopen("/data/MaxHEN/now_playing.txt.tmp", "w")) {
    std::fprintf(fp, "%s\n%s\n%s\n%s\n", g_np_title.c_str(),
                 g_np_artist.c_str(), g_np_album.c_str(), g_np_cover.c_str());
    std::fclose(fp);
    (void)::chmod("/data/MaxHEN/now_playing.txt.tmp", 0666);
    (void)::rename("/data/MaxHEN/now_playing.txt.tmp",
                   "/data/MaxHEN/now_playing.txt");
  }
}

void now_playing_set_meta(const std::string &title, const std::string &artist,
                          const std::string &album) {
  std::lock_guard<std::mutex> lk(g_np_mu);
  g_np_title = title;
  g_np_artist = artist;
  g_np_album = album;
  write_now_playing_locked();
}

void now_playing_set_cover(const std::vector<uint8_t> &img) {
  std::lock_guard<std::mutex> lk(g_np_mu);
  static uint32_t g_cover_seq = 0;
  (void)::unlink("/data/MaxHEN/now_playing_cover.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover.jpg");
  (void)::unlink("/data/MaxHEN/now_playing_cover_0.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover_0.jpg");
  (void)::unlink("/data/MaxHEN/now_playing_cover_1.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover_1.jpg");
  g_np_cover.clear();
  if (img.size() >= 8) {
    const bool is_png = (img[0] == 0x89 && img[1] == 0x50 && img[2] == 0x4E &&
                         img[3] == 0x47);
    const unsigned slot = (g_cover_seq++) & 1u;
    char dest[128]{};
    std::snprintf(dest, sizeof(dest), "/data/MaxHEN/now_playing_cover_%u.%s",
                  slot, is_png ? "png" : "jpg");
    const int cfd = ::open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (cfd >= 0) {
      size_t off = 0;
      while (off < img.size()) {
        const ssize_t w = ::write(cfd, img.data() + off, img.size() - off);
        if (w <= 0)
          break;
        off += static_cast<size_t>(w);
      }
      ::close(cfd);
      if (off == img.size()) {
        (void)::chmod(dest, 0666);
        g_np_cover = std::string("/user") + dest;
      }
    }
  }
  if (!g_np_title.empty() || !g_np_cover.empty())
    write_now_playing_locked();
}

void now_playing_clear() {
  std::lock_guard<std::mutex> lk(g_np_mu);
  g_np_title.clear();
  g_np_artist.clear();
  g_np_album.clear();
  g_np_cover.clear();
  (void)::unlink("/data/MaxHEN/now_playing.txt");
  (void)::unlink("/data/MaxHEN/now_playing_cover.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover.jpg");
}

void handle_client(int fd) {
  std::string req;
  req.reserve(2048);
  char tmp[4096];
  size_t hdr_end = std::string::npos;
  while (req.size() < kMaxHeaderBytes) {
    const ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
    if (n <= 0)
      return;
    req.append(tmp, static_cast<size_t>(n));
    hdr_end = req.find("\r\n\r\n");
    if (hdr_end != std::string::npos)
      break;
  }
  if (hdr_end == std::string::npos)
    return;

  const std::string_view hdr_view(req.data(), hdr_end);
  const size_t line_end = hdr_view.find("\r\n");
  if (line_end == std::string_view::npos)
    return;
  const std::string_view req_line = hdr_view.substr(0, line_end);
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 = sp1 == std::string_view::npos ? sp1 : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos)
    return;
  const std::string_view method = req_line.substr(0, sp1);
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const size_t qm = target.find('?');
  const std::string_view path =
      qm == std::string_view::npos ? target : target.substr(0, qm);
  const std::string_view query =
      qm == std::string_view::npos ? std::string_view() : target.substr(qm + 1);

  uint64_t content_len = 0;
  size_t cl_pos = hdr_view.find("Content-Length:");
  if (cl_pos == std::string_view::npos)
    cl_pos = hdr_view.find("content-length:");
  if (cl_pos != std::string_view::npos) {
    content_len = std::strtoull(hdr_view.data() + cl_pos + 15, nullptr, 10);
  }
  const size_t body_off = hdr_end + 4;

  if (method == "GET" && path == "/manifest.json") {
    send_json(fd, 200,
              "{\"name\":\"MaxHEN Studio\",\"short_name\":\"MaxHEN\","
              "\"start_url\":\"/\",\"display\":\"standalone\","
              "\"background_color\":\"#070b14\",\"theme_color\":\"#38bdf8\","
              "\"icons\":[{\"src\":\"/icon.png\",\"sizes\":\"192x192\",\"type\":\"image/png\"}]}");
    return;
  }
  if (method == "GET" && path == "/api/qr.png") {
    struct stat qst {};
    if (::stat("/data/MaxHEN/webui_qr.png", &qst) != 0) {
      char ip[64] = {};
      if (max_net_get_ip_address(ip, sizeof(ip)) == 0 && ip[0]) {
        (void)::mkdir("/data/MaxHEN", 0777);
        (void)max::daemon::webui_qr::generate_qr_png(
            std::string("http://") + ip + ":9080/", "/data/MaxHEN/webui_qr.png");
      }
    }
    handle_fs_download(fd, "/data/MaxHEN/webui_qr.png", true, "");
    return;
  }
  if (method == "GET" && path == "/api/screen/latest") {
    std::string newest_path;
    time_t newest_mtime = 0;
    auto scan_latest = [&](auto &self, const std::string &dir, int depth) -> void {
      if (depth > 3)
        return;
      DIR *d = ::opendir(dir.c_str());
      if (!d)
        return;
      while (const dirent *de = ::readdir(d)) {
        if (de->d_name[0] == '.')
          continue;
        const std::string p = dir + "/" + de->d_name;
        struct stat fst {};
        if (::stat(p.c_str(), &fst) != 0)
          continue;
        if (S_ISDIR(fst.st_mode)) {
          self(self, p, depth + 1);
        } else if (S_ISREG(fst.st_mode)) {
          const std::string nm(de->d_name);
          const bool is_img =
              (nm.size() > 4 &&
               (nm.rfind(".jpg") == nm.size() - 4 ||
                nm.rfind(".png") == nm.size() - 4 ||
                nm.rfind(".JPG") == nm.size() - 4 ||
                nm.rfind(".PNG") == nm.size() - 4));
          if (is_img && fst.st_mtime >= newest_mtime) {
            newest_mtime = fst.st_mtime;
            newest_path = p;
          }
        }
      }
      ::closedir(d);
    };
    scan_latest(scan_latest, "/user/av_contents/photo", 0);
    if (newest_path.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No capture found\"}");
      return;
    }
    handle_fs_download(fd, newest_path, true, "");
    return;
  }
  if (method == "GET" && path == "/icon.png") {
    handle_fs_download(fd, "/data/MaxHEN/maxhen.png", true, "");
    return;
  }
  if (method == "GET" && path == "/api/playtime") {
    send_json(fd, 200, max::daemon::game_profiles::get_playtime_json());
    return;
  }
  if (method == "GET" && path == "/api/profiles") {
    const std::string tid = query_param(query, "tid");
    send_json(fd, 200, max::daemon::game_profiles::get_profile_json(tid));
    return;
  }
  if (method == "GET" && path == "/api/hero-theme") {
    std::string accent = "cyan";
    if (FILE *fp = std::fopen("/data/MaxHEN/hero_theme.cfg", "r")) {
      char buf[128];
      while (std::fgets(buf, sizeof(buf), fp)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
          line.pop_back();
        if (line.rfind("accent=", 0) == 0)
          accent = line.substr(7);
      }
      std::fclose(fp);
    }
    send_json(fd, 200, "{\"ok\":true,\"accent\":\"" + json_escape(accent) + "\"}");
    return;
  }
  if (method == "GET" && path == "/") {
    const size_t head_len = sizeof(kIndexHtmlHead) - 1;
    const size_t body2_len = sizeof(kIndexHtmlBody2) - 1;
    const size_t script_len = sizeof(kIndexHtmlScript) - 1;
    const size_t script1b_len = sizeof(kIndexHtmlScript1b) - 1;
    const size_t script2_len = sizeof(kIndexHtmlScript2) - 1;
    const size_t script3_len = sizeof(kIndexHtmlScript3) - 1;
    const size_t script4_len = sizeof(kIndexHtmlScript4) - 1;
    char hdr[512];
    const int n = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n"
        "Access-Control-Allow-Origin: *\r\n\r\n",
        head_len + body2_len + script_len + script1b_len + script2_len + script3_len + script4_len);
    if (n > 0) {
      (void)send(fd, hdr, static_cast<size_t>(n), 0);
    }
    auto send_chunk = [fd](const char *buf, size_t len) {
      size_t off = 0;
      while (off < len) {
        const ssize_t w = send(fd, buf + off, len - off, 0);
        if (w <= 0)
          return false;
        off += static_cast<size_t>(w);
      }
      return true;
    };
    if (send_chunk(kIndexHtmlHead, head_len) &&
        send_chunk(kIndexHtmlBody2, body2_len) &&
        send_chunk(kIndexHtmlScript, script_len) &&
        send_chunk(kIndexHtmlScript1b, script1b_len) &&
        send_chunk(kIndexHtmlScript2, script2_len) &&
        send_chunk(kIndexHtmlScript3, script3_len)) {
      (void)send_chunk(kIndexHtmlScript4, script4_len);
    }
    return;
  }
  if (method == "GET" && path == "/api/info") {
    handle_info(fd);
    return;
  }
  if (method == "GET" && path == "/api/audio/status") {
    const auto st = max::daemon::remote_audio::status();
    std::string j = "{\"ok\":true,\"ready\":";
    j += st.ready ? "true" : "false";
    j += ",\"playing\":";
    j += st.playing ? "true" : "false";
    j += ",\"paused\":";
    j += st.paused ? "true" : "false";
    j += ",\"gen\":" + std::to_string(st.gen);
    j += ",\"buffered_ms\":" + std::to_string(st.buffered_ms);
    j += ",\"played_ms\":" + std::to_string(st.played_ms);
    j += ",\"volume\":" + std::to_string(st.volume);
    j += ",\"title\":\"" + json_escape(st.title) + "\"";
    j += ",\"error\":\"" + json_escape(st.error) + "\"";
    j += ",\"port\":\"" + json_escape(st.port_info) + "\"}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "GET" && path == "/api/fs/stat_size") {
    std::string dir = query_param(query, "dir");
    const std::string rel = query_param(query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(fd, 400, "{\"ok\":false,\"size\":0}");
      return;
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    struct stat st {};
    const uint64_t sz =
        (::stat(dest.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            ? static_cast<uint64_t>(st.st_size)
            : 0;
    send_json(fd, 200, "{\"ok\":true,\"size\":" + std::to_string(sz) + "}");
    return;
  }
  if (method == "GET" && path == "/api/fs/list") {
    handle_fs_list(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/fs/download") {
    std::string range_hdr;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      if (ve != std::string_view::npos)
        range_hdr.assign(hdr_view.data() + vs, ve - vs);
    }
    handle_fs_download(fd, query_param(query, "path"), query_param(query, "inline") == "1", range_hdr);
    return;
  }
  if (method == "GET" && path == "/api/pkg/preview") {
    handle_pkg_preview(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/pkg/icon") {
    handle_pkg_icon(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/pkg/entry") {
    handle_pkg_entry(fd, query_param(query, "path"), query_param(query, "id"));
    return;
  }
  if (method == "GET" && path == "/api/games/list") {
    std::vector<std::string> tids;
    DIR *d = ::opendir("/user/appmeta");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() == 9 && (n.rfind("CUSA", 0) == 0 || n.rfind("PPSA", 0) == 0))
          tids.push_back(n);
      }
      ::closedir(d);
    }
    std::sort(tids.begin(), tids.end());
    std::string rtid;
    int rappid = 0;
    (void)get_running_app_tid(rtid, rappid);
    std::string json = "{\"ok\":true,\"runningTid\":\"" + json_escape(rtid) + "\",\"games\":[";
    for (size_t i = 0; i < tids.size(); ++i) {
      if (i > 0)
        json += ",";
      const std::string &tid = tids[i];
      const std::string icon = "/user/appmeta/" + tid + "/icon0.png";
      const bool has_icon = path_exists(icon);
      std::string g_title, g_ver;
      const std::string sfo_path = "/user/appmeta/" + tid + "/param.sfo";
      const std::string jsn_path = "/user/appmeta/" + tid + "/param.json";
      struct stat st {};
      if (::stat(sfo_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          st.st_size >= 20 && st.st_size <= 262144) {
        const int sfd = ::open(sfo_path.c_str(), O_RDONLY);
        if (sfd >= 0) {
          std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
          if (read_at(sfd, 0, buf.data(), buf.size())) {
            SfoFields sf{};
            parse_sfo_bytes(buf.data(), buf.size(), sf);
            g_title = sf.title;
            g_ver = sf.version;
          }
          ::close(sfd);
        }
      } else if (::stat(jsn_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_size > 0 && st.st_size <= 262144) {
        const int jfd = ::open(jsn_path.c_str(), O_RDONLY);
        if (jfd >= 0) {
          std::string raw(static_cast<size_t>(st.st_size), '\0');
          if (read_at(jfd, 0, raw.data(), raw.size())) {
            cJSON *root = cJSON_Parse(raw.c_str());
            if (root) {
              const cJSON *loc = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
              if (loc && cJSON_IsObject(loc)) {
                const cJSON *en = nullptr;
                const cJSON *def_lang = cJSON_GetObjectItemCaseSensitive(loc, "defaultLanguage");
                if (def_lang && cJSON_IsString(def_lang) && def_lang->valuestring &&
                    def_lang->valuestring[0]) {
                  en = cJSON_GetObjectItemCaseSensitive(loc, def_lang->valuestring);
                }
                if (!en)
                  en = cJSON_GetObjectItemCaseSensitive(loc, "en-US");
                if (!en) {
                  for (cJSON *ch = loc->child; ch; ch = ch->next) {
                    if (cJSON_IsObject(ch) && cJSON_GetObjectItemCaseSensitive(ch, "titleName")) {
                      en = ch;
                      break;
                    }
                  }
                }
                if (en) {
                  const cJSON *tn = cJSON_GetObjectItemCaseSensitive(en, "titleName");
                  if (tn && cJSON_IsString(tn) && tn->valuestring)
                    g_title = tn->valuestring;
                }
              }
              const cJSON *cv = cJSON_GetObjectItemCaseSensitive(root, "contentVersion");
              if (cv && cJSON_IsString(cv) && cv->valuestring)
                g_ver = cv->valuestring;
              cJSON_Delete(root);
            }
          }
          ::close(jfd);
        }
      }
      json += "{\"tid\":\"" + tid + "\",\"title\":\"" + json_escape(g_title) +
              "\",\"ver\":\"" + json_escape(g_ver) + "\",\"isPs4\":" +
              (tid.rfind("CUSA", 0) == 0 ? "true" : "false") +
              ",\"hasIcon\":" + (has_icon ? "true" : "false") + "}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/config/raw") {
    handle_fs_read(fd, "/data/MaxHEN/config.ini");
    return;
  }
  if (method == "GET" && path == "/api/fs/read") {
    handle_fs_read(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/fs/info") {
    const std::string fpath = query_param(query, "path");
    const bool want_sha = query_param(query, "sha256") == "1";
    if (!is_safe_abs_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    struct stat st {};
    if (::lstat(fpath.c_str(), &st) != 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Not found\"}");
      return;
    }
    const bool is_dir = S_ISDIR(st.st_mode);
    uint64_t sz = is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    uint64_t files = is_dir ? 0 : 1;
    if (is_dir)
      scan_size_recursive(fpath, sz, files);
    std::string sha;
    if (want_sha && !is_dir)
      (void)sha256_file_hex(fpath, sha);
    char mode_buf[16];
    std::snprintf(mode_buf, sizeof(mode_buf), "%04o",
                  static_cast<unsigned>(st.st_mode & 07777));
    std::string json = "{\"ok\":true,\"path\":\"" + json_escape(fpath) +
                       "\",\"dir\":" + (is_dir ? "true" : "false") +
                       ",\"size\":" + std::to_string(sz) +
                       ",\"files\":" + std::to_string(files) +
                       ",\"mtime\":" + std::to_string(static_cast<long long>(st.st_mtime)) +
                       ",\"mode\":\"" + mode_buf +
                       "\",\"sha256\":\"" + sha + "\"}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/logs/list") {
    std::vector<std::string> logs;
    const char *dirs[] = {"/data/MaxHEN/logs", "/data/MaxHEN"};
    for (const char *ld : dirs) {
      DIR *d = ::opendir(ld);
      if (!d)
        continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() > 4 && n.rfind(".log") == n.size() - 4)
          logs.push_back(std::string(ld) + "/" + n);
      }
      ::closedir(d);
    }
    std::sort(logs.begin(), logs.end());
    std::string json = "{\"ok\":true,\"logs\":[";
    for (size_t i = 0; i < logs.size(); ++i) {
      if (i > 0)
        json += ",";
      struct stat st {};
      const uint64_t sz =
          (::stat(logs[i].c_str(), &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
      json += "{\"path\":\"" + json_escape(logs[i]) + "\",\"size\":" + std::to_string(sz) + "}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/logs/tail") {
    const std::string lpath = query_param(query, "path");
    if (!is_safe_abs_path(lpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const int lfd = ::open(lpath.c_str(), O_RDONLY);
    if (lfd < 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Cannot open log\"}");
      return;
    }
    struct stat st {};
    uint64_t sz = (::fstat(lfd, &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
    const uint64_t want = 65536;
    if (sz > want)
      (void)::lseek(lfd, static_cast<off_t>(sz - want), SEEK_SET);
    std::string content;
    char lbuf[8192];
    for (;;) {
      const ssize_t n = ::read(lfd, lbuf, sizeof(lbuf));
      if (n <= 0)
        break;
      content.append(lbuf, static_cast<size_t>(n));
      if (content.size() >= want)
        break;
    }
    ::close(lfd);
    send_json(fd, 200,
              "{\"ok\":true,\"size\":" + std::to_string(sz) +
                  ",\"content\":\"" + json_escape(content) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/cheats/list") {
    std::string files_json = "[";
    bool ffirst = true;
    DIR *cd = ::opendir("/data/MaxHEN/cheats");
    if (cd) {
      struct dirent *cde = nullptr;
      while ((cde = ::readdir(cd)) != nullptr) {
        if (cde->d_name[0] == '.') continue;
        const std::string fp = std::string("/data/MaxHEN/cheats/") + cde->d_name;
        struct stat st {};
        if (::stat(fp.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!ffirst) files_json += ",";
        ffirst = false;
        files_json += "{\"name\":\"" + json_escape(cde->d_name) +
                      "\",\"path\":\"" + json_escape(fp) +
                      "\",\"size\":" + std::to_string(static_cast<uint64_t>(st.st_size)) + "}";
      }
      ::closedir(cd);
    }
    files_json += "]";
    std::string tid;
    int app_id = 0;
    if (!get_running_app_tid(tid, app_id)) {
      send_json(fd, 200, "{\"ok\":true,\"running\":false,\"files\":" + files_json + "}");
      return;
    }
    const int pid = get_game_pid();
    std::string cheats_json = "{}", patches_json = "{}";
    auto &ipc = IPC_Client::get_instance(true);
    (void)ipc.get_game_cheats(tid, cheats_json, "runtime", pid, app_id);
    (void)ipc.get_game_patches(tid, patches_json, "runtime", pid, app_id);
    if (cheats_json.empty())
      cheats_json = "{}";
    if (patches_json.empty())
      patches_json = "{}";
    send_json(fd, 200,
              "{\"ok\":true,\"running\":true,\"tid\":\"" + json_escape(tid) +
                  "\",\"pid\":" + std::to_string(pid) + ",\"appid\":" +
                  std::to_string(app_id) + ",\"cheats\":" + cheats_json +
                  ",\"patches\":" + patches_json + ",\"files\":" + files_json + "}");
    return;
  }
  if (method == "GET" && path == "/api/tools/status") {
    const auto plugins = max::daemon::plugins::inventory();
    std::vector<std::string> payloads;
    const char *pdirs[] = {"/data/MaxHEN/payloads", "/data/payloads"};
    auto scan_payload_dir = [&](const std::string &dir_path) {
      DIR *d = ::opendir(dir_path.c_str());
      if (!d)
        return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() > 4 &&
            (n.rfind(".elf") == n.size() - 4 || n.rfind(".bin") == n.size() - 4))
          payloads.push_back(dir_path + "/" + n);
      }
      ::closedir(d);
    };
    for (const char *pd : pdirs)
      scan_payload_dir(pd);
    for (const char *kind : {"repo", "local"}) {
      const std::string root = std::string("/data/pldmgr/payloads/") + kind;
      DIR *kd = ::opendir(root.c_str());
      if (!kd)
        continue;
      struct dirent *kde = nullptr;
      while ((kde = ::readdir(kd)) != nullptr) {
        const std::string slot = kde->d_name;
        if (slot.empty() || slot[0] == '.')
          continue;
        scan_payload_dir(root + "/" + slot);
      }
      ::closedir(kd);
    }
    std::sort(payloads.begin(), payloads.end());
    payloads.erase(std::unique(payloads.begin(), payloads.end()), payloads.end());
    std::string json = "{\"ok\":true,\"plugins\":[";
    for (size_t i = 0; i < plugins.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(plugins[i].descriptor.plugin_id) +
              "\",\"name\":\"" + json_escape(plugins[i].descriptor.name) +
              "\",\"running\":" + (plugins[i].running() ? "true" : "false") +
              ",\"enabled\":" + (plugins[i].auto_start() ? "true" : "false") + "}";
    }
    json += "],\"payloads\":[";
    for (size_t i = 0; i < payloads.size(); ++i) {
      if (i > 0)
        json += ",";
      const size_t sl = payloads[i].find_last_of('/');
      const std::string nm = sl == std::string::npos ? payloads[i] : payloads[i].substr(sl + 1);
      json += "{\"path\":\"" + json_escape(payloads[i]) + "\",\"name\":\"" + json_escape(nm) + "\"}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/audio/push") {
    const uint64_t gen = std::strtoull(query_param(query, "gen").c_str(), nullptr, 10);
    if (content_len == 0 || content_len > 2ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid PCM size\"}");
      return;
    }
    std::vector<uint8_t> pcm(static_cast<size_t>(content_len));
    size_t got = 0;
    if (req.size() > body_off) {
      got = std::min<size_t>(req.size() - body_off, pcm.size());
      std::memcpy(pcm.data(), req.data() + body_off, got);
    }
    while (got < pcm.size()) {
      const ssize_t n = recv(fd, pcm.data() + got, pcm.size() - got, 0);
      if (n <= 0)
        break;
      got += static_cast<size_t>(n);
    }
    const bool ok = (got == pcm.size()) &&
                    max::daemon::remote_audio::push_pcm(gen, pcm.data(), pcm.size());
    send_json(fd, 200, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/audio/cover") {
    constexpr size_t kMaxCoverBytes = 2u * 1024u * 1024u;
    if (content_len > kMaxCoverBytes) {
      send_json(fd, 413, "{\"ok\":false,\"error\":\"Cover too large\"}");
      return;
    }
    std::vector<uint8_t> img(static_cast<size_t>(content_len));
    size_t got = 0;
    if (req.size() > body_off) {
      got = std::min<size_t>(req.size() - body_off, img.size());
      std::memcpy(img.data(), req.data() + body_off, got);
    }
    while (got < img.size()) {
      const ssize_t n = recv(fd, img.data() + got, img.size() - got, 0);
      if (n <= 0)
        break;
      got += static_cast<size_t>(n);
    }
    if (got != img.size()) {
      send_json(fd, 400, "{\"ok\":false}");
      return;
    }
    now_playing_set_cover(img);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/upload_chunk") {
    std::string dir = query_param(query, "dir");
    const std::string rel = query_param(query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const uint64_t offset =
        std::strtoull(query_param(query, "offset").c_str(), nullptr, 10);
    const uint64_t total =
        std::strtoull(query_param(query, "total").c_str(), nullptr, 10);
    if (offset == 0 && total > 0) {
      struct statvfs sv {};
      if (::statvfs(dir.c_str(), &sv) == 0) {
        const uint64_t avail =
            static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
        if (avail < total) {
          send_json(fd, 507,
                    "{\"ok\":false,\"message\":\"Insufficient storage space on target drive\"}");
          return;
        }
      }
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    for (size_t i = dir.size() + 1; i < dest.size(); ++i) {
      if (dest[i] == '/')
        (void)::mkdir(dest.substr(0, i).c_str(), 0777);
    }
    const int ufd = ::open(dest.c_str(), O_RDWR | O_CREAT, 0666);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to open target file\"}");
      return;
    }
    if (::lseek(ufd, static_cast<off_t>(offset), SEEK_SET) < 0) {
      ::close(ufd);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Seek failed\"}");
      return;
    }
    uint64_t got = 0;
    if (req.size() > body_off) {
      const size_t avail = std::min<size_t>(req.size() - body_off, content_len);
      if (!write_all_fd(ufd, req.data() + body_off, avail)) {
        ::close(ufd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Write failed\"}");
        return;
      }
      got += avail;
    }
    std::vector<char> buf(kIoBufBytes);
    while (got < content_len) {
      const size_t want = static_cast<size_t>(
          std::min<uint64_t>(buf.size(), content_len - got));
      const ssize_t n = recv(fd, buf.data(), want, 0);
      if (n <= 0 || !write_all_fd(ufd, buf.data(), static_cast<size_t>(n))) {
        ::close(ufd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Chunk stream failed\"}");
        return;
      }
      got += static_cast<uint64_t>(n);
    }
    ::close(ufd);
    send_json(fd, 200, "{\"ok\":true,\"written\":" + std::to_string(got) + "}");
    return;
  }
  if (method == "POST" && path == "/api/fs/upload") {
    std::string dir = query_param(query, "dir");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    const std::string name = sanitize_file_name(query_param(query, "name"));
    if (!is_safe_abs_path(dir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid directory\"}");
      return;
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + name;
    if (!stream_upload_to_file(fd, req, body_off, content_len, dest)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Upload failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Uploaded " + json_escape(name) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/speedtest_ul") {
    if (content_len == 0 || content_len > 64ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid upload size\"}");
      return;
    }
    uint64_t got = 0;
    if (req.size() > body_off) {
      const size_t avail = req.size() - body_off;
      got += std::min<uint64_t>(avail, content_len);
    }
    std::vector<char> discard(kIoBufBytes);
    while (got < content_len) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(discard.size(), content_len - got));
      const ssize_t n = recv(fd, discard.data(), want, 0);
      if (n <= 0) break;
      got += static_cast<uint64_t>(n);
    }
    send_json(fd, 200, "{\"ok\":true,\"bytes\":" + std::to_string(got) + "}");
    return;
  }
  if (method == "POST" && path == "/api/games/set_art") {
    const std::string tid = query_param(query, "tid");
    const std::string kind = query_param(query, "kind");
    if (!is_valid_tid(tid) || (kind != "icon0" && kind != "pic1")) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid tid or kind\"}");
      return;
    }
    if (content_len == 0 || content_len > 16ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid image size (1 B - 16 MB)\"}");
      return;
    }
    const std::string dir = "/user/appmeta/" + tid;
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game appmeta not found\"}");
      return;
    }
    const std::string dst = dir + "/" + kind + ".png";
    const std::string bak = dst + ".bak";
    if (::stat(dst.c_str(), &st) == 0 && ::stat(bak.c_str(), &st) != 0) {
      (void)copy_recursive(dst, bak, false, false);
    }
    if (!stream_upload_to_file(fd, req, body_off, content_len, dst)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to save art\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Updated " + kind + ".png\"}");
    return;
  }
  if (method == "POST" && path == "/api/upload") {
    const std::string name = sanitize_pkg_name(query_param(query, "name"));
    const bool do_install = query_param(query, "install") != "0";
    std::string target_dir = query_param(query, "dir");
    while (target_dir.size() > 1 && target_dir.back() == '/')
      target_dir.pop_back();
    if (target_dir.empty() || !is_safe_abs_path(target_dir))
      target_dir = kPkgStageDir;
    if (target_dir == kPkgStageDir)
      (void)mkdir(kPkgStageDir, 0777);
    if (content_len > 0) {
      struct statvfs sv {};
      if (statvfs(target_dir.c_str(), &sv) == 0) {
        const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
        if (content_len > avail) {
          send_json(fd, 507, "{\"ok\":false,\"message\":\"Not enough free space in target drive\"}");
          return;
        }
      }
    }
    const std::string dest = (target_dir == "/" ? "/" : target_dir + "/") + name;
    if (!stream_upload_to_file(fd, req, body_off, content_len, dest)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Upload incomplete\"}");
      return;
    }
    bool installed = false;
    if (do_install) {
      installed = plugin_ui_bridge::install_pkg(dest);
    }
    send_json(fd, 200,
              installed ? "{\"ok\":true,\"message\":\"Uploaded & install started!\"}"
                        : ("{\"ok\":true,\"message\":\"Uploaded to " + json_escape(target_dir) + "\"}"));
    return;
  }

  std::string body;
  if (req.size() > body_off)
    body.assign(req.data() + body_off, req.size() - body_off);
  while (body.size() < content_len && body.size() < kMaxApiBodyBytes) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(sizeof(tmp), content_len - body.size()));
    const ssize_t n = recv(fd, tmp, want, 0);
    if (n <= 0)
      break;
    body.append(tmp, static_cast<size_t>(n));
  }

      if (method == "GET" && path == "/api/klog/tail") {
    uint64_t since = 0;
    const std::string sq = query_param(query, "since");
    if (!sq.empty())
      since = std::strtoull(sq.c_str(), nullptr, 10);
    uint64_t out_seq = since;
    const std::string txt = max::daemon::klog::tail(since, 65536, out_seq);
    std::string j = "{\"ok\":true,\"klog_open\":";
    j += max::daemon::klog::is_klog_open() ? "true" : "false";
    j += ",\"tcp_enabled\":";
    j += max::daemon::klog::is_tcp_enabled() ? "true" : "false";
    j += ",\"seq\":" + std::to_string(out_seq) + ",\"text\":\"" +
         json_escape(txt) + "\"}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/klog/tcp") {
    bool en = false;
    if (!extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing enabled\"}");
      return;
    }
    max::daemon::klog::set_tcp_enabled(en);
    (void)update_settings_kv({{"logging.klog_server_enabled", en ? "1" : "0"}});
    send_json(fd, 200, en ? "{\"ok\":true,\"tcp_enabled\":true}" : "{\"ok\":true,\"tcp_enabled\":false}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/status") {
    send_json(fd, 200, max::daemon::gdrive::status_json());
    return;
  }
  if (method == "POST" && path == "/api/gdrive/config") {
    std::string cid, csec, msg;
    (void)extract_json_string(body, "client_id", cid);
    (void)extract_json_string(body, "client_secret", csec);
    const bool ok = max::daemon::gdrive::save_config(cid, csec, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auto_sync") {
    bool enabled = false;
    int interval_min = 10;
    std::string msg;
    (void)extract_json_bool(body, "enabled", enabled);
    (void)extract_json_int(body, "interval_min", interval_min);
    const bool ok = max::daemon::gdrive::set_auto_sync(enabled, interval_min, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auth") {
    std::string out_json, err;
    if (max::daemon::gdrive::start_device_auth(out_json, err)) {
      send_json(fd, 200, out_json);
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/disconnect") {
    std::string msg;
    const bool ok = max::daemon::gdrive::disconnect(msg);
    send_json(fd, 200,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/files") {
    std::string files_json, err;
    if (max::daemon::gdrive::list_backups_json(files_json, err)) {
      if (!files_json.empty() && files_json.front() == '{') {
        send_json(fd, 200, "{\"ok\":true," + files_json.substr(1));
      } else {
        send_json(fd, 200, "{\"ok\":true,\"files\":[]}");
      }
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/backup") {
    std::string uid, tid, msg;
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (!valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    const std::string p_prospero = "/user/home/" + uid + "/savedata_prospero/" + tid;
    const std::string p_prospero_meta = "/user/home/" + uid + "/savedata_prospero_meta/" + tid;
    const std::string p_ps4 = "/user/home/" + uid + "/savedata/" + tid;
    auto is_dir = [](const std::string &p) {
      struct stat pst {};
      return ::stat(p.c_str(), &pst) == 0 && S_ISDIR(pst.st_mode);
    };
    const std::string src_dir = is_dir(p_prospero)
                                    ? p_prospero
                                    : (is_dir(p_prospero_meta) ? p_prospero_meta : p_ps4);
    const std::string archive =
        tid + "_" + uid + "_" + std::to_string(static_cast<long long>(std::time(nullptr))) + ".tar";
    const bool ok = max::daemon::gdrive::backup_dir(src_dir, archive, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/restore") {
    std::string file_id, uid, tid, msg;
    (void)extract_json_string(body, "file_id", file_id);
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (file_id.empty() || !valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid file_id, uid, or tid\"}");
      return;
    }
    const std::string dest_dir =
        (tid.rfind("PPSA", 0) == 0)
            ? ("/user/home/" + uid + "/savedata_prospero/" + tid)
            : ("/user/home/" + uid + "/savedata/" + tid);
    const bool ok = max::daemon::gdrive::restore_backup(file_id, dest_dir, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/saves/profiles") {
    std::string j = "{\"ok\":true,\"profiles\":[";
    bool first = true;
    DIR *d = ::opendir("/user/home");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.')
          continue;
        const std::string full = std::string("/user/home/") + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
          if (!first) j += ",";
          first = false;
          j += "\"" + json_escape(de->d_name) + "\"";
        }
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/saves/copy_profile") {
    std::string src_uid, dst_uid, tid;
    if (!extract_json_string(body, "src_uid", src_uid) ||
        !extract_json_string(body, "dst_uid", dst_uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(src_uid) || !is_safe_segment(dst_uid) ||
        !is_valid_tid(tid) || src_uid == dst_uid) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid profile copy parameters\"}");
      return;
    }
    const std::string src_sd = "/user/home/" + src_uid + "/savedata/" + tid;
    const std::string src_md = "/user/home/" + src_uid + "/savedata_meta/" + tid;
    struct stat st {};
    if (::stat(src_sd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Source savedata not found\"}");
      return;
    }
    const std::string dst_sd = "/user/home/" + dst_uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + dst_uid + "/savedata_meta/" + tid;
    if (::stat(dst_sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      const std::string snap = "/data/MaxHEN/backups/savedata/.pre_copy/" + dst_uid + "/savedata/" + tid;
      mkdirs_for_parent(snap);
      (void)copy_recursive(dst_sd, snap, true, false);
    }
    mkdirs_for_parent(dst_sd);
    std::vector<FsTaskItem> items;
    items.push_back({src_sd, dst_sd});
    if (::stat(src_md.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      mkdirs_for_parent(dst_md);
      items.push_back({src_md, dst_md});
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/mem/status") {
    std::string tid;
    int appid = 0;
    const bool has_game = get_running_app_tid(tid, appid);
    const int gpid = has_game ? get_game_pid() : -1;
    const auto freezes = max::daemon::mem_scan::list_freezes();
    std::string j = "{\"ok\":true,\"pid\":" + std::to_string(gpid) +
                    ",\"title_id\":\"" + json_escape(tid) + "\",\"freezes\":[";
    for (size_t i = 0; i < freezes.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx",
                    static_cast<unsigned long long>(freezes[i].addr));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"type\":\"" +
           max::daemon::mem_scan::value_type_name(freezes[i].type) +
           "\",\"value\":\"" + json_escape(freezes[i].value_str) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/scan") {
    std::string tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid type or value\"}");
      return;
    }
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    const int gpid = get_game_pid();
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game PID unavailable\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::initial_scan(gpid, vt, val, hits, total, base, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) +
                    ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/next") {
    std::string cstr, val;
    max::daemon::mem_scan::NextCmp cmp{};
    if (!extract_json_string(body, "cmp", cstr) ||
        !max::daemon::mem_scan::parse_next_cmp(cstr, cmp)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid comparison\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::next_scan(gpid, cmp, val, hits, total, base, err)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) + ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/write") {
    std::string addr_s, tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid parameters\"}");
      return;
    }
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1 || addr == 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string err;
    if (!max::daemon::mem_scan::write_value(gpid, addr, vt, val, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/freeze") {
    std::string addr_s, tstr, val;
    bool en = false;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_bool(body, "enable", en) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid freeze parameters\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    max::daemon::mem_scan::set_freeze(gpid, addr, vt, val, en);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/export") {
    std::string addr_s, tstr, val, cname;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid export parameters\"}");
      return;
    }
    (void)extract_json_string(body, "name", cname);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string out_path, err;
    if (!max::daemon::mem_scan::export_cheat_json(tid, "01.00", cname, addr, vt, val, out_path, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(out_path) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/system/check_update") {
    std::string out;
    if (!IPC_Client::get_instance(true).check_update(out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update check failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/system/sync_clock") {
    static constexpr const char *kNtpServers[] = {"216.239.35.0", "216.239.35.4"};
    int64_t unix_sec = 0;
    for (const char *srv : kNtpServers) {
      const int s = ::socket(AF_INET, SOCK_DGRAM, 0);
      if (s < 0)
        continue;
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(123);
      uint8_t pkt[48]{};
      pkt[0] = 0x1b;
      bool ok = (::inet_pton(AF_INET, srv, &addr.sin_addr) == 1) &&
                (::sendto(s, pkt, sizeof(pkt), 0,
                          reinterpret_cast<const sockaddr *>(&addr),
                          sizeof(addr)) == static_cast<ssize_t>(sizeof(pkt)));
      struct pollfd pfd{s, POLLIN, 0};
      ok = ok && (::poll(&pfd, 1, 2000) == 1) &&
           (::recv(s, pkt, sizeof(pkt), 0) == static_cast<ssize_t>(sizeof(pkt)));
      ::close(s);
      if (ok && (pkt[0] & 7) == 4 && pkt[1] != 0) {
        const uint32_t stamp = (static_cast<uint32_t>(pkt[40]) << 24) |
                               (static_cast<uint32_t>(pkt[41]) << 16) |
                               (static_cast<uint32_t>(pkt[42]) << 8) |
                               static_cast<uint32_t>(pkt[43]);
        const int64_t sec = static_cast<int64_t>(stamp) - 2208988800LL;
        if (sec > 1700000000LL) {
          unix_sec = sec;
          break;
        }
      }
    }
    if (unix_sec <= 0) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"NTP time server unreachable\"}");
      return;
    }
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(unix_sec);
    tv.tv_usec = 0;
    if (::settimeofday(&tv, nullptr) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"settimeofday failed\"}");
      return;
    }
    char utc[64]{};
    const time_t t = static_cast<time_t>(unix_sec);
    struct tm tm_utc {};
    (void)::gmtime_r(&t, &tm_utc);
    std::snprintf(utc, sizeof(utc), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    send_json(fd, 200, "{\"ok\":true,\"unix\":" + std::to_string(unix_sec) + ",\"utc\":\"" + std::string(utc) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/eject_disc") {
    const int cfd = ::open("/dev/cd0", O_RDONLY | O_NONBLOCK);
    if (cfd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Could not open /dev/cd0\"}");
      return;
    }
    constexpr unsigned long kCdIocEject = 0x20006318UL;
    const int rc = ::ioctl(cfd, kCdIocEject);
    ::close(cfd);
    if (rc != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Disc eject ioctl failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/apply_update") {
    const char *kUpdPath = "/data/MaxHEN/updates/MaxHEN.elf";
    struct stat st {};
    if (::stat(kUpdPath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 64 * 1024 * 1024) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No staged MaxHEN.elf update found\"}");
      return;
    }
    const int ufd = ::open(kUpdPath, O_RDONLY);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot open staged update\"}");
      return;
    }
    std::vector<uint8_t> elf(static_cast<size_t>(st.st_size));
    const bool read_ok = read_at(ufd, 0, elf.data(), elf.size());
    ::close(ufd);
    if (!read_ok) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to read staged update\"}");
      return;
    }
    if (!elfldr_remote_available()) {
      send_json(fd, 503, "{\"ok\":false,\"message\":\"ELF loader on :9021 is not available\"}");
      return;
    }
    if (!elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf.data(), elf.size())) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to send update ELF to :9021\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/download_update") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing url\"}");
      return;
    }
    std::string out;
    if (!IPC_Client::get_instance(true).download_update(url, out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update download failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/remote/list") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN share URLs are supported\"}");
      return;
    }
    if (url.back() != '/') {
      const size_t sl = url.find_last_of('/');
      if (sl == std::string::npos || url.find('.', sl) == std::string::npos)
        url += '/';
    }
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/remote_dir.html";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 512 * 1024) {
      const int hfd = ::open(tmp_p.c_str(), O_RDONLY);
      if (hfd >= 0) {
        html.resize(static_cast<size_t>(st.st_size));
        if (!html.empty() && !read_at(hfd, 0, html.data(), html.size()))
          html.clear();
        ::close(hfd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    std::string j = "{\"ok\":true,\"url\":\"" + json_escape(url) + "\",\"entries\":[";
    bool first = true;
    size_t pos = 0;
    int count = 0;
    while (count < 300) {
      const size_t hp = html.find("href=\"", pos);
      if (hp == std::string::npos) break;
      const size_t q2 = html.find('"', hp + 6);
      if (q2 == std::string::npos) break;
      std::string href = html.substr(hp + 6, q2 - (hp + 6));
      pos = q2 + 1;
      if (href.empty() || href[0] == '?' || href[0] == '#' || href == "../" || href == "./" || href == "/")
        continue;
      const bool is_dir = (href.back() == '/');
      std::string full_url = href;
      if (href.rfind("http://", 0) != 0) {
        if (href[0] == '/') {
          const size_t host_end = url.find('/', 7);
          full_url = (host_end == std::string::npos ? url : url.substr(0, host_end)) + href;
        } else {
          full_url = url + href;
        }
      }
      if (!first) j += ",";
      first = false;
      ++count;
      j += "{\"name\":\"" + json_escape(href) + "\",\"url\":\"" +
           json_escape(full_url) + "\",\"is_dir\":" +
           (is_dir ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/install-url") {
    std::string url;
    if (!extract_json_string(body, "url", url)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing url\"}");
      return;
    }
    if (url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// local network URLs are supported\"}");
      return;
    }
    bool do_install = true;
    (void)extract_json_bool(body, "install", do_install);
    if (do_install) {
      const bool ok = plugin_ui_bridge::install_pkg(url);
      send_json(fd, ok ? 200 : 500,
                ok ? "{\"ok\":true,\"async\":false,\"message\":\"Background install started (check Notifications)\"}"
                   : "{\"ok\":false,\"message\":\"Install failed or ShellUI bridge offline\"}");
      return;
    }
    const size_t sl = url.find_last_of('/');
    const std::string name = sanitize_pkg_name(
        sl == std::string::npos ? "remote.pkg" : url.substr(sl + 1));
    const std::string dest = std::string(kPkgStageDir) + "/" + name;
    (void)mkdir(kPkgStageDir, 0777);
    int st_code = 200;
    std::string err;
    if (!start_fs_task("url_dl", true, {{url, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true,\"message\":\"Downloading in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_init") {
    std::string name, content_id;
    uint64_t sz = 0;
    if (!extract_json_string(body, "name", name) || name.empty() ||
        !extract_json_u64(body, "size", sz) || sz == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing PKG name or size\"}");
      return;
    }
    (void)extract_json_string(body, "content_id", content_id);
    const std::string clean_name = sanitize_pkg_name(name);
    if (clean_name.size() < 5) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid PKG filename\"}");
      return;
    }
    {
      std::string upper = clean_name;
      for (char &c : upper)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (upper.find("PATCH") == std::string::npos &&
          upper.find("UPDATE") == std::string::npos &&
          upper.find("DLC") == std::string::npos) {
        std::string tid;
        for (const char *pfx : {"PPSA", "CUSA"}) {
          const size_t p = upper.find(pfx);
          if (p != std::string::npos && p + 9 <= upper.size()) {
            const std::string cand = upper.substr(p, 9);
            if (is_valid_tid(cand)) { tid = cand; break; }
          }
        }
        if (!tid.empty()) {
          for (const char *base : {"/user/app/", "/mnt/ext0/user/app/", "/mnt/ext1/user/app/"}) {
            struct stat ast {};
            if (::stat((std::string(base) + tid).c_str(), &ast) == 0 && S_ISDIR(ast.st_mode)) {
              send_json(fd, 409,
                        "{\"ok\":false,\"already_installed\":true,\"tid\":\"" +
                            json_escape(tid) +
                            "\",\"message\":\"Already installed (" +
                            json_escape(tid) + ")\"}");
              return;
            }
          }
        }
      }
    }
    auto sess = std::make_shared<PkgStreamSession>();
    sess->id = "s" + std::to_string(g_pkg_stream_seq.fetch_add(1, std::memory_order_relaxed)) +
               "_" + std::to_string(static_cast<long long>(std::time(nullptr)));
    sess->name = clean_name;
    sess->size = sz;
    sess->last_activity = std::time(nullptr);
    {
      std::lock_guard<std::mutex> lk(g_pkg_streams_mu);
      const std::time_t now = std::time(nullptr);
      for (auto it = g_pkg_streams.begin(); it != g_pkg_streams.end();) {
        if (!it->second->active || (now - it->second->last_activity) > 1800)
          it = g_pkg_streams.erase(it);
        else
          ++it;
      }
      g_pkg_streams[sess->id] = sess;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(kDefaultPort) +
                            "/api/pkg/stream/" + sess->id + "/" + url_encode(clean_name);
    // Return stream session ID immediately so the browser starts polling
    // /api/pkg/stream_next before AppInstUtil issues its synchronous HEAD/GET.
    send_json(fd, 200, "{\"ok\":true,\"id\":\"" + json_escape(sess->id) + "\"}");
    std::thread([url, content_id, sz, sess]() {
      usleep(120000);
      const bool ok = plugin_ui_bridge::install_pkg_ex(url, content_id, sz);
      if (!ok) {
        std::lock_guard<std::mutex> lk(sess->mu);
        sess->active = false;
        sess->cv.notify_all();
      }
    }).detach();
    return;
  }

  if (method == "GET" && path == "/api/pkg/stream_next") {
    const std::string sid = query_param(query, "id");
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false,\"stopped\":true}");
      return;
    }
    std::shared_ptr<PkgStreamReq> req_obj;
    bool stopped = false;
    {
      std::unique_lock<std::mutex> lk(sess->mu);
      sess->last_activity = std::time(nullptr);
      sess->cv.wait_for(lk, std::chrono::milliseconds(1500), [&]() {
        return !sess->active || !sess->pending_q.empty();
      });
      if (!sess->active) {
        stopped = true;
      } else if (!sess->pending_q.empty()) {
        const uint64_t rid = sess->pending_q.front();
        sess->pending_q.pop_front();
        auto it = sess->reqs.find(rid);
        if (it != sess->reqs.end())
          req_obj = it->second;
      }
    }
    if (stopped) {
      send_json(fd, 200, "{\"ok\":false,\"stopped\":true}");
      return;
    }
    if (!req_obj) {
      send_json(fd, 200, "{\"ok\":true,\"idle\":true}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"req_id\":" + std::to_string(req_obj->id) +
                  ",\"offset\":" + std::to_string(req_obj->offset) +
                  ",\"length\":" + std::to_string(req_obj->length) + "}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_data") {
    const std::string sid = query_param(query, "id");
    const uint64_t rid = std::strtoull(query_param(query, "req_id").c_str(), nullptr, 10);
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false}");
      return;
    }
    std::lock_guard<std::mutex> lk(sess->mu);
    sess->last_activity = std::time(nullptr);
    auto it = sess->reqs.find(rid);
    if (it != sess->reqs.end()) {
      it->second->data = body;
      it->second->done = true;
      sess->cv.notify_all();
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_stop") {
    const std::string sid = query_param(query, "id");
    auto sess = find_pkg_stream(sid);
    if (sess) {
      std::lock_guard<std::mutex> lk(sess->mu);
      sess->active = false;
      sess->cv.notify_all();
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if ((method == "HEAD" || method == "GET") &&
      path.rfind("/api/pkg/stream/", 0) == 0) {
    const std::string_view rest = path.substr(16);
    const size_t sl = rest.find('/');
    const std::string sid(sl == std::string_view::npos ? rest : rest.substr(0, sl));
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Stream session not found\"}");
      return;
    }
    const uint64_t total = sess->size;
    uint64_t start = 0;
    uint64_t end = total > 0 ? (total - 1) : 0;
    bool has_range = false;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      const std::string rstr(ve == std::string_view::npos
                                 ? hdr_view.substr(vs)
                                 : hdr_view.substr(vs, ve - vs));
      if (rstr.rfind("bytes=", 0) == 0) {
        const std::string spec = rstr.substr(6);
        const size_t dash = spec.find('-');
        if (dash != std::string::npos) {
          has_range = true;
          if (dash > 0)
            start = std::strtoull(spec.substr(0, dash).c_str(), nullptr, 10);
          if (dash + 1 < spec.size()) {
            const uint64_t req_end =
                std::strtoull(spec.substr(dash + 1).c_str(), nullptr, 10);
            if (req_end < end) end = req_end;
          }
        }
      }
    }
    if (start >= total || end < start) {
      const char resp416[] = "HTTP/1.1 416 Range Not Satisfiable\r\nConnection: close\r\n\r\n";
      (void)write_all_fd(fd, resp416, sizeof(resp416) - 1);
      return;
    }
    const uint64_t span = (end - start) + 1;
    char hbuf[512]{};
    const int hlen = has_range
        ? std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
              "Content-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(start),
              static_cast<unsigned long long>(end),
              static_cast<unsigned long long>(total),
              static_cast<unsigned long long>(span))
        : std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(span));
    if (hlen <= 0 || !write_all_fd(fd, hbuf, static_cast<size_t>(hlen)))
      return;
    if (method == "HEAD")
      return;

    constexpr uint64_t kStreamChunk = 1024ULL * 1024ULL;
    uint64_t cur = start;
    while (cur <= end) {
      const uint64_t want = std::min<uint64_t>(kStreamChunk, (end - cur) + 1);
      auto req_obj = std::make_shared<PkgStreamReq>();
      {
        std::lock_guard<std::mutex> lk(sess->mu);
        if (!sess->active)
          return;
        req_obj->id = sess->next_req_id++;
        req_obj->offset = cur;
        req_obj->length = want;
        sess->reqs[req_obj->id] = req_obj;
        sess->pending_q.push_back(req_obj->id);
        sess->last_activity = std::time(nullptr);
        sess->cv.notify_all();
      }
      bool ok_chunk = false;
      {
        std::unique_lock<std::mutex> lk(sess->mu);
        ok_chunk = sess->cv.wait_for(lk, std::chrono::seconds(25), [&]() {
          return !sess->active || req_obj->done;
        });
        sess->reqs.erase(req_obj->id);
        if (!sess->active)
          ok_chunk = false;
      }
      if (!ok_chunk || req_obj->data.size() != want ||
          !write_all_fd(fd, req_obj->data.data(), req_obj->data.size())) {
        return;
      }
      cur += want;
    }
    return;
  }

  if (method == "POST" && path == "/api/pkgs/install") {
    std::string pkg_path;
    if (!extract_json_string(body, "path", pkg_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing path\"}");
      return;
    }
    if (pkg_path.rfind("/user/data/", 0) == 0) {
      pkg_path = "/data/" + pkg_path.substr(11);
    }
    if (pkg_path.find("..") != std::string::npos ||
        (pkg_path.rfind("/data/", 0) != 0 && pkg_path.rfind("/mnt/", 0) != 0)) {
      send_json(fd, 400,
                "{\"ok\":false,\"message\":\"PKG must be in /data, /user/data, or /mnt/*\"}");
      return;
    }
    struct stat pkg_st {};
    if (::stat(pkg_path.c_str(), &pkg_st) != 0 || !S_ISREG(pkg_st.st_mode)) {
      send_json(fd, 404,
                "{\"ok\":false,\"message\":\"PKG file not found: " +
                    json_escape(pkg_path) + "\"}");
      return;
    }
    auto find_installed_tid = [](const std::string &fpath, const std::string &name_hint) -> std::string {
      std::string upper_name = name_hint;
      for (char &c : upper_name)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (upper_name.find("PATCH") != std::string::npos ||
          upper_name.find("UPDATE") != std::string::npos ||
          upper_name.find("DLC") != std::string::npos)
        return {};
      std::string tid;
      if (!fpath.empty()) {
        const int pfd = ::open(fpath.c_str(), O_RDONLY);
        if (pfd >= 0) {
          char cid[40]{};
          if (::pread(pfd, cid, 36, 0x40) == 36) {
            std::string scid(cid, strnlen(cid, 36));
            for (const char *pfx : {"PPSA", "CUSA"}) {
              const size_t p = scid.find(pfx);
              if (p != std::string::npos && p + 9 <= scid.size()) {
                const std::string cand = scid.substr(p, 9);
                if (is_valid_tid(cand)) { tid = cand; break; }
              }
            }
          }
          ::close(pfd);
        }
      }
      if (tid.empty()) {
        for (const char *pfx : {"PPSA", "CUSA"}) {
          const size_t p = upper_name.find(pfx);
          if (p != std::string::npos && p + 9 <= upper_name.size()) {
            const std::string cand = upper_name.substr(p, 9);
            if (is_valid_tid(cand)) { tid = cand; break; }
          }
        }
      }
      if (tid.empty())
        return {};
      for (const char *base : {"/user/app/", "/mnt/ext0/user/app/", "/mnt/ext1/user/app/"}) {
        struct stat ast {};
        if (::stat((std::string(base) + tid).c_str(), &ast) == 0 && S_ISDIR(ast.st_mode))
          return tid;
      }
      return {};
    };
    const std::string inst_tid = find_installed_tid(pkg_path, pkg_path);
    if (!inst_tid.empty()) {
      send_json(fd, 409,
                "{\"ok\":false,\"already_installed\":true,\"tid\":\"" +
                    json_escape(inst_tid) +
                    "\",\"message\":\"Already installed (" +
                    json_escape(inst_tid) + ")\"}");
      return;
    }
#if !defined(__ORBIS__) && !defined(PS4)
    if (!plugin_ui_bridge::is_client_connected()) {
      send_json(fd, 503,
                "{\"ok\":false,\"message\":\"ShellUI bridge offline (open Home and retry)\"}");
      return;
    }
#endif
    const bool ok = plugin_ui_bridge::install_pkg(pkg_path);
    if (ok && g_settings.snapshot().pkg_delete_after &&
        pkg_path.rfind(std::string(kPkgStageDir) + "/", 0) == 0 &&
        pkg_path.find("..") == std::string::npos) {
      (void)::unlink(pkg_path.c_str());
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Install started\"}"
                 : "{\"ok\":false,\"message\":\"Install failed or bridge offline\"}");
    return;
  }

  if (method == "POST" && path == "/api/pkgs/delete") {
    std::string pkg_path;
    if (!extract_json_string(body, "path", pkg_path) ||
        pkg_path.rfind(std::string(kPkgStageDir) + "/", 0) != 0 ||
        pkg_path.find("..") != std::string::npos) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const bool ok = (::unlink(pkg_path.c_str()) == 0);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }

  if (method == "POST" && path == "/api/audio/control") {
    std::string cmd;
    (void)extract_json_string(body, "cmd", cmd);
    if (cmd == "start") {
      std::string title, artist, album;
      (void)extract_json_string(body, "title", title);
      (void)extract_json_string(body, "artist", artist);
      (void)extract_json_string(body, "album", album);
      uint64_t gen = 1;
      if (const size_t gp = body.find("\"gen\":"); gp != std::string::npos)
        gen = std::strtoull(body.c_str() + gp + 6, nullptr, 10);
      auto clean_line = [](std::string s) {
        for (char &c : s) {
          if (c == '\n' || c == '\r')
            c = ' ';
        }
        return s;
      };
      now_playing_set_meta(clean_line(title), clean_line(artist),
                           clean_line(album));
      max::daemon::remote_audio::start(gen, title);
    } else if (cmd == "pause") {
      max::daemon::remote_audio::pause();
    } else if (cmd == "resume") {
      max::daemon::remote_audio::resume();
    } else if (cmd == "stop") {
      now_playing_clear();
      max::daemon::remote_audio::stop();
    } else if (cmd == "bgm_mute") {
      bool muted = false;
      (void)extract_json_bool(body, "muted", muted);
      const int s = ::socket(AF_INET, SOCK_STREAM, 0);
      if (s >= 0) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(9081);
        if (::connect(s, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) ==
            0) {
          struct {
            uint32_t magic;
            uint32_t cmd;
            uint32_t len;
            int32_t val;
          } pkt{0x4D584155u, 4u, 4u, muted ? 1 : 0};
          (void)::send(s, &pkt, sizeof(pkt), 0);
        }
        ::close(s);
      }
    } else if (cmd == "volume") {
      int vol = 85;
      if (const size_t vp = body.find("\"volume\":"); vp != std::string::npos)
        vol = std::atoi(body.c_str() + vp + 9);
      max::daemon::remote_audio::set_volume(vol);
    }
    const auto st = max::daemon::remote_audio::status();
    send_json(fd, 200,
              std::string("{\"ok\":") + (st.ready ? "true" : "false") +
                  ",\"error\":\"" + json_escape(st.error) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/config") {
    bool fan_en = false;
    int fan_t = 65;
    bool fan_ok = true;
    if (extract_json_bool(body, "enable_fan_speed", fan_en) &&
        extract_json_int(body, "fan_threshold", fan_t)) {
      fan_ok = commit_fan_settings(fan_en, fan_t);
    }
    std::vector<max::SettingsKeyValue> kvs;
    bool b = false;
    if (extract_json_bool(body, "force_120hz", b))
      kvs.push_back({"display.force_120hz", b ? "1" : "0"});
    if (extract_json_bool(body, "unlock_hfr_vrr", b))
      kvs.push_back({"display.unlock_hfr_vrr", b ? "1" : "0"});
    if (extract_json_bool(body, "display_tids", b))
      kvs.push_back({"home_screen.show_title_ids", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_enabled", b))
      kvs.push_back({"overlay.enabled", b ? "1" : "0"});
    int iv = 0;
    if (extract_json_int(body, "overlay_offset_x", iv))
      kvs.push_back({"overlay.offset_x", std::to_string(iv)});
    if (extract_json_int(body, "overlay_offset_y", iv))
      kvs.push_back({"overlay.offset_y", std::to_string(iv)});
    if (extract_json_bool(body, "app_jailbreak_enabled", b))
      kvs.push_back({"app_jailbreak.enabled", b ? "1" : "0"});
    if (extract_json_bool(body, "fan_curve_enabled", b))
      kvs.push_back({"cooling.fan_curve_enabled", b ? "1" : "0"});
    std::string sv;
    if (extract_json_string(body, "fan_curve", sv) && !sv.empty())
      kvs.push_back({"cooling.fan_curve", sv});
    if (extract_json_bool(body, "klog_server_enabled", b)) {
      kvs.push_back({"logging.klog_server_enabled", b ? "1" : "0"});
      max::daemon::klog::set_tcp_enabled(b);
    }
    if (extract_json_int(body, "quick_menu_shortcut_opt", iv))
      kvs.push_back({"shortcuts.quick_menu", std::to_string(iv)});
    if (extract_json_bool(body, "overlay_fps", b))
      kvs.push_back({"overlay.show_fps", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_cpu", b))
      kvs.push_back({"overlay.show_cpu", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_gpu", b))
      kvs.push_back({"overlay.show_gpu", b ? "1" : "0"});
    if (extract_json_bool(body, "auto_poweroff_on_freeze", b))
      set_auto_poweroff_on_freeze(b);
    if (extract_json_bool(body, "overlay_ram", b))
      kvs.push_back({"overlay.show_memory", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_fan", b))
      kvs.push_back({"overlay.show_fan_duty", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_ip", b))
      kvs.push_back({"overlay.show_ip_address", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_uptime", b))
      kvs.push_back({"overlay.show_uptime", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_fahrenheit", b))
      kvs.push_back({"overlay.fahrenheit", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_background", b))
      kvs.push_back({"overlay.background", b ? "1" : "0"});
    if (extract_json_int(body, "overlay_font_size", iv))
      kvs.push_back({"overlay.font_size", max::overlay_font_size_name(iv)});
    if (extract_json_int(body, "overlay_pos", iv))
      kvs.push_back({"overlay.edge", (iv >= 2) ? "bottom" : "top"});
    if (extract_json_int(body, "overlay_align", iv))
      kvs.push_back({"overlay.align", (iv == 0) ? "left" : (iv == 2 ? "right" : "center")});
    if (extract_json_int(body, "overlay_label_r", iv))
      kvs.push_back({"overlay.label_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_label_g", iv))
      kvs.push_back({"overlay.label_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_label_b", iv))
      kvs.push_back({"overlay.label_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_r", iv))
      kvs.push_back({"overlay.value_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_g", iv))
      kvs.push_back({"overlay.value_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_b", iv))
      kvs.push_back({"overlay.value_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_r", iv))
      kvs.push_back({"overlay.bg_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_g", iv))
      kvs.push_back({"overlay.bg_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_b", iv))
      kvs.push_back({"overlay.bg_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_a", iv))
      kvs.push_back({"overlay.bg_a", std::to_string(iv)});
    if (extract_json_bool(body, "pkg_delete_after", b))
      kvs.push_back({"general.pkg_delete_after", b ? "1" : "0"});
    if (extract_json_bool(body, "disc_close_player", b))
      kvs.push_back({"general.disc_close_player", b ? "1" : "0"});
    if (extract_json_bool(body, "disc_eject", b))
      kvs.push_back({"general.disc_eject", b ? "1" : "0"});
    if (extract_json_bool(body, "ntp_auto_sync", b))
      kvs.push_back({"general.ntp_auto_sync", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_binsrv", b))
      kvs.push_back({"services.binsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_ftpsrv", b))
      kvs.push_back({"services.ftpsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_shsrv", b))
      kvs.push_back({"services.shsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_gdbsrv", b))
      kvs.push_back({"services.gdbsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_rpcsrv", b))
      kvs.push_back({"services.rpcsrv", b ? "1" : "0"});
    const bool ok = fan_ok && (kvs.empty() || update_settings_kv(kvs));
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/write") {
    std::string fpath, content;
    if (!extract_json_string(body, "path", fpath) ||
        !extract_json_string(body, "content", content) ||
        !is_safe_abs_path(fpath) || is_protected_root(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path or payload\"}");
      return;
    }
    const int out_fd = ::open(fpath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = out_fd >= 0 && write_all_fd(out_fd, content.data(), content.size());
    if (out_fd >= 0 && ::close(out_fd) != 0)
      ok = false;
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/mkdir") {
    std::string dpath;
    if (!extract_json_string(body, "path", dpath) || !is_safe_abs_path(dpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const bool ok = (::mkdir(dpath.c_str(), 0777) == 0);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "GET" && path == "/api/fs/task") {
    pthread_mutex_lock(&g_fs_task.mu);
    const bool active = g_fs_task.active;
    const std::string op = g_fs_task.op;
    const uint64_t done_b = g_fs_task.done_bytes;
    const uint64_t tot_b = g_fs_task.total_bytes;
    const uint64_t done_f = g_fs_task.done_files;
    const uint64_t tot_f = g_fs_task.total_files;
    const std::string cur_f = g_fs_task.current_file;
    const std::string err = g_fs_task.error;
    const bool ok = g_fs_task.ok;
    const uint64_t start_ns = g_fs_task.start_ns;
    pthread_mutex_unlock(&g_fs_task.mu);

    uint64_t speed_bps = 0;
    uint64_t eta_sec = 0;
    if (active && start_ns > 0 && done_b > 0) {
      const uint64_t elapsed_ns = mono_ns() - start_ns;
      if (elapsed_ns > 100000000ULL) {
        speed_bps = (done_b * 1000000000ULL) / elapsed_ns;
        if (speed_bps > 0 && tot_b > done_b)
          eta_sec = (tot_b - done_b) / speed_bps;
      }
    }
    std::string json = "{\"ok\":" + std::string(ok ? "true" : "false") +
                       ",\"active\":" + (active ? "true" : "false") +
                       ",\"op\":\"" + json_escape(op) +
                       "\",\"done_bytes\":" + std::to_string(done_b) +
                       ",\"total_bytes\":" + std::to_string(tot_b) +
                       ",\"done_files\":" + std::to_string(done_f) +
                       ",\"total_files\":" + std::to_string(tot_f) +
                       ",\"speed_bps\":" + std::to_string(speed_bps) +
                       ",\"eta_sec\":" + std::to_string(eta_sec) +
                       ",\"current_file\":\"" + json_escape(cur_f) +
                       "\",\"error\":\"" + json_escape(err) + "\"}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/fs/task/cancel") {
    g_fs_task.cancel.store(true, std::memory_order_release);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/batch") {
    cJSON *root = cJSON_Parse(body.c_str());
    if (!root) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid JSON\"}");
      return;
    }
    const char *op_c = max_cjson::string_item(root, "op");
    const char *conf_c = max_cjson::string_item(root, "conflict");
    const std::string op = op_c ? op_c : "";
    const std::string conflict = conf_c ? conf_c : "ask";
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "items");
    if ((op != "copy" && op != "move" && op != "delete") ||
        !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
      cJSON_Delete(root);
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid batch request\"}");
      return;
    }
    std::vector<FsTaskItem> items;
    std::vector<std::string> conflicts;
    const cJSON *el = nullptr;
    cJSON_ArrayForEach(el, arr) {
      const char *fc = max_cjson::string_item(el, "from");
      const char *tc = max_cjson::string_item(el, "to");
      const std::string from = fc ? fc : "";
      const std::string to = tc ? tc : "";
      if (!is_safe_abs_path(from) ||
          ((op == "delete" || op == "move") && is_protected_root(from))) {
        cJSON_Delete(root);
        send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid source path\"}");
        return;
      }
      if (op != "delete") {
        if (!is_safe_abs_path(to) || is_same_or_subpath(from, to)) {
          cJSON_Delete(root);
          send_json(fd, 400,
                    "{\"ok\":false,\"message\":\"Invalid destination path\"}");
          return;
        }
        if (conflict == "ask" && path_exists(to)) {
          const size_t sl = to.find_last_of('/');
          conflicts.push_back(sl == std::string::npos ? to : to.substr(sl + 1));
        }
      }
      items.push_back({from, to});
    }
    cJSON_Delete(root);

    if (!conflicts.empty()) {
      std::string cj = "{\"ok\":false,\"exists\":true,\"conflicts\":[";
      for (size_t i = 0; i < conflicts.size(); ++i) {
        if (i > 0)
          cj += ",";
        cj += "\"" + json_escape(conflicts[i]) + "\"";
      }
      cj += "]}";
      send_json(fd, 409, cj);
      return;
    }

    pthread_mutex_lock(&g_fs_task.mu);
    if (g_fs_task.active) {
      pthread_mutex_unlock(&g_fs_task.mu);
      send_json(fd, 409,
                "{\"ok\":false,\"message\":\"Another transfer is already running\"}");
      return;
    }
    g_fs_task.active = true;
    g_fs_task.cancel.store(false, std::memory_order_release);
    g_fs_task.op = op;
    g_fs_task.overwrite = (conflict == "overwrite");
    g_fs_task.items = std::move(items);
    g_fs_task.total_bytes = 0;
    g_fs_task.done_bytes = 0;
    g_fs_task.total_files = 0;
    g_fs_task.done_files = 0;
    g_fs_task.current_file.clear();
    g_fs_task.error.clear();
    g_fs_task.ok = true;
    g_fs_task.start_ns = 0;
    pthread_mutex_unlock(&g_fs_task.mu);

    pthread_t wt{};
    if (pthread_create(&wt, nullptr, fs_task_worker, nullptr) != 0) {
      pthread_mutex_lock(&g_fs_task.mu);
      g_fs_task.active = false;
      pthread_mutex_unlock(&g_fs_task.mu);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to start worker\"}");
      return;
    }
    pthread_detach(wt);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/rename") {
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_protected_root(from) ||
        is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    if (overwrite && path_exists(to))
      (void)remove_recursive(to);
    bool ok = (::rename(from.c_str(), to.c_str()) == 0);
    if (!ok && errno == EXDEV) {
      ok = copy_recursive(from, to, overwrite) && remove_recursive(from);
    }
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/copy") {
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    const bool ok = copy_recursive(from, to, overwrite);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/delete") {
    std::string fpath;
    if (!extract_json_string(body, "path", fpath) ||
        !is_safe_abs_path(fpath) || is_protected_root(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Refused protected path\"}");
      return;
    }
    const bool ok = remove_recursive(fpath);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/unzip") {
    std::string zpath, dest;
    if (!extract_json_string(body, "path", zpath) ||
        !extract_json_string(body, "dest", dest) ||
        !is_safe_abs_path(zpath) || !is_safe_abs_path(dest)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("unzip", true, {{zpath, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/zip") {
    std::string spath, dzip;
    if (!extract_json_string(body, "path", spath) ||
        !extract_json_string(body, "dest", dzip) ||
        !is_safe_abs_path(spath) || !is_safe_abs_path(dzip)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("zip", true, {{spath, dzip}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/backup_saves") {
    std::string dest_root, tid;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/savedata";
    (void)extract_json_string(body, "tid", tid);
    if (!tid.empty() && !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.')
          continue;
        const std::string ud = dest_root + "/" + de->d_name;
        if (tid.empty()) {
          for (const char *sub : {"savedata_prospero", "savedata_prospero_meta", "savedata", "savedata_meta"}) {
            const std::string sd = std::string("/user/home/") + de->d_name + "/" + sub;
            struct stat st {};
            if (::stat(sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              mkdirs_for_parent(ud + "/x");
              (void)::mkdir(ud.c_str(), 0777);
              items.push_back({sd, ud + "/" + sub});
            }
          }
        } else {
          for (const char *sub : {"savedata_prospero", "savedata_prospero_meta", "savedata", "savedata_meta"}) {
            const std::string sd = std::string("/user/home/") + de->d_name + "/" + sub + "/" + tid;
            struct stat st {};
            if (::stat(sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              mkdirs_for_parent(ud + "/" + sub + "/x");
              (void)::mkdir((ud + "/" + sub).c_str(), 0777);
              items.push_back({sd, ud + "/" + sub + "/" + tid});
            }
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No savedata found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/plugin") {
    std::string pid_str, action;
    if (!extract_json_string(body, "id", pid_str) ||
        !extract_json_string(body, "action", action)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id or action\"}");
      return;
    }
    const auto res = (action == "stop")
                         ? max::daemon::plugins::stop_plugin(pid_str)
                         : max::daemon::plugins::start_plugin(pid_str);
    send_json(fd, res.success ? 200 : 500,
              res.success ? "{\"ok\":true}"
                          : ("{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/tools/payload") {
    std::string ppath;
    if (!extract_json_string(body, "path", ppath) || !is_safe_abs_path(ppath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid payload path\"}");
      return;
    }
    const pid_t pid = elfldr_remote_max_launch_file_get_pid(ppath.c_str(), nullptr);
    send_json(fd, pid > 0 ? 200 : 500,
              pid > 0 ? ("{\"ok\":true,\"pid\":" + std::to_string(pid) + "}")
                      : "{\"ok\":false,\"message\":\"Failed to launch payload\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/kill_game") {
    const int pid = get_game_pid();
    if (pid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true,\"pid\":" + std::to_string(pid) + "}");
    return;
  }
  if (method == "POST" && path == "/api/tools/restart_shellui") {
    const int pid = get_shellui_pid();
    if (pid > 1)
      force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/cheats/toggle") {
    std::string sid, key;
    bool en = false;
    if (!extract_json_string(body, "session_id", sid) ||
        !extract_json_string(body, "cheat_key", key) ||
        !extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid cheat toggle\"}");
      return;
    }
    std::string st;
    const bool ok = IPC_Client::get_instance(true).toggle_game_cheat(sid, key, en, st);
    send_json(fd, ok ? 200 : 500,
              ok ? ("{\"ok\":true,\"message\":\"" + json_escape(st) + "\"}")
                 : ("{\"ok\":false,\"message\":\"" + json_escape(st) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/patches/toggle") {
    std::string tid, key;
    bool en = false;
    if (!extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "patch_key", key) ||
        !extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid patch toggle\"}");
      return;
    }
    int app_id = 0;
    std::string rtid;
    (void)get_running_app_tid(rtid, app_id);
    const int pid = get_game_pid();
    std::string st;
    const bool ok = IPC_Client::get_instance(true).set_game_patch(tid, key, en, st, pid, app_id);
    send_json(fd, ok ? 200 : 500,
              ok ? ("{\"ok\":true,\"message\":\"" + json_escape(st) + "\"}")
                 : ("{\"ok\":false,\"message\":\"" + json_escape(st) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/cheats/sync") {
    std::string out;
    const bool ok = IPC_Client::get_instance(true).download_cheats(nullptr, nullptr, out);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Cheat sync started\"}"
                 : "{\"ok\":false,\"message\":\"Cheat sync failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/profiles") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || tid.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing tid\"}");
      return;
    }
    bool en = true, ov = false, fps = false, hz120 = false, fan = false;
    int temp = 70;
    (void)extract_json_bool(body, "enabled", en);
    (void)extract_json_bool(body, "overlay_enabled", ov);
    (void)extract_json_bool(body, "overlay_fps", fps);
    (void)extract_json_bool(body, "force_120hz", hz120);
    (void)extract_json_bool(body, "enable_fan_speed", fan);
    (void)extract_json_int(body, "fan_threshold", temp);
    const bool ok = max::daemon::game_profiles::save_profile(
        tid, en, ov, fps, hz120, fan, temp);
    send_json(fd, ok ? 200 : 400,
              ok ? "{\"ok\":true,\"message\":\"Profile saved\"}"
                 : "{\"ok\":false,\"message\":\"Invalid title ID\"}");
    return;
  }
  if (method == "POST" && path == "/api/hero-theme") {
    std::string accent;
    if (!extract_json_string(body, "accent", accent) || accent.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing accent\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN", 0777);
    if (FILE *fp = std::fopen("/data/MaxHEN/hero_theme.cfg", "w")) {
      std::fprintf(fp, "accent=%s\n", accent.c_str());
      std::fclose(fp);
      send_json(fd, 200, "{\"ok\":true,\"accent\":\"" + json_escape(accent) + "\"}");
    } else {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write hero_theme.cfg\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/tools/store_install") {
    std::string repo, asset;
    if (!extract_json_string(body, "repo", repo) ||
        !extract_json_string(body, "asset", asset) ||
        repo.empty() || asset.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing repo or asset\"}");
      return;
    }
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "repo", repo.c_str());
    cJSON_AddStringToObject(req, "asset", asset.c_str());
    char *printed = cJSON_PrintUnformatted(req);
    std::string io_buf = printed ? printed : "";
    cJSON_free(printed);
    cJSON_Delete(req);
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_INSTALL_PAYLOAD_URL, io_buf, "", 60000);
    send_json(fd, ok ? 200 : 500,
              ok && !io_buf.empty()
                  ? io_buf
                  : "{\"ok\":false,\"message\":\"Store install failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/patches/sync") {
    std::string out;
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_SYNC_PATCHES, out, "", 60000);
    send_json(fd, ok ? 200 : 500,
              ok && !out.empty() ? out
                                 : "{\"ok\":false,\"message\":\"Patch sync failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/games/dump") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    std::string src;
    const std::string cands[] = {
        "/mnt/sandbox/pfsmnt/" + tid + "-app0-patch0-union",
        "/mnt/sandbox/pfsmnt/" + tid + "-app0-nest",
        "/user/app/" + tid,
        "/mnt/ext0/user/app/" + tid,
    };
    struct stat st {};
    for (const auto &c : cands) {
      if (::stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        src = c;
        break;
      }
    }
    if (src.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game path not found (launch game first for decrypted dump)\"}");
      return;
    }
    std::string dest_root = "/data/MaxHEN/dumps";
    if (::stat("/mnt/usb0", &st) == 0 && S_ISDIR(st.st_mode))
      dest_root = "/mnt/usb0/MaxHEN_dumps";
    (void)::mkdir(dest_root.c_str(), 0777);
    const std::string dest = dest_root + "/" + tid;
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", false, {{src, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"async\":true,\"dest\":\"" + json_escape(dest) +
                  "\",\"message\":\"Dumping " + json_escape(tid) + " in background\"}");
    return;
  }
  if (method == "POST" && path == "/api/games/launch") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
    const int rc = launch_app_by_tid(tid.c_str());
    send_json(fd, rc >= 0 ? 200 : 500,
              rc >= 0 ? "{\"ok\":true,\"message\":\"Launched\"}"
                      : "{\"ok\":false,\"message\":\"Launch failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/sprx") {
    std::string id, action;
    bool val = true;
    if (!extract_json_string(body, "id", id) ||
        !extract_json_string(body, "action", action)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id or action\"}");
      return;
    }
    (void)extract_json_bool(body, "value", val);
    max::sprx::SprxOperationResult res{};
    if (action == "enable")
      res = max::daemon::sprx_plugins::set_enabled(id, val);
    else if (action == "auto")
      res = max::daemon::sprx_plugins::set_auto_start(id, val);
    else
      res = max::daemon::sprx_plugins::load_now(id);
    send_json(fd, res.success ? 200 : 500,
              res.success ? "{\"ok\":true}"
                          : ("{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/config/raw") {
    std::string content;
    if (!extract_json_string(body, "content", content)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing content\"}");
      return;
    }
    const int out_fd = ::open("/data/MaxHEN/config.ini", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = out_fd >= 0 && write_all_fd(out_fd, content.data(), content.size());
    if (out_fd >= 0 && ::close(out_fd) != 0)
      ok = false;
    if (ok)
      (void)load_settings(true);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "GET" && path == "/api/saves/backups") {
    std::string json = "{\"ok\":true,\"backups\":[";
    bool first = true;
    struct BackupRoot { const char *root; const char *source; };
    const BackupRoot roots[] = {
      {"/mnt/usb0/MaxHEN/backups/savedata", "usb"},
      {"/mnt/usb0/ps5_savedata_backup", "usb"},
      {"/data/MaxHEN/backups/savedata", "local"},
    };
    for (const auto &br : roots) {
      DIR *ud = ::opendir(br.root);
      if (!ud) continue;
      struct dirent *ude = nullptr;
      while ((ude = ::readdir(ud)) != nullptr) {
        if (ude->d_name[0] == '.') continue;
        const std::string uid = ude->d_name;
        const std::string sd_dir = std::string(br.root) + "/" + uid + "/savedata";
        DIR *td = ::opendir(sd_dir.c_str());
        if (!td) continue;
        struct dirent *tde = nullptr;
        while ((tde = ::readdir(td)) != nullptr) {
          const std::string tid = tde->d_name;
          if (tid.size() != 9 || tid[0] == '.') continue;
          const std::string full = sd_dir + "/" + tid;
          struct stat st {};
          if (::stat(full.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
          const std::string meta_full = std::string(br.root) + "/" + uid + "/savedata_meta/" + tid;
          struct stat mst {};
          const bool has_meta = (::stat(meta_full.c_str(), &mst) == 0 && S_ISDIR(mst.st_mode));
          if (!first) json += ",";
          first = false;
          json += "{\"tid\":\"" + json_escape(tid) + "\",\"uid\":\"" + json_escape(uid) +
                  "\",\"source\":\"" + std::string(br.source) + "\",\"path\":\"" +
                  json_escape(full) + "\",\"meta_path\":\"" +
                  (has_meta ? json_escape(meta_full) : "") + "\",\"mtime\":" +
                  std::to_string(static_cast<long long>(st.st_mtime)) + "}";
        }
        ::closedir(td);
      }
      ::closedir(ud);
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/saves/restore") {
    std::string uid, tid, src_path, meta_path;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "path", src_path) ||
        !is_safe_segment(uid) || !is_valid_tid(tid) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid save restore parameters\"}");
      return;
    }
    (void)extract_json_string(body, "meta_path", meta_path);
    const std::string dst_sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + uid + "/savedata_meta/" + tid;
    struct stat st {};
    if (::stat(dst_sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      const std::string snap = "/data/MaxHEN/backups/savedata/.pre_restore/" + uid + "/savedata/" + tid;
      mkdirs_for_parent(snap);
      (void)copy_recursive(dst_sd, snap, true, false);
    }
    mkdirs_for_parent(dst_sd);
    std::vector<FsTaskItem> items;
    items.push_back({src_path, dst_sd});
    if (!meta_path.empty() && is_safe_abs_path(meta_path)) {
      mkdirs_for_parent(dst_md);
      items.push_back({meta_path, dst_md});
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/ps4mount/games") {
    int st_code = 200;
    std::string resp;
    if (!proxy_local_http(8770, "GET", "/api/games", "", st_code, resp)) {
      send_json(fd, 200, "{\"ok\":false,\"offline\":true,\"message\":\"ps4mount not running on :8770\"}");
      return;
    }
    send_json(fd, st_code, resp);
    return;
  }
  if (method == "POST" && path == "/api/ps4mount/action") {
    std::string endpoint;
    if (!extract_json_string(body, "endpoint", endpoint) ||
        (endpoint.rfind("/api/mount", 0) != 0 &&
         endpoint.rfind("/api/unmount", 0) != 0 &&
         endpoint.rfind("/api/rescan", 0) != 0 &&
         endpoint.rfind("/api/launch", 0) != 0 &&
         endpoint.rfind("/api/exclude", 0) != 0 &&
         endpoint.rfind("/api/include", 0) != 0)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid ps4mount endpoint\"}");
      return;
    }
    int st_code = 200;
    std::string resp;
    if (!proxy_local_http(8770, "POST", endpoint, "", st_code, resp)) {
      send_json(fd, 502, "{\"ok\":false,\"offline\":true,\"message\":\"ps4mount not reachable\"}");
      return;
    }
    if (endpoint.rfind("/api/unmount", 0) == 0) {
      (void)max::daemon::game_profiles::sync_all_save_vault();
    } else if (endpoint.rfind("/api/mount", 0) == 0 ||
               endpoint.rfind("/api/launch", 0) == 0) {
      const size_t q = endpoint.find("tid=");
      if (q != std::string::npos && q + 13 <= endpoint.size())
        max::daemon::game_profiles::sync_save_vault_for_tid(endpoint.substr(q + 4, 9), true);
    }
    send_json(fd, st_code, resp.empty() ? "{\"ok\":true}" : resp);
    return;
  }
  if (method == "POST" && path == "/api/system/backup_db") {
    std::string dest_root;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"/system_data/priv/mms/app.db", "/system_data/priv/mms/addcont.db"};
    for (const char *dbp : dbs) {
      struct stat st {};
      if (::stat(dbp, &st) == 0 && S_ISREG(st.st_mode)) {
        const char *bn = std::strrchr(dbp, '/');
        const std::string dst = dest_root + "/" + (bn ? bn + 1 : "db.bin");
        mkdirs_for_parent(dst);
        items.push_back({dbp, dst});
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No system DB files found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/system/diag_zip") {
    handle_system_diag_zip(fd);
    return;
  }
  if (method == "POST" && path == "/api/cheats/import_url") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN URLs are supported\"}");
      return;
    }
    const size_t sl = url.find_last_of('/');
    std::string fname = (sl == std::string::npos) ? "cheat_pack.zip" : url.substr(sl + 1);
    const size_t qm = fname.find('?');
    if (qm != std::string::npos) fname.resize(qm);
    if (fname.empty() || !is_safe_segment(fname)) fname = "cheat_pack.zip";
    const bool is_zip = (fname.size() > 4 && fname.substr(fname.size() - 4) == ".zip");
    (void)::mkdir("/data/MaxHEN/cheats", 0777);
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string dl_path = is_zip ? "/data/MaxHEN/tmp/cheat_pack.zip" : ("/data/MaxHEN/cheats/" + fname);
    std::string err;
    if (!download_http_pkg(url, dl_path, err, false)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    if (is_zip) {
      int cnt = 0;
      const bool uok = unzip_archive(dl_path, "/data/MaxHEN/cheats", cnt, err, false);
      (void)::unlink(dl_path.c_str());
      if (!uok) {
        send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"extracted\":" + std::to_string(cnt) + "}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"saved\":\"" + json_escape(dl_path) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/cheats/import_file") {
    std::string src_path;
    if (!extract_json_string(body, "path", src_path) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN/cheats", 0777);
    const bool is_zip = (src_path.size() > 4 && src_path.substr(src_path.size() - 4) == ".zip");
    std::string err;
    if (is_zip) {
      int cnt = 0;
      if (!unzip_archive(src_path, "/data/MaxHEN/cheats", cnt, err, false)) {
        send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"extracted\":" + std::to_string(cnt) + "}");
      return;
    }
    const size_t sl = src_path.find_last_of('/');
    const std::string fname = (sl == std::string::npos) ? "cheat.json" : src_path.substr(sl + 1);
    if (!is_safe_segment(fname)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid filename\"}");
      return;
    }
    const std::string dst = "/data/MaxHEN/cheats/" + fname;
    if (!copy_recursive(src_path, dst, true, false)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to copy cheat file\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"saved\":\"" + json_escape(dst) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/restore_db") {
    std::string src_dir;
    if (!extract_json_string(body, "src", src_dir) || !is_safe_abs_path(src_dir))
      src_dir = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"app.db", "addcont.db"};
    for (const char *name : dbs) {
      const std::string sp = src_dir + "/" + name;
      struct stat st {};
      if (::stat(sp.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        items.push_back({sp, std::string("/system_data/priv/mms/") + name});
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No DB backup found in " + json_escape(src_dir) + "\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/clean_tmp") {
    uint64_t freed = 0;
    const char *dirs[] = {"/data/MaxHEN/tmp"};
    for (const char *dpath : dirs) {
      DIR *d = ::opendir(dpath);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
          continue;
        const std::string fp = std::string(dpath) + "/" + de->d_name;
        struct stat st {};
        if (::lstat(fp.c_str(), &st) == 0) {
          freed += static_cast<uint64_t>(st.st_size);
          (void)remove_recursive(fp, false);
        }
      }
      ::closedir(d);
    }
    send_json(fd, 200, "{\"ok\":true,\"freed\":" + std::to_string(freed) + "}");
    return;
  }
  if (method == "POST" && path == "/api/tools/notify") {
    std::string msg;
    if (!extract_json_string(body, "message", msg) || msg.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing message\"}");
      return;
    }
    max_notify(true, "%s", msg.c_str());
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/media/list") {
    struct MediaItem {
      std::string name;
      std::string path;
      std::string type;
      uint64_t size = 0;
      long long mtime = 0;
    };
    std::vector<MediaItem> list;
    auto scan_media = [&](auto &self, const std::string &dir_path, const char *kind, int depth) -> void {
      if (depth > 4 || list.size() >= 300) return;
      DIR *d = ::opendir(dir_path.c_str());
      if (!d) return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr && list.size() < 300) {
        if (de->d_name[0] == '.') continue;
        const std::string full = dir_path + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
          self(self, full, kind, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
          const std::string nm = de->d_name;
          const size_t dot = nm.find_last_of('.');
          if (dot == std::string::npos) continue;
          std::string ext = nm.substr(dot);
          for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
          const bool ok_ext = (std::strcmp(kind, "photo") == 0)
              ? (ext == ".jpg" || ext == ".jpeg" || ext == ".png")
              : (ext == ".mp4" || ext == ".webm");
          if (ok_ext) {
            list.push_back({nm, full, kind, static_cast<uint64_t>(st.st_size),
                            static_cast<long long>(st.st_mtime)});
          }
        }
      }
      ::closedir(d);
    };
    scan_media(scan_media, "/user/av_contents/photo", "photo", 0);
    scan_media(scan_media, "/user/av_contents/video", "video", 0);
    std::sort(list.begin(), list.end(), [](const MediaItem &a, const MediaItem &b) {
      return a.mtime > b.mtime;
    });
    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0) json += ",";
      json += "{\"name\":\"" + json_escape(list[i].name) + "\",\"path\":\"" +
              json_escape(list[i].path) + "\",\"type\":\"" + list[i].type +
              "\",\"size\":" + std::to_string(list[i].size) +
              ",\"mtime\":" + std::to_string(list[i].mtime) + "}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/media/zip") {
    cJSON *root = cJSON_Parse(body.c_str());
    const cJSON *paths = root ? cJSON_GetObjectItemCaseSensitive(root, "paths") : nullptr;
    if (!paths || !cJSON_IsArray(paths) || cJSON_GetArraySize(paths) <= 0) {
      if (root) cJSON_Delete(root);
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No media paths selected\"}");
      return;
    }
    static std::atomic<uint64_t> g_mzip_seq{0};
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string zpath = "/data/MaxHEN/tmp/media_" +
                              std::to_string(g_mzip_seq.fetch_add(1, std::memory_order_relaxed)) + ".zip";
    mz_zip_archive za{};
    if (!mz_zip_writer_init_file(&za, zpath.c_str(), 0)) {
      cJSON_Delete(root);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot create zip\"}");
      return;
    }
    int added = 0;
    const int n = cJSON_GetArraySize(paths);
    for (int i = 0; i < n; ++i) {
      const cJSON *it = cJSON_GetArrayItem(paths, i);
      if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
      const std::string fp = it->valuestring;
      if (!is_safe_abs_path(fp)) continue;
      const size_t sl = fp.find_last_of('/');
      const std::string bn = (sl == std::string::npos) ? fp : fp.substr(sl + 1);
      if (mz_zip_writer_add_file(&za, bn.c_str(), fp.c_str(), nullptr, 0, MZ_NO_COMPRESSION))
        ++added;
    }
    const bool ok = added > 0 && mz_zip_writer_finalize_archive(&za);
    mz_zip_writer_end(&za);
    cJSON_Delete(root);
    if (!ok) {
      (void)::unlink(zpath.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to pack media zip\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(zpath) + "\",\"count\":" + std::to_string(added) + "}");
    return;
  }
  if (method == "GET" && path == "/api/fs/hex") {
    const std::string fpath = query_param(query, "path");
    const std::string off_s = query_param(query, "offset");
    if (!is_safe_abs_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    struct stat st {};
    if (::stat(fpath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
      return;
    }
    const uint64_t fsz = static_cast<uint64_t>(st.st_size);
    const uint64_t off = off_s.empty() ? 0ULL : std::strtoull(off_s.c_str(), nullptr, 10);
    const size_t want = (off < fsz) ? static_cast<size_t>(std::min<uint64_t>(4096ULL, fsz - off)) : 0u;
    std::vector<uint8_t> buf(want);
    if (want > 0) {
      const int in_fd = ::open(fpath.c_str(), O_RDONLY);
      if (in_fd < 0 || !read_at(in_fd, off, buf.data(), want)) {
        if (in_fd >= 0) ::close(in_fd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Read failed\"}");
        return;
      }
      ::close(in_fd);
    }
    static const char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(want * 2);
    for (uint8_t b : buf) {
      hex.push_back(kHex[b >> 4]);
      hex.push_back(kHex[b & 0xF]);
    }
    send_json(fd, 200,
              "{\"ok\":true,\"size\":" + std::to_string(fsz) +
                  ",\"offset\":" + std::to_string(off) +
                  ",\"hex\":\"" + hex + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/trophies/list") {
    std::string json = "{\"ok\":true,\"trophies\":[";
    bool first = true;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *hde = nullptr;
      while ((hde = ::readdir(hd)) != nullptr) {
        if (hde->d_name[0] == '.') continue;
        const std::string uid = hde->d_name;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string base = "/user/home/" + uid + "/" + sn;
          DIR *td = ::opendir(base.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            if (tde->d_name[0] == '.') continue;
            const std::string nm = tde->d_name;
            const std::string full = base + "/" + nm;
            struct stat st {};
            if (::stat(full.c_str(), &st) != 0) continue;
            if (!first) json += ",";
            first = false;
            json += "{\"uid\":\"" + json_escape(uid) + "\",\"kind\":\"" +
                    std::string(sn) + "\",\"name\":\"" + json_escape(nm) +
                    "\",\"path\":\"" + json_escape(full) + "\"}";
          }
          ::closedir(td);
        }
      }
      ::closedir(hd);
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/trophies/backup") {
    std::string dest_root;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/trophies";
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string src = std::string("/user/home/") + de->d_name + "/" + sn;
          struct stat st {};
          if (::stat(src.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            const std::string dst = dest_root + "/" + de->d_name + "/" + sn;
            mkdirs_for_parent(dst);
            items.push_back({src, dst});
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No trophy directories found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/shutdown_stack") {
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Stopping MaxHEN stack...\"}");
    daemon_request_stack_shutdown();
    return;
  }
  if (method == "POST" && path == "/api/system/emergency_poweroff") {
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Powering off cleanly...\"}");
    std::thread([]() {
      ::usleep(300000);
      perform_clean_poweroff();
    }).detach();
    return;
  }
  if (method == "POST" && path == "/api/system/emergency_reboot") {
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Rebooting...\"}");
    std::thread([]() {
      ::usleep(300000);
      ::sync();
      using RebootFn = int (*)();
      RebootFn fn = reinterpret_cast<RebootFn>(::dlsym(RTLD_DEFAULT, "sceKernelReboot"));
      if (fn) {
        (void)fn();
      }
      (void)::syscall(55, 0);
    }).detach();
    return;
  }
  if (method == "GET" && path == "/api/stats.json") {
    handle_info(fd);
    return;
  }
  if (method == "GET" && path == "/metrics") {
    int cpu_t = 0, soc_t = 0;
    (void)sceKernelGetCpuTemperature(&cpu_t);
    (void)sceKernelGetSocSensorTemperature(0, &soc_t);
    std::string gtid;
    int gappid = 0;
    const bool has_game = get_running_app_tid(gtid, gappid);
    MaxFpsSample fps_s{};
    const int fps_v = (max_fps_read(&fps_s) == 0 && fps_s.valid != 0)
                          ? static_cast<int>(fps_s.fps + 0.5f)
                          : 0;
    struct statvfs sv_d {}, sv_u {};
    const uint64_t df = (::statvfs("/data", &sv_d) == 0) ? static_cast<uint64_t>(sv_d.f_bavail) * sv_d.f_frsize : 0;
    const uint64_t uf = (::statvfs("/user", &sv_u) == 0) ? static_cast<uint64_t>(sv_u.f_bavail) * sv_u.f_frsize : 0;
    const long long up = g_start_time > 0 ? static_cast<long long>(std::time(nullptr) - g_start_time) : 0LL;
    std::string out =
        "# TYPE maxhen_cpu_temp_celsius gauge\nmaxhen_cpu_temp_celsius " + std::to_string(cpu_t) + "\n"
        "# TYPE maxhen_soc_temp_celsius gauge\nmaxhen_soc_temp_celsius " + std::to_string(soc_t) + "\n"
        "# TYPE maxhen_fps gauge\nmaxhen_fps " + std::to_string(fps_v) + "\n"
        "# TYPE maxhen_game_running gauge\nmaxhen_game_running " + std::string(has_game ? "1" : "0") + "\n"
        "# TYPE maxhen_data_free_bytes gauge\nmaxhen_data_free_bytes " + std::to_string(df) + "\n"
        "# TYPE maxhen_user_free_bytes gauge\nmaxhen_user_free_bytes " + std::to_string(uf) + "\n"
        "# TYPE maxhen_uptime_seconds counter\nmaxhen_uptime_seconds " + std::to_string(up) + "\n"
        "# TYPE maxhen_ps4mount_active gauge\nmaxhen_ps4mount_active " + std::string(is_port_open_local(8770) ? "1" : "0") + "\n";
    send_response(fd, 200, "OK", "text/plain; version=0.0.4; charset=utf-8", out.data(), out.size());
    return;
  }
  if (method == "GET" && path == "/api/system/speedtest_dl") {
    const std::string mb_s = query_param(query, "mb");
    uint64_t mb = mb_s.empty() ? 16ULL : std::strtoull(mb_s.c_str(), nullptr, 10);
    if (mb < 1ULL) mb = 1ULL;
    if (mb > 64ULL) mb = 64ULL;
    const uint64_t total = mb * 1024ULL * 1024ULL;
    char hdr[256];
    const int hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
        "Content-Length: %llu\r\nCache-Control: no-store\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        static_cast<unsigned long long>(total));
    if (hn > 0 && !write_all_fd(fd, hdr, static_cast<size_t>(hn)))
      return;
    std::vector<char> buf(kIoBufBytes, 'O');
    uint64_t rem = total;
    while (rem > 0) {
      const size_t chunk = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
      size_t off = 0;
      while (off < chunk) {
        const ssize_t w = send(fd, buf.data() + off, chunk - off, 0);
        if (w <= 0) return;
        off += static_cast<size_t>(w);
      }
      rem -= chunk;
    }
    return;
  }
  if (method == "GET" && path == "/api/system/mounts") {
    const char *cands[] = {"/", "/data", "/user", "/system", "/system_ex",
                           "/mnt/usb0", "/mnt/usb1", "/mnt/ext0", "/mnt/ext1"};
    struct stat st_mnt {};
    const bool has_mnt = (::stat("/mnt", &st_mnt) == 0);
    std::string json = "{\"ok\":true,\"mounts\":[";
    bool first = true;
    for (const char *mp : cands) {
      struct stat st {};
      if (::stat(mp, &st) != 0 || !S_ISDIR(st.st_mode))
        continue;
      if (std::strncmp(mp, "/mnt/", 5) == 0 && has_mnt && st.st_dev == st_mnt.st_dev)
        continue;
      struct statvfs sv {};
      if (::statvfs(mp, &sv) != 0 || sv.f_blocks == 0)
        continue;
      const uint64_t tot = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
      const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
      if (!first) json += ",";
      first = false;
      json += "{\"path\":\"" + std::string(mp) + "\",\"total\":" +
              std::to_string(tot) + ",\"free\":" + std::to_string(avail) + "}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/fs/search") {
    const std::string root = query_param(query, "root");
    const std::string q_raw = query_param(query, "q");
    const std::string min_mb_s = query_param(query, "min_mb");
    if (!is_safe_abs_path(root)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid root\"}");
      return;
    }
    std::string q = q_raw;
    for (char &c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const uint64_t min_bytes = min_mb_s.empty() ? 0ULL : std::strtoull(min_mb_s.c_str(), nullptr, 10) * 1024ULL * 1024ULL;
    std::string json = "{\"ok\":true,\"items\":[";
    bool first = true;
    size_t count = 0;
    auto walk = [&](auto &self, const std::string &dir_p, int depth) -> void {
      if (depth > 6 || count >= 150) return;
      DIR *d = ::opendir(dir_p.c_str());
      if (!d) return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr && count < 150) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
          continue;
        const std::string full = (dir_p == "/" ? "/" : dir_p + "/") + de->d_name;
        if (full == "/dev" || full == "/proc") continue;
        struct stat st {};
        if (::lstat(full.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue;
        const bool is_dir = S_ISDIR(st.st_mode);
        const uint64_t sz = is_dir ? 0ULL : static_cast<uint64_t>(st.st_size);
        std::string nm_l = de->d_name;
        for (char &c : nm_l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool match_q = q.empty() || (nm_l.find(q) != std::string::npos);
        const bool match_sz = (min_bytes == 0ULL) || (!is_dir && sz >= min_bytes);
        if (match_q && match_sz && (!q.empty() || min_bytes > 0ULL)) {
          if (!first) json += ",";
          first = false;
          ++count;
          json += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
                  json_escape(full) + "\",\"size\":" + std::to_string(sz) +
                  ",\"dir\":" + (is_dir ? "true" : "false") + "}";
        }
        if (is_dir) self(self, full, depth + 1);
      }
      ::closedir(d);
    };
    walk(walk, root, 0);
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/store/fetch") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN feed URLs are supported\"}");
      return;
    }
    static std::atomic<uint64_t> g_feed_seq{0};
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/feed_" +
                              std::to_string(g_feed_seq.fetch_add(1, std::memory_order_relaxed)) + ".json";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      (void)::unlink(tmp_p.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    struct stat st {};
    std::string raw;
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 2 * 1024 * 1024) {
      const int ffd = ::open(tmp_p.c_str(), O_RDONLY);
      if (ffd >= 0) {
        raw.resize(static_cast<size_t>(st.st_size));
        if (!raw.empty() && !read_at(ffd, 0, raw.data(), raw.size()))
          raw.clear();
        ::close(ffd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    if (raw.empty()) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Feed empty or too large\"}");
      return;
    }
    send_json(fd, 200, raw);
    return;
  }

  if (method == "GET" && path == "/api/klog/tail") {
    uint64_t since = 0;
    const std::string sq = query_param(query, "since");
    if (!sq.empty())
      since = std::strtoull(sq.c_str(), nullptr, 10);
    uint64_t out_seq = since;
    const std::string txt = max::daemon::klog::tail(since, 65536, out_seq);
    std::string j = "{\"ok\":true,\"klog_open\":";
    j += max::daemon::klog::is_klog_open() ? "true" : "false";
    j += ",\"tcp_enabled\":";
    j += max::daemon::klog::is_tcp_enabled() ? "true" : "false";
    j += ",\"seq\":" + std::to_string(out_seq) + ",\"text\":\"" +
         json_escape(txt) + "\"}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/klog/tcp") {
    bool en = false;
    if (!extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing enabled\"}");
      return;
    }
    max::daemon::klog::set_tcp_enabled(en);
    (void)update_settings_kv({{"logging.klog_server_enabled", en ? "1" : "0"}});
    send_json(fd, 200, en ? "{\"ok\":true,\"tcp_enabled\":true}" : "{\"ok\":true,\"tcp_enabled\":false}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/status") {
    send_json(fd, 200, max::daemon::gdrive::status_json());
    return;
  }
  if (method == "POST" && path == "/api/gdrive/config") {
    std::string cid, csec, msg;
    (void)extract_json_string(body, "client_id", cid);
    (void)extract_json_string(body, "client_secret", csec);
    const bool ok = max::daemon::gdrive::save_config(cid, csec, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auto_sync") {
    bool enabled = false;
    int interval_min = 10;
    std::string msg;
    (void)extract_json_bool(body, "enabled", enabled);
    (void)extract_json_int(body, "interval_min", interval_min);
    const bool ok = max::daemon::gdrive::set_auto_sync(enabled, interval_min, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auth") {
    std::string out_json, err;
    if (max::daemon::gdrive::start_device_auth(out_json, err)) {
      send_json(fd, 200, out_json);
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/disconnect") {
    std::string msg;
    const bool ok = max::daemon::gdrive::disconnect(msg);
    send_json(fd, 200,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/files") {
    std::string files_json, err;
    if (max::daemon::gdrive::list_backups_json(files_json, err)) {
      if (!files_json.empty() && files_json.front() == '{') {
        send_json(fd, 200, "{\"ok\":true," + files_json.substr(1));
      } else {
        send_json(fd, 200, "{\"ok\":true,\"files\":[]}");
      }
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/backup") {
    std::string uid, tid, msg;
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (!valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    const std::string p_prospero = "/user/home/" + uid + "/savedata_prospero/" + tid;
    const std::string p_prospero_meta = "/user/home/" + uid + "/savedata_prospero_meta/" + tid;
    const std::string p_ps4 = "/user/home/" + uid + "/savedata/" + tid;
    auto is_dir = [](const std::string &p) {
      struct stat pst {};
      return ::stat(p.c_str(), &pst) == 0 && S_ISDIR(pst.st_mode);
    };
    const std::string src_dir = is_dir(p_prospero)
                                    ? p_prospero
                                    : (is_dir(p_prospero_meta) ? p_prospero_meta : p_ps4);
    const std::string archive =
        tid + "_" + uid + "_" + std::to_string(static_cast<long long>(std::time(nullptr))) + ".tar";
    const bool ok = max::daemon::gdrive::backup_dir(src_dir, archive, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/restore") {
    std::string file_id, uid, tid, msg;
    (void)extract_json_string(body, "file_id", file_id);
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (file_id.empty() || !valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid file_id, uid, or tid\"}");
      return;
    }
    const std::string dest_dir =
        (tid.rfind("PPSA", 0) == 0)
            ? ("/user/home/" + uid + "/savedata_prospero/" + tid)
            : ("/user/home/" + uid + "/savedata/" + tid);
    const bool ok = max::daemon::gdrive::restore_backup(file_id, dest_dir, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/saves/profiles") {
    std::string j = "{\"ok\":true,\"profiles\":[";
    bool first = true;
    DIR *d = ::opendir("/user/home");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.')
          continue;
        const std::string full = std::string("/user/home/") + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
          if (!first) j += ",";
          first = false;
          j += "\"" + json_escape(de->d_name) + "\"";
        }
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/saves/copy_profile") {
    std::string src_uid, dst_uid, tid;
    if (!extract_json_string(body, "src_uid", src_uid) ||
        !extract_json_string(body, "dst_uid", dst_uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(src_uid) || !is_safe_segment(dst_uid) ||
        !is_valid_tid(tid) || src_uid == dst_uid) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid profile copy parameters\"}");
      return;
    }
    const std::string src_sd = "/user/home/" + src_uid + "/savedata/" + tid;
    const std::string src_md = "/user/home/" + src_uid + "/savedata_meta/" + tid;
    struct stat st {};
    if (::stat(src_sd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Source savedata not found\"}");
      return;
    }
    const std::string dst_sd = "/user/home/" + dst_uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + dst_uid + "/savedata_meta/" + tid;
    if (::stat(dst_sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      const std::string snap = "/data/MaxHEN/backups/savedata/.pre_copy/" + dst_uid + "/savedata/" + tid;
      mkdirs_for_parent(snap);
      (void)copy_recursive(dst_sd, snap, true, false);
    }
    mkdirs_for_parent(dst_sd);
    std::vector<FsTaskItem> items;
    items.push_back({src_sd, dst_sd});
    if (::stat(src_md.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      mkdirs_for_parent(dst_md);
      items.push_back({src_md, dst_md});
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/mem/status") {
    std::string tid;
    int appid = 0;
    const bool has_game = get_running_app_tid(tid, appid);
    const int gpid = has_game ? get_game_pid() : -1;
    const auto freezes = max::daemon::mem_scan::list_freezes();
    std::string j = "{\"ok\":true,\"pid\":" + std::to_string(gpid) +
                    ",\"title_id\":\"" + json_escape(tid) + "\",\"freezes\":[";
    for (size_t i = 0; i < freezes.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx",
                    static_cast<unsigned long long>(freezes[i].addr));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"type\":\"" +
           max::daemon::mem_scan::value_type_name(freezes[i].type) +
           "\",\"value\":\"" + json_escape(freezes[i].value_str) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/scan") {
    std::string tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid type or value\"}");
      return;
    }
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    const int gpid = get_game_pid();
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game PID unavailable\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::initial_scan(gpid, vt, val, hits, total, base, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) +
                    ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/next") {
    std::string cstr, val;
    max::daemon::mem_scan::NextCmp cmp{};
    if (!extract_json_string(body, "cmp", cstr) ||
        !max::daemon::mem_scan::parse_next_cmp(cstr, cmp)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid comparison\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::next_scan(gpid, cmp, val, hits, total, base, err)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) + ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/write") {
    std::string addr_s, tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid parameters\"}");
      return;
    }
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1 || addr == 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string err;
    if (!max::daemon::mem_scan::write_value(gpid, addr, vt, val, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/freeze") {
    std::string addr_s, tstr, val;
    bool en = false;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_bool(body, "enable", en) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid freeze parameters\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    max::daemon::mem_scan::set_freeze(gpid, addr, vt, val, en);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/export") {
    std::string addr_s, tstr, val, cname;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid export parameters\"}");
      return;
    }
    (void)extract_json_string(body, "name", cname);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string out_path, err;
    if (!max::daemon::mem_scan::export_cheat_json(tid, "01.00", cname, addr, vt, val, out_path, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(out_path) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/system/check_update") {
    std::string out;
    if (!IPC_Client::get_instance(true).check_update(out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update check failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/system/sync_clock") {
    static constexpr const char *kNtpServers[] = {"216.239.35.0", "216.239.35.4"};
    int64_t unix_sec = 0;
    for (const char *srv : kNtpServers) {
      const int s = ::socket(AF_INET, SOCK_DGRAM, 0);
      if (s < 0)
        continue;
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(123);
      uint8_t pkt[48]{};
      pkt[0] = 0x1b;
      bool ok = (::inet_pton(AF_INET, srv, &addr.sin_addr) == 1) &&
                (::sendto(s, pkt, sizeof(pkt), 0,
                          reinterpret_cast<const sockaddr *>(&addr),
                          sizeof(addr)) == static_cast<ssize_t>(sizeof(pkt)));
      struct pollfd pfd{s, POLLIN, 0};
      ok = ok && (::poll(&pfd, 1, 2000) == 1) &&
           (::recv(s, pkt, sizeof(pkt), 0) == static_cast<ssize_t>(sizeof(pkt)));
      ::close(s);
      if (ok && (pkt[0] & 7) == 4 && pkt[1] != 0) {
        const uint32_t stamp = (static_cast<uint32_t>(pkt[40]) << 24) |
                               (static_cast<uint32_t>(pkt[41]) << 16) |
                               (static_cast<uint32_t>(pkt[42]) << 8) |
                               static_cast<uint32_t>(pkt[43]);
        const int64_t sec = static_cast<int64_t>(stamp) - 2208988800LL;
        if (sec > 1700000000LL) {
          unix_sec = sec;
          break;
        }
      }
    }
    if (unix_sec <= 0) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"NTP time server unreachable\"}");
      return;
    }
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(unix_sec);
    tv.tv_usec = 0;
    if (::settimeofday(&tv, nullptr) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"settimeofday failed\"}");
      return;
    }
    char utc[64]{};
    const time_t t = static_cast<time_t>(unix_sec);
    struct tm tm_utc {};
    (void)::gmtime_r(&t, &tm_utc);
    std::snprintf(utc, sizeof(utc), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    send_json(fd, 200, "{\"ok\":true,\"unix\":" + std::to_string(unix_sec) + ",\"utc\":\"" + std::string(utc) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/eject_disc") {
    const int cfd = ::open("/dev/cd0", O_RDONLY | O_NONBLOCK);
    if (cfd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Could not open /dev/cd0\"}");
      return;
    }
    constexpr unsigned long kCdIocEject = 0x20006318UL;
    const int rc = ::ioctl(cfd, kCdIocEject);
    ::close(cfd);
    if (rc != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Disc eject ioctl failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/apply_update") {
    const char *kUpdPath = "/data/MaxHEN/updates/MaxHEN.elf";
    struct stat st {};
    if (::stat(kUpdPath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 64 * 1024 * 1024) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No staged MaxHEN.elf update found\"}");
      return;
    }
    const int ufd = ::open(kUpdPath, O_RDONLY);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot open staged update\"}");
      return;
    }
    std::vector<uint8_t> elf(static_cast<size_t>(st.st_size));
    const bool read_ok = read_at(ufd, 0, elf.data(), elf.size());
    ::close(ufd);
    if (!read_ok) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to read staged update\"}");
      return;
    }
    if (!elfldr_remote_available()) {
      send_json(fd, 503, "{\"ok\":false,\"message\":\"ELF loader on :9021 is not available\"}");
      return;
    }
    if (!elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf.data(), elf.size())) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to send update ELF to :9021\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/download_update") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing url\"}");
      return;
    }
    std::string out;
    if (!IPC_Client::get_instance(true).download_update(url, out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update download failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/remote/list") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN share URLs are supported\"}");
      return;
    }
    if (url.back() != '/') {
      const size_t sl = url.find_last_of('/');
      if (sl == std::string::npos || url.find('.', sl) == std::string::npos)
        url += '/';
    }
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/remote_dir.html";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 512 * 1024) {
      const int hfd = ::open(tmp_p.c_str(), O_RDONLY);
      if (hfd >= 0) {
        html.resize(static_cast<size_t>(st.st_size));
        if (!html.empty() && !read_at(hfd, 0, html.data(), html.size()))
          html.clear();
        ::close(hfd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    std::string j = "{\"ok\":true,\"url\":\"" + json_escape(url) + "\",\"entries\":[";
    bool first = true;
    size_t pos = 0;
    int count = 0;
    while (count < 300) {
      const size_t hp = html.find("href=\"", pos);
      if (hp == std::string::npos) break;
      const size_t q2 = html.find('"', hp + 6);
      if (q2 == std::string::npos) break;
      std::string href = html.substr(hp + 6, q2 - (hp + 6));
      pos = q2 + 1;
      if (href.empty() || href[0] == '?' || href[0] == '#' || href == "../" || href == "./" || href == "/")
        continue;
      const bool is_dir = (href.back() == '/');
      std::string full_url = href;
      if (href.rfind("http://", 0) != 0) {
        if (href[0] == '/') {
          const size_t host_end = url.find('/', 7);
          full_url = (host_end == std::string::npos ? url : url.substr(0, host_end)) + href;
        } else {
          full_url = url + href;
        }
      }
      if (!first) j += ",";
      first = false;
      ++count;
      j += "{\"name\":\"" + json_escape(href) + "\",\"url\":\"" +
           json_escape(full_url) + "\",\"is_dir\":" +
           (is_dir ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/mem/aob") {
    std::string pat;
    bool exec_only = true;
    if (!extract_json_string(body, "pattern", pat) || pat.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing AOB pattern\"}");
      return;
    }
    (void)extract_json_bool(body, "exec_only", exec_only);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::aob_scan(gpid, pat, exec_only, hits, total, base, err)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) + ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/cheats/auto_adopt") {
    std::string cpath, tid;
    if (!extract_json_string(body, "path", cpath) || !is_safe_abs_path(cpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid cheat file path\"}");
      return;
    }
    int appid = 0;
    if (!extract_json_string(body, "title_id", tid) || tid.size() != 9) {
      if (!get_running_app_tid(tid, appid)) {
        send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game to adopt for\"}");
        return;
      }
    }
    const int gpid = get_game_pid();
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game PID unavailable\"}");
      return;
    }
    std::string out_path, err;
    size_t reloc = 0, total_mods = 0;
    if (!max::daemon::mem_scan::adopt_cheat_json(gpid, tid, cpath, out_path,
                                                 reloc, total_mods, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"path\":\"" + json_escape(out_path) +
                  "\",\"relocated\":" + std::to_string(reloc) +
                  ",\"total\":" + std::to_string(total_mods) + "}");
    return;
  }

  if (method == "GET" && path == "/api/dlqueue/list") {
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    std::string j = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < g_dlq.size(); ++i) {
      if (i > 0) j += ",";
      const auto &it = g_dlq[i];
      uint64_t cur_sz = 0;
      struct stat st {};
      if (::stat(it.dest.c_str(), &st) == 0 && st.st_size > 0)
        cur_sz = static_cast<uint64_t>(st.st_size);
      j += "{\"id\":" + std::to_string(it.id) +
           ",\"name\":\"" + json_escape(it.name) +
           "\",\"url\":\"" + json_escape(it.url) +
           "\",\"status\":\"" + json_escape(it.status) +
           "\",\"error\":\"" + json_escape(it.error) +
           "\",\"bytes\":" + std::to_string(cur_sz) +
           ",\"auto_install\":" + (it.auto_install ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/add") {
    std::string urls_txt;
    if (!extract_json_string(body, "urls", urls_txt) || urls_txt.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing urls\"}");
      return;
    }
    bool auto_install = true;
    bool delete_after = false;
    (void)extract_json_bool(body, "auto_install", auto_install);
    (void)extract_json_bool(body, "delete_after", delete_after);

    int added = 0;
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      size_t p = 0;
      while (p < urls_txt.size()) {
        size_t e = urls_txt.find('\n', p);
        if (e == std::string::npos) e = urls_txt.size();
        std::string u = urls_txt.substr(p, e - p);
        while (!u.empty() && (u.back() == '\r' || u.back() == ' ' || u.back() == '\t'))
          u.pop_back();
        size_t s = 0;
        while (s < u.size() && (u[s] == ' ' || u[s] == '\t')) ++s;
        if (s > 0) u = u.substr(s);
        if (u.rfind("http://", 0) == 0) {
          const size_t sl = u.find_last_of('/');
          const std::string nm = sanitize_pkg_name(
              sl == std::string::npos ? "remote.pkg" : u.substr(sl + 1));
          DlQueueItem it{};
          it.id = g_dlq_next_id++;
          it.url = u;
          it.name = nm;
          it.dest = std::string(kPkgStageDir) + "/" + nm;
          it.auto_install = auto_install;
          it.delete_after = delete_after;
          g_dlq.push_back(std::move(it));
          ++added;
        }
        p = e + 1;
      }
      if (added > 0)
        ensure_dlq_worker_locked();
    }
    if (added == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No valid http:// URLs found\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"added\":" + std::to_string(added) + "}");
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/remove") {
    std::string id_s;
    if (!extract_json_string(body, "id", id_s)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id\"}");
      return;
    }
    const uint64_t tid_n = std::strtoull(id_s.c_str(), nullptr, 10);
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    for (auto it = g_dlq.begin(); it != g_dlq.end(); ++it) {
      if (it->id == tid_n) {
        if (it->status == "downloading") {
          it->cancelled = true;
        } else {
          g_dlq.erase(it);
        }
        break;
      }
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/clear") {
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    g_dlq.erase(std::remove_if(g_dlq.begin(), g_dlq.end(),
                               [](const DlQueueItem &it) {
                                 return it.status == "done" ||
                                        it.status == "error" ||
                                        it.status == "cancelled";
                               }),
                g_dlq.end());
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "GET" && path == "/api/klog/crashes") {
    std::string j = "{\"ok\":true,\"crashes\":[";
    bool first = true;
    DIR *d = ::opendir("/data/MaxHEN/crashes");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string("/data/MaxHEN/crashes/") + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
             json_escape(full) + "\",\"size\":" + std::to_string(st.st_size) +
             ",\"mtime\":" + std::to_string(st.st_mtime) + "}";
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/klog/snapshot") {
    const std::string p = max::daemon::klog::capture_crash_snapshot("manual snapshot");
    if (p.empty()) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write crash snapshot\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(p) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/trophies/restore") {
    std::string src_root;
    if (!extract_json_string(body, "src", src_root) || !is_safe_abs_path(src_root))
      src_root = "/data/MaxHEN/backups/trophies";
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir(src_root.c_str());
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string src = src_root + "/" + de->d_name + "/" + sn;
          struct stat st {};
          if (::stat(src.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            const std::string dst = std::string("/user/home/") + de->d_name + "/" + sn;
            mkdirs_for_parent(dst);
            items.push_back({src, dst});
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No backed-up trophies found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), true, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Restoring trophies in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/trophies/delete") {
    std::string tpath;
    if (!extract_json_string(body, "path", tpath) || !is_safe_abs_path(tpath) ||
        tpath.rfind("/user/home/", 0) != 0 ||
        (tpath.find("/trophy2/") == std::string::npos &&
         tpath.find("/trophy/") == std::string::npos)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid trophy path\"}");
      return;
    }
    if (!remove_recursive(tpath)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to remove trophy folder\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "GET" && path == "/api/storage/analyze") {
    std::string j = "{\"ok\":true,\"mounts\":[";
    const char *mpaths[] = {"/data", "/user", "/mnt/usb0", "/mnt/usb1"};
    bool first_m = true;
    for (const char *mp : mpaths) {
      struct statvfs sv {};
      if (::statvfs(mp, &sv) != 0 || sv.f_blocks == 0) continue;
      if (!first_m) j += ",";
      first_m = false;
      const uint64_t total_mb =
          (static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize) / (1024ULL * 1024ULL);
      const uint64_t free_mb =
          (static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize) / (1024ULL * 1024ULL);
      j += "{\"path\":\"" + std::string(mp) + "\",\"total_mb\":" +
           std::to_string(total_mb) + ",\"free_mb\":" + std::to_string(free_mb) + "}";
    }
    j += "],\"orphans\":[";
    bool first_o = true;
    const char *scan_dirs[] = {"/data/pkg", "/user/download", "/data/MaxHEN/tmp", "/data/MaxHEN/crashes"};
    for (const char *sd : scan_dirs) {
      DIR *d = ::opendir(sd);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string(sd) + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!first_o) j += ",";
        first_o = false;
        j += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
             json_escape(full) + "\",\"size_mb\":" +
             std::to_string(static_cast<uint64_t>(st.st_size) / (1024ULL * 1024ULL)) +
             ",\"size\":" + std::to_string(st.st_size) + "}";
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/storage/clean_orphans") {
    uint64_t freed = 0;
    int removed = 0;
    const char *clean_dirs[] = {"/data/MaxHEN/tmp", "/data/MaxHEN/crashes"};
    for (const char *cd : clean_dirs) {
      DIR *d = ::opendir(cd);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string(cd) + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          if (::unlink(full.c_str()) == 0) {
            freed += static_cast<uint64_t>(st.st_size);
            ++removed;
          }
        }
      }
      ::closedir(d);
    }
    send_json(fd, 200,
              "{\"ok\":true,\"removed\":" + std::to_string(removed) +
                  ",\"freed_mb\":" + std::to_string(freed / (1024ULL * 1024ULL)) + "}");
    return;
  }

  if (method == "POST" && path == "/api/storage/bench") {
    std::string target_dir = "/data/MaxHEN";
    (void)extract_json_string(body, "dir", target_dir);
    if (!is_safe_abs_path(target_dir))
      target_dir = "/data/MaxHEN";
    const std::string bfile = target_dir + "/.maxhen_bench.tmp";
    constexpr size_t kBenchBytes = 16u * 1024u * 1024u;
    std::vector<char> blk(256u * 1024u, 0x5A);
    struct timespec t0 {}, t1 {}, t2 {};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int wfd = ::open(bfile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (wfd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot write benchmark file\"}");
      return;
    }
    size_t left = kBenchBytes;
    bool wok = true;
    while (left > 0) {
      const size_t n = std::min(left, blk.size());
      if (!write_all_fd(wfd, blk.data(), n)) { wok = false; break; }
      left -= n;
    }
    (void)::fsync(wfd);
    ::close(wfd);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!wok) {
      (void)::unlink(bfile.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Disk write failed\"}");
      return;
    }
    const int rfd = ::open(bfile.c_str(), O_RDONLY);
    if (rfd >= 0) {
      while (::read(rfd, blk.data(), blk.size()) > 0) {}
      ::close(rfd);
    }
    clock_gettime(CLOCK_MONOTONIC, &t2);
    (void)::unlink(bfile.c_str());
    const double wsec = std::max(0.001, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
    const double rsec = std::max(0.001, (t2.tv_sec - t1.tv_sec) + (t2.tv_nsec - t1.tv_nsec) / 1e9);
    const double w_mbps = (static_cast<double>(kBenchBytes) / (1024.0 * 1024.0)) / wsec;
    const double r_mbps = (static_cast<double>(kBenchBytes) / (1024.0 * 1024.0)) / rsec;
    char out[160]{};
    std::snprintf(out, sizeof(out),
                  "{\"ok\":true,\"write_mbps\":%.1f,\"read_mbps\":%.1f}",
                  w_mbps, r_mbps);
    send_json(fd, 200, out);
    return;
  }

  if (method == "GET" && path == "/api/saves/live") {
    std::string j = "{\"ok\":true,\"saves\":[";
    bool first = true;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *ude = nullptr;
      while ((ude = ::readdir(hd)) != nullptr) {
        if (ude->d_name[0] == '.') continue;
        const std::string uid = ude->d_name;
        for (const char *sub : {"savedata_prospero", "savedata"}) {
          const std::string sd_root = "/user/home/" + uid + "/" + sub;
          DIR *sd = ::opendir(sd_root.c_str());
          if (!sd) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(sd)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string full = sd_root + "/" + tid;
            struct stat st {};
            if (::stat(full.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            const std::string vpath = "/data/MaxHEN/save_vault/" + uid + "/" + tid + "/" + sub;
            const std::string vpath_legacy = "/data/MaxHEN/save_vault/" + uid + "/" + tid + "/savedata";
            struct stat vst {};
            const bool in_vault =
                (::stat(vpath.c_str(), &vst) == 0 && S_ISDIR(vst.st_mode)) ||
                (::stat(vpath_legacy.c_str(), &vst) == 0 && S_ISDIR(vst.st_mode));
            const char *plat = (std::strcmp(sub, "savedata_prospero") == 0 || tid.rfind("PPSA", 0) == 0) ? "PS5" : "PS4";
            if (!first) j += ",";
            first = false;
            j += "{\"uid\":\"" + json_escape(uid) + "\",\"tid\":\"" + json_escape(tid) +
                 "\",\"platform\":\"" + plat + "\",\"path\":\"" + json_escape(full) +
                 "\",\"in_vault\":" + (in_vault ? "true" : "false") +
                 ",\"mtime\":" + std::to_string(static_cast<long long>(st.st_mtime)) + "}";
          }
          ::closedir(sd);
        }
      }
      ::closedir(hd);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/saves/delete_live") {
    std::string uid, tid;
    bool keep_vault = true;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(uid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    (void)extract_json_bool(body, "keep_vault", keep_vault);
    if (keep_vault)
      max::daemon::game_profiles::sync_save_vault_for_tid(tid, false);
    const std::string sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string md = "/user/home/" + uid + "/savedata_meta/" + tid;
    const bool ok = remove_recursive(sd);
    (void)remove_recursive(md);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false,\"message\":\"Delete failed\"}");
    return;
  }

  if (method == "GET" && path == "/api/saves/scan_usb_ps4") {
    std::string j = "{\"ok\":true,\"items\":[";
    bool first = true;
    auto emit_save = [&](const std::string &tid, const std::string &src_path,
                         const std::string &meta_path, const std::string &label) {
      if (!first) j += ",";
      first = false;
      j += "{\"tid\":\"" + json_escape(tid) + "\",\"path\":\"" +
           json_escape(src_path) + "\",\"meta_path\":\"" +
           json_escape(meta_path) + "\",\"label\":\"" +
           json_escape(label) + "\",\"platform\":\"" +
           std::string(tid.rfind("CUSA", 0) == 0 ? "PS4" : "PS5") + "\"}";
    };
    const char *usbs[] = {"/mnt/usb0", "/mnt/usb1"};
    for (const char *usb : usbs) {
      // Standard PS4 USB export: /mnt/usbX/PS4/SAVEDATA/<acct_id>/<CUSAxxxxx>/
      const std::string ps4_root = std::string(usb) + "/PS4/SAVEDATA";
      DIR *ad = ::opendir(ps4_root.c_str());
      if (ad) {
        struct dirent *ade = nullptr;
        while ((ade = ::readdir(ad)) != nullptr) {
          if (ade->d_name[0] == '.') continue;
          const std::string ap = ps4_root + "/" + ade->d_name;
          DIR *td = ::opendir(ap.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string sp = ap + "/" + tid;
            struct stat st {};
            if (::stat(sp.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
              emit_save(tid, sp, "", std::string("PS4 USB (") + ade->d_name + ")");
          }
          ::closedir(td);
        }
        ::closedir(ad);
      }
      // MaxHEN / ps5_savedata_backup USB layout
      const char *subs[] = {"/MaxHEN/backups/savedata", "/ps5_savedata_backup", "/MaxHEN/save_vault"};
      for (const char *sub : subs) {
        const std::string root = std::string(usb) + sub;
        DIR *ud = ::opendir(root.c_str());
        if (!ud) continue;
        struct dirent *ude = nullptr;
        while ((ude = ::readdir(ud)) != nullptr) {
          if (ude->d_name[0] == '.') continue;
          const std::string sd = root + "/" + ude->d_name + "/savedata";
          DIR *td = ::opendir(sd.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string sp = sd + "/" + tid;
            struct stat st {};
            if (::stat(sp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              const std::string mp = root + "/" + ude->d_name + "/savedata_meta/" + tid;
              struct stat mst {};
              emit_save(tid, sp, (::stat(mp.c_str(), &mst) == 0 && S_ISDIR(mst.st_mode)) ? mp : "",
                        std::string("USB Backup (") + ude->d_name + ")");
            }
          }
          ::closedir(td);
        }
        ::closedir(ud);
      }
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/saves/import_ps4") {
    std::string uid, tid, src_path, meta_path;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "path", src_path) ||
        !is_safe_segment(uid) || !is_valid_tid(tid) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid, tid, or source path\"}");
      return;
    }
    (void)extract_json_string(body, "meta_path", meta_path);
    const std::string dst_sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + uid + "/savedata_meta/" + tid;
    mkdirs_for_parent(dst_sd);
    if (!copy_recursive(src_path, dst_sd, true)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to copy save into PS5 savedata\"}");
      return;
    }
    if (!meta_path.empty() && is_safe_abs_path(meta_path)) {
      mkdirs_for_parent(dst_md);
      (void)copy_recursive(meta_path, dst_md, true);
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, false);
    send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\",\"uid\":\"" + json_escape(uid) + "\"}");
    return;
  }

  if (method == "GET" && path == "/api/saves/vault") {
    send_json(fd, 200, max::daemon::game_profiles::get_save_vault_json());
    return;
  }

  if (method == "POST" && path == "/api/saves/vault_sync") {
    std::string tid;
    if (extract_json_string(body, "tid", tid) && is_valid_tid(tid)) {
      max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
      send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\"}");
      return;
    }
    const int n = max::daemon::game_profiles::sync_all_save_vault();
    send_json(fd, 200, "{\"ok\":true,\"synced\":" + std::to_string(n) + "}");
    return;
  }

  if (method == "POST" && path == "/api/system/open_browser") {
    using LaunchWebBrowserFn = int (*)(const char *, const void *);
    LaunchWebBrowserFn launch_wb = reinterpret_cast<LaunchWebBrowserFn>(
        ::dlsym(RTLD_DEFAULT, "sceSystemServiceLaunchWebBrowser"));
    int rc = -1;
    if (launch_wb) {
      rc = launch_wb("http://127.0.0.1:9080/", nullptr);
    }
    if (rc < 0) {
      const char *browser_tid =
#ifdef PS4
          "NPXS20102";
#else
          "NPXS40013";
#endif
      rc = launch_app_by_tid(browser_tid);
    }
    max_notify(1, "MaxHEN Studio: http://127.0.0.1:9080/");
    send_json(fd, 200,
              rc >= 0 ? "{\"ok\":true,\"launched\":true}"
                      : "{\"ok\":true,\"launched\":false,\"message\":\"Sent URL toast to TV (open Browser or scan QR)\"}");
    return;
  }

  if (method == "POST" && path == "/api/browser/fetch") {
    std::string url;
    bool shields = true;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// URLs are supported by proxy\"}");
      return;
    }
    (void)extract_json_bool(body, "shields", shields);
    static constexpr const char *kAdHosts[] = {
        "doubleclick.net", "googlesyndication.com", "google-analytics.com",
        "googletagmanager.com", "adservice.google", "taboola.com",
        "outbrain.com", "popads.net", "propellerads.com", "adnxs.com",
        "criteo.com", "scorecardresearch.com", "facebook.net",
        "amazon-adsystem.com", "pubmatic.com", "rubiconproject.com",
        "openx.net", "adsafeprotected.com", "moatads.com", "zedo.com",
        "revcontent.com", "mgid.com", "exoclick.com", "trafficjunky.com",
        "juicyads.com", "clickadu.com", "adsterra.com"
    };
    auto is_ad_str = [&](const std::string &s) -> bool {
      for (const char *h : kAdHosts) {
        if (s.find(h) != std::string::npos) return true;
      }
      return false;
    };
    if (shields && is_ad_str(url)) {
      send_json(fd, 200, "{\"ok\":true,\"blocked\":true,\"blocked_count\":1,\"html\":\"<h3>🛡️ Blocked by MaxHEN Brave Shields</h3><p>Ad/tracker domain blocked.</p>\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/browser_page.html";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 1024 * 1024) {
      const int hfd = ::open(tmp_p.c_str(), O_RDONLY);
      if (hfd >= 0) {
        html.resize(static_cast<size_t>(st.st_size));
        if (!html.empty() && !read_at(hfd, 0, html.data(), html.size()))
          html.clear();
        ::close(hfd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    int blocked_count = 0;
    if (shields && !html.empty()) {
      auto strip_tag_with_ad = [&](const char *open_tag, const char *close_tag) {
        size_t pos = 0;
        const size_t olen = std::strlen(open_tag);
        const size_t clen = std::strlen(close_tag);
        while ((pos = html.find(open_tag, pos)) != std::string::npos) {
          const size_t end = html.find(close_tag, pos + olen);
          if (end == std::string::npos) break;
          const std::string seg = html.substr(pos, end + clen - pos);
          if (is_ad_str(seg)) {
            html.erase(pos, end + clen - pos);
            ++blocked_count;
            continue;
          }
          pos = end + clen;
        }
      };
      strip_tag_with_ad("<script", "</script>");
      strip_tag_with_ad("<iframe", "</iframe>");
      // Strip popup window.open hijacks
      size_t wp = 0;
      while ((wp = html.find("window.open(", wp)) != std::string::npos) {
        html.replace(wp, 12, "void(0&&");
        ++blocked_count;
      }
    }
    // Inject <base href="..."> so relative assets resolve
    const size_t hp = html.find("<head>");
    const std::string base_tag = "<base href=\"" + url + "\">";
    if (hp != std::string::npos) html.insert(hp + 6, base_tag);
    else html = base_tag + html;
    send_json(fd, 200,
              "{\"ok\":true,\"blocked\":false,\"blocked_count\":" +
                  std::to_string(blocked_count) + ",\"url\":\"" +
                  json_escape(url) + "\",\"html\":\"" + json_escape(html) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/system/after_task_power") {
    std::string mode_s;
    (void)extract_json_string(body, "mode", mode_s);
    int mode = 0;
    if (mode_s == "rest") mode = 1;
    else if (mode_s == "shutdown") mode = 2;
    g_post_task_power.store(mode, std::memory_order_release);
    send_json(fd, 200, "{\"ok\":true,\"mode\":" + std::to_string(mode) + "}");
    return;
  }

  if (method == "POST" && path == "/api/pkgs/auto_rename") {
    std::string dir = kPkgStageDir;
    (void)extract_json_string(body, "dir", dir);
    if (!is_safe_abs_path(dir)) dir = kPkgStageDir;
    DIR *d = ::opendir(dir.c_str());
    if (!d) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Directory not found\"}");
      return;
    }
    int renamed = 0;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      const std::string nm = de->d_name;
      if (nm.size() < 5 || strcasecmp(nm.c_str() + nm.size() - 4, ".pkg") != 0)
        continue;
      const std::string full = dir + "/" + nm;
      const PkgMeta meta = inspect_pkg_file(full);
      if (meta.title.empty() && meta.title_id.empty())
        continue;
      std::string clean;
      for (char c : meta.title) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_')
          clean.push_back(c);
      }
      while (!clean.empty() && clean.back() == ' ') clean.pop_back();
      if (clean.empty()) clean = meta.title_id;
      std::string new_nm = clean;
      if (!meta.title_id.empty()) {
        new_nm += " [" + meta.title_id;
        if (!meta.version.empty()) new_nm += " v" + meta.version;
        new_nm += "]";
      }
      new_nm += ".pkg";
      if (new_nm == nm) continue;
      const std::string dst = dir + "/" + new_nm;
      if (::rename(full.c_str(), dst.c_str()) == 0)
        ++renamed;
    }
    ::closedir(d);
    send_json(fd, 200, "{\"ok\":true,\"renamed\":" + std::to_string(renamed) + "}");
    return;
  }

  if (method == "POST" && path == "/api/saves/vault_mirror_usb") {
    const int n = max::daemon::game_profiles::mirror_vault_to_usb();
    if (n < 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No /mnt/usb0 drive detected\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"mirrored\":" + std::to_string(n) + "}");
    return;
  }

  if (method == "POST" && path == "/api/saves/resign_param") {
    std::string uid, tid, acct_hex;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(uid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    (void)extract_json_string(body, "account_id", acct_hex);
    uint64_t acct_id = 0;
    if (!acct_hex.empty()) {
      acct_id = std::strtoull(acct_hex.c_str(), nullptr, 16);
    } else {
      using GetAcctFn = int (*)(int, uint64_t *);
      GetAcctFn fn = reinterpret_cast<GetAcctFn>(
          ::dlsym(RTLD_DEFAULT, "sceUserServiceGetAccountId"));
      int fg_uid = 0;
      if (fn && sceUserServiceGetForegroundUser(&fg_uid) == 0)
        (void)fn(fg_uid, &acct_id);
      if (acct_id == 0)
        acct_id = std::strtoull(uid.c_str(), nullptr, 16);
    }
    if (acct_id == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Could not determine target Account ID\"}");
      return;
    }
    const std::string cands[] = {
        "/user/home/" + uid + "/savedata/" + tid + "/sce_sys/param.sfo",
        "/user/home/" + uid + "/savedata_meta/" + tid + "/param.sfo",
    };
    int patched = 0;
    for (const auto &sp : cands) {
      const int sfd = ::open(sp.c_str(), O_RDWR);
      if (sfd < 0) continue;
      struct stat st {};
      if (::fstat(sfd, &st) == 0 && st.st_size >= 20 && st.st_size <= 262144) {
        std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
        if (read_at(sfd, 0, buf.data(), buf.size()) &&
            buf[0] == 0x00 && buf[1] == 'P' && buf[2] == 'S' && buf[3] == 'F') {
          auto u32le = [&](size_t o) -> uint32_t {
            return static_cast<uint32_t>(buf[o]) |
                   (static_cast<uint32_t>(buf[o + 1]) << 8) |
                   (static_cast<uint32_t>(buf[o + 2]) << 16) |
                   (static_cast<uint32_t>(buf[o + 3]) << 24);
          };
          auto u16le = [&](size_t o) -> uint16_t {
            return static_cast<uint16_t>(buf[o]) |
                   (static_cast<uint16_t>(buf[o + 1]) << 8);
          };
          const uint32_t key_off = u32le(8);
          const uint32_t val_off = u32le(12);
          const uint32_t cnt = u32le(16);
          for (uint32_t i = 0; i < cnt && 20 + i * 16 + 16 <= buf.size(); ++i) {
            const size_t e = 20 + i * 16;
            const uint16_t k_rel = u16le(e);
            const uint32_t d_len = u32le(e + 8);
            const uint32_t d_rel = u32le(e + 12);
            const size_t k_abs = key_off + k_rel;
            const size_t d_abs = val_off + d_rel;
            if (k_abs < buf.size() &&
                std::strcmp(reinterpret_cast<const char *>(&buf[k_abs]), "ACCOUNT_ID") == 0 &&
                d_len >= 8 && d_abs + 8 <= buf.size()) {
              std::memcpy(&buf[d_abs], &acct_id, 8);
              (void)::lseek(sfd, static_cast<off_t>(d_abs), SEEK_SET);
              if (write_all_fd(sfd, &acct_id, 8))
                ++patched;
              break;
            }
          }
        }
      }
      ::close(sfd);
    }
    send_json(fd, patched > 0 ? 200 : 404,
              patched > 0 ? ("{\"ok\":true,\"patched\":" + std::to_string(patched) + "}")
                          : "{\"ok\":false,\"message\":\"No ACCOUNT_ID field found in param.sfo\"}");
    return;
  }

  if (method == "POST" && path == "/api/bridge/scan") {
    char my_ip[64]{};
    if (max_net_get_ip_address(my_ip, sizeof(my_ip)) != 0 || !my_ip[0]) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Local IP unavailable\"}");
      return;
    }
    const std::string ip_s(my_ip);
    const size_t dot = ip_s.find_last_of('.');
    if (dot == std::string::npos) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Invalid local IP\"}");
      return;
    }
    const std::string prefix = ip_s.substr(0, dot + 1);
    std::string j = "{\"ok\":true,\"self_ip\":\"" + json_escape(ip_s) + "\",\"peers\":[";
    bool first = true;
    for (int base = 1; base <= 254; base += 32) {
      struct Probe { int s; std::string ip; bool connected; };
      std::vector<Probe> probes;
      for (int o = base; o < base + 32 && o <= 254; ++o) {
        const std::string tip = prefix + std::to_string(o);
        if (tip == ip_s) continue;
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) continue;
        const int fl = ::fcntl(s, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(s, F_SETFL, fl | O_NONBLOCK);
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = htons(9080);
        (void)::inet_pton(AF_INET, tip.c_str(), &sin.sin_addr);
        (void)::connect(s, reinterpret_cast<sockaddr *>(&sin), sizeof(sin));
        probes.push_back({s, tip, false});
      }
      std::vector<pollfd> pfds(probes.size());
      for (size_t i = 0; i < probes.size(); ++i)
        pfds[i] = {probes[i].s, POLLOUT, 0};
      if (!pfds.empty())
        (void)::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 160);
      for (size_t i = 0; i < probes.size(); ++i) {
        int err = 0;
        socklen_t elen = sizeof(err);
        const bool alive = (pfds[i].revents & POLLOUT) &&
                           ::getsockopt(probes[i].s, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 &&
                           err == 0;
        ::close(probes[i].s);
        if (alive) {
          int st_code = 502;
          std::string resp;
          if (proxy_http_host(probes[i].ip, 9080, "GET", "/api/info", "", st_code, resp) &&
              st_code == 200) {
            std::string plat, fw, ver;
            (void)extract_json_string(resp, "platform", plat);
            (void)extract_json_string(resp, "fw", fw);
            (void)extract_json_string(resp, "version", ver);
            if (!first) j += ",";
            first = false;
            j += "{\"ip\":\"" + json_escape(probes[i].ip) +
                 "\",\"platform\":\"" + json_escape(plat.empty() ? "Console" : plat) +
                 "\",\"fw\":\"" + json_escape(fw) +
                 "\",\"version\":\"" + json_escape(ver) + "\"}";
          }
        }
      }
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/ntfs/rescan") {
    (void)max::daemon::ntfs_mgr::rescan(true);
    const auto vols = max::daemon::ntfs_mgr::list_volumes();
    std::string j = "{\"ok\":true,\"volumes\":[";
    for (size_t i = 0; i < vols.size(); ++i) {
      if (i > 0) j += ",";
      j += "{\"id\":\"" + json_escape(vols[i].id) + "\",\"label\":\"" +
           json_escape(vols[i].label) + "\",\"device\":\"" +
           json_escape(vols[i].device) + "\",\"total_bytes\":" +
           std::to_string(vols[i].total_bytes) + ",\"free_bytes\":" +
           std::to_string(vols[i].free_bytes) + ",\"writable\":" +
           (vols[i].writable ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "GET" && path == "/api/ntfs/stream") {
    std::string range_hdr;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      if (ve != std::string_view::npos)
        range_hdr.assign(hdr_view.data() + vs, ve - vs);
    }
    if (!max::daemon::ntfs_mgr::stream_to_http_fd(
            fd, query_param(query, "vol"), query_param(query, "path"),
            query_param(query, "dl") == "1", range_hdr)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"NTFS file not found\"}");
    }
    return;
  }

  if (method == "POST" && path == "/api/ntfs/install") {
    std::string vol, npath;
    if (!extract_json_string(body, "vol", vol) ||
        !extract_json_string(body, "path", npath) || vol.empty() || npath.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol or path\"}");
      return;
    }
    const std::string url = "http://127.0.0.1:9080/api/ntfs/stream?vol=" +
                            url_encode(vol) + "&path=" + url_encode(npath);
    const bool ok = plugin_ui_bridge::install_pkg(url);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Installing PKG directly from NTFS to internal!\"}"
                 : "{\"ok\":false,\"message\":\"NTFS PKG install failed or ShellUI offline\"}");
    return;
  }

  if (method == "POST" && path == "/api/ntfs/copy") {
    std::string src, dst;
    bool is_dir = false, do_move = false;
    if (!extract_json_string(body, "src", src) ||
        !extract_json_string(body, "dst", dst) || src.empty() || dst.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing src or dst\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    (void)extract_json_bool(body, "move", do_move);
    std::string err;
    bool ok = false;
    const size_t sc = src.find(":/");
    const size_t dc = dst.find(":/");
    if (sc != std::string::npos && dc == std::string::npos && is_safe_abs_path(dst)) {
      const std::string vol = src.substr(0, sc);
      const std::string sub = src.substr(sc + 1);
      ok = max::daemon::ntfs_mgr::copy_to_local(vol, sub, dst, is_dir, err);
      if (ok && do_move)
        (void)max::daemon::ntfs_mgr::remove_path(vol, sub, err);
    } else if (sc == std::string::npos && dc != std::string::npos && is_safe_abs_path(src)) {
      const std::string vol = dst.substr(0, dc);
      const std::string sub = dst.substr(dc + 1);
      ok = max::daemon::ntfs_mgr::copy_from_local(src, vol, sub, is_dir, err);
      if (ok && do_move)
        (void)remove_recursive(src);
    } else {
      err = "One side must be NTFS (ntfs0:/...) and the other internal/external (/data or /mnt/usb0)";
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  }

  if (method == "POST" && path == "/api/ntfs/delete") {
    std::string vol, npath;
    if (!extract_json_string(body, "vol", vol) ||
        !extract_json_string(body, "path", npath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol or path\"}");
      return;
    }
    std::string err;
    const bool ok = max::daemon::ntfs_mgr::remove_path(vol, npath, err);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  }

  if (method == "POST" && path == "/api/ntfs/eject") {
    std::string vol;
    if (!extract_json_string(body, "vol", vol)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol\"}");
      return;
    }
    const bool ok = max::daemon::ntfs_mgr::eject_volume(vol);
    send_json(fd, ok ? 200 : 404, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }

  if (method == "GET" && path == "/api/bridge/list") {
    const std::string ip = query_param(query, "ip");
    std::string bpath = query_param(query, "path");
    if (ip.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing peer ip\"}");
      return;
    }
    if (bpath.empty()) bpath = "/data";
    int st_code = 502;
    std::string resp;
    if (!proxy_http_host(ip, 9080, "GET",
                         "/api/fs/list?path=" + url_encode(bpath), "",
                         st_code, resp)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"Peer console unreachable on :9080\"}");
      return;
    }
    send_json(fd, st_code, resp);
    return;
  }

  if (method == "POST" && path == "/api/bridge/pull") {
    std::string ip, rpath, ldir;
    bool is_dir = false;
    if (!extract_json_string(body, "ip", ip) ||
        !extract_json_string(body, "remote_path", rpath) ||
        !extract_json_string(body, "local_dir", ldir) ||
        ip.empty() || !is_safe_abs_path(rpath) || !is_safe_abs_path(ldir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid bridge pull parameters\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    std::vector<FsTaskItem> items;
    if (!is_dir) {
      const size_t sl = rpath.find_last_of('/');
      const std::string nm = (sl == std::string::npos) ? rpath : rpath.substr(sl + 1);
      const std::string url = "http://" + ip + ":9080/api/fs/download?path=" + url_encode(rpath);
      items.push_back({url, ldir + "/" + nm});
    } else {
      const size_t sl = rpath.find_last_of('/');
      const std::string base_nm = (sl == std::string::npos) ? "folder" : rpath.substr(sl + 1);
      struct DirWalk { std::string remote; std::string local; };
      std::vector<DirWalk> stack{{rpath, ldir + "/" + base_nm}};
      while (!stack.empty() && items.size() < 500) {
        const DirWalk cur = std::move(stack.back());
        stack.pop_back();
        mkdirs_for_parent(cur.local + "/x");
        int st_code = 502;
        std::string resp;
        if (!proxy_http_host(ip, 9080, "GET",
                             "/api/fs/list?path=" + url_encode(cur.remote), "",
                             st_code, resp) || st_code != 200)
          continue;
        size_t pos = 0;
        while ((pos = resp.find("\"name\":\"", pos)) != std::string::npos &&
               items.size() < 500) {
          pos += 8;
          const size_t q2 = resp.find('"', pos);
          if (q2 == std::string::npos) break;
          const std::string nm = resp.substr(pos, q2 - pos);
          const size_t dir_k = resp.find("\"dir\":", q2);
          const bool sub_dir = (dir_k != std::string::npos &&
                                dir_k < resp.find('}', q2) &&
                                resp.compare(dir_k + 6, 4, "true") == 0);
          pos = q2 + 1;
          if (nm.empty() || nm == "." || nm == ".." || nm.find('/') != std::string::npos)
            continue;
          if (sub_dir) {
            stack.push_back({cur.remote + "/" + nm, cur.local + "/" + nm});
          } else {
            const std::string url = "http://" + ip + ":9080/api/fs/download?path=" +
                                    url_encode(cur.remote + "/" + nm);
            items.push_back({url, cur.local + "/" + nm});
          }
        }
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No files found to pull\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("url_dl", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }

  if (method == "POST" && path == "/api/bridge/push") {
    std::string ip, lpath, rdir;
    bool is_dir = false;
    if (!extract_json_string(body, "ip", ip) ||
        !extract_json_string(body, "local_path", lpath) ||
        !extract_json_string(body, "remote_dir", rdir) ||
        ip.empty() || !is_safe_abs_path(lpath) || !is_safe_abs_path(rdir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid bridge push parameters\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    struct PushArgs { std::string ip; std::string lpath; std::string rdir; bool is_dir; };
    auto *args = new PushArgs{ip, lpath, rdir, is_dir};
    pthread_t th{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto worker = [](void *vp) -> void * {
      PushArgs *a = static_cast<PushArgs *>(vp);
      std::vector<std::pair<std::string, std::string>> files;
      const size_t sl = a->lpath.find_last_of('/');
      const std::string base_nm = (sl == std::string::npos) ? "file" : a->lpath.substr(sl + 1);
      if (!a->is_dir) {
        files.push_back({a->lpath, base_nm});
      } else {
        std::vector<std::pair<std::string, std::string>> stack{{a->lpath, base_nm}};
        while (!stack.empty() && files.size() < 500) {
          auto cur = std::move(stack.back());
          stack.pop_back();
          DIR *d = ::opendir(cur.first.c_str());
          if (!d) continue;
          struct dirent *de = nullptr;
          while ((de = ::readdir(d)) != nullptr && files.size() < 500) {
            if (de->d_name[0] == '.' &&
                (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
              continue;
            const std::string sp = cur.first + "/" + de->d_name;
            const std::string rp = cur.second + "/" + de->d_name;
            struct stat st {};
            if (::stat(sp.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) stack.push_back({sp, rp});
            else if (S_ISREG(st.st_mode)) files.push_back({sp, rp});
          }
          ::closedir(d);
        }
      }
      constexpr size_t kChunk = 2u * 1024u * 1024u;
      std::vector<char> buf(kChunk);
      for (const auto &[src, rel] : files) {
        struct stat st {};
        if (::stat(src.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        const uint64_t total = static_cast<uint64_t>(st.st_size);
        const int rfd = ::open(src.c_str(), O_RDONLY);
        if (rfd < 0) continue;
        uint64_t off = 0;
        do {
          const ssize_t nr = total == 0 ? 0 : ::read(rfd, buf.data(), buf.size());
          if (nr < 0) break;
          const int s = ::socket(AF_INET, SOCK_STREAM, 0);
          if (s >= 0) {
            struct sockaddr_in sin {};
            sin.sin_family = AF_INET;
            sin.sin_port = htons(9080);
            if (::inet_pton(AF_INET, a->ip.c_str(), &sin.sin_addr) == 1 &&
                ::connect(s, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) == 0) {
              const std::string req =
                  "POST /api/fs/upload_chunk?dir=" + url_encode(a->rdir) +
                  "&rel=" + url_encode(rel) +
                  "&offset=" + std::to_string(off) +
                  "&total=" + std::to_string(total) +
                  " HTTP/1.0\r\nHost: " + a->ip + "\r\nContent-Length: " +
                  std::to_string(nr) + "\r\nConnection: close\r\n\r\n";
              (void)::send(s, req.data(), req.size(), 0);
              size_t soff = 0;
              while (soff < static_cast<size_t>(nr)) {
                const ssize_t w = ::send(s, buf.data() + soff, static_cast<size_t>(nr) - soff, 0);
                if (w <= 0) break;
                soff += static_cast<size_t>(w);
              }
              char rbuf[512];
              while (::recv(s, rbuf, sizeof(rbuf), 0) > 0) {}
            }
            ::close(s);
          }
          off += static_cast<uint64_t>(nr);
        } while (off < total);
        ::close(rfd);
      }
      delete a;
      return nullptr;
    };
    if (pthread_create(&th, &attr, worker, args) != 0) {
      delete args;
      pthread_attr_destroy(&attr);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to start bridge push\"}");
      return;
    }
    pthread_attr_destroy(&attr);
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Pushing to peer console in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/sync/peer") {
    std::string ip, action;
    if (!extract_json_string(body, "ip", ip) || ip.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing peer IP\"}");
      return;
    }
    if (!extract_json_string(body, "action", action))
      action = "ping";
    int st_code = 502;
    std::string resp;
    if (action == "ping") {
      if (!proxy_http_host(ip, 9080, "GET", "/api/info", "", st_code, resp)) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Peer MaxHEN unreachable on :9080\"}");
        return;
      }
      send_json(fd, st_code, resp);
      return;
    }
    if (action == "profiles") {
      std::string err;
      (void)::mkdir("/data/MaxHEN", 0777);
      const std::string url = "http://" + ip + ":9080/api/fs/download?path=%2Fdata%2FMaxHEN%2Fprofiles.json";
      if (!download_http_pkg(url, "/data/MaxHEN/profiles.json", err, false)) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Failed to pull peer profiles.json\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"message\":\"Synced profiles.json from peer\"}");
      return;
    }
    if (action == "cheats") {
      if (!proxy_http_host(ip, 9080, "GET", "/api/fs/list?path=%2Fdata%2FMaxHEN%2Fcheats", "", st_code, resp) ||
          st_code != 200) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Failed to list peer cheats\"}");
        return;
      }
      (void)::mkdir("/data/MaxHEN/cheats", 0777);
      int synced = 0;
      size_t pos = 0;
      while ((pos = resp.find("\"name\":\"", pos)) != std::string::npos) {
        pos += 8;
        const size_t q2 = resp.find('"', pos);
        if (q2 == std::string::npos) break;
        const std::string fname = resp.substr(pos, q2 - pos);
        pos = q2 + 1;
        if (fname.empty() || fname.find('/') != std::string::npos || fname == "..")
          continue;
        const std::string dst = "/data/MaxHEN/cheats/" + fname;
        struct stat st {};
        if (::stat(dst.c_str(), &st) == 0)
          continue;
        std::string err;
        const std::string url = "http://" + ip + ":9080/api/fs/download?path=%2Fdata%2FMaxHEN%2Fcheats%2F" + fname;
        if (download_http_pkg(url, dst, err, false))
          ++synced;
      }
      send_json(fd, 200, "{\"ok\":true,\"synced\":" + std::to_string(synced) + "}");
      return;
    }
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Unknown sync action\"}");
    return;
  }

  send_json(fd, 404, "{\"ok\":false,\"message\":\"Not found\"}");
}

void *client_worker(void *arg) {
  const int cfd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  tune_socket(cfd);
  handle_client(cfd);
  close(cfd);
  g_active_conns.fetch_sub(1, std::memory_order_acq_rel);
  return nullptr;
}

void *server_loop(void *) {
  {
    pthread_t sth{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto bg = [](void *) -> void * {
      (void)max::daemon::game_profiles::sync_all_save_vault();
      return nullptr;
    };
    (void)pthread_create(&sth, &attr, bg, nullptr);
    pthread_attr_destroy(&attr);
  }
  while (g_running.load(std::memory_order_acquire)) {
    const int lfd = g_listen_fd.load(std::memory_order_acquire);
    if (lfd < 0)
      break;
    struct pollfd pfd {lfd, POLLIN, 0};
    const int prc = poll(&pfd, 1, 250);
    if (prc <= 0)
      continue;
    const int cfd = accept(lfd, nullptr, nullptr);
    if (cfd < 0)
      continue;
    if (g_active_conns.load(std::memory_order_acquire) >= kMaxActiveConns) {
      send_json(cfd, 503, "{\"ok\":false,\"message\":\"Server busy\"}");
      close(cfd);
      continue;
    }
    g_active_conns.fetch_add(1, std::memory_order_acq_rel);
    pthread_t ct{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&ct, &attr, client_worker,
                       reinterpret_cast<void *>(static_cast<intptr_t>(cfd))) != 0) {
      g_active_conns.fetch_sub(1, std::memory_order_acq_rel);
      tune_socket(cfd);
      handle_client(cfd);
      close(cfd);
    }
    pthread_attr_destroy(&attr);
  }
  return nullptr;
}

} // namespace

bool start() noexcept {
  if (g_running.load(std::memory_order_acquire))
    return true;
  g_start_time = std::time(nullptr);

  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return false;
  int yes = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(kDefaultPort));
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
      listen(fd, 8) != 0) {
    LOG_WARN("[remote-pkg] HTTP bind/listen failed on :%d errno=%d",
             kDefaultPort, errno);
    close(fd);
    return false;
  }

  g_listen_fd.store(fd, std::memory_order_release);
  g_running.store(true, std::memory_order_release);
  if (pthread_create(&g_thread, nullptr, server_loop, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    g_listen_fd.store(-1, std::memory_order_release);
    close(fd);
    return false;
  }
  g_thread_started = true;
  {
    char ip[64] = {};
    if (max_net_get_ip_address(ip, sizeof(ip)) == 0 && ip[0]) {
      (void)::mkdir("/data/MaxHEN", 0777);
      (void)max::daemon::webui_qr::generate_qr_png(
          std::string("http://") + ip + ":9080/", "/data/MaxHEN/webui_qr.png");
    }
  }
  LOG_INFO("[remote-pkg] Web UI listening on http://0.0.0.0:%d/", kDefaultPort);
  return true;
}

void stop() noexcept {
  g_running.store(false, std::memory_order_release);
  const int fd = g_listen_fd.exchange(-1, std::memory_order_acq_rel);
  if (fd >= 0) {
    (void)shutdown(fd, SHUT_RDWR);
    close(fd);
  }
  if (g_thread_started) {
    pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

} // namespace max::daemon::remote_pkg_http
