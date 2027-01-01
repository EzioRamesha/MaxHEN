#include "daemon_auto_updater.hpp"
#include "atomic_fs.hpp"
#include "browser_fullscreen.hpp"
#include "http_routes_internal.hpp"
#include "max_thread.hpp"

#include "archive_manager.hpp"
#include "daemon_gdrive.hpp"
#include "daemon_klog.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "daemon_ops.hpp"
#include "daemon_pbs.hpp"
#include "daemon_system_tweaks.hpp"
#include "usbc_dp_service.hpp"
#include "daemon_direct_eth.hpp"
#include "daemon_sys_telemetry.hpp"
#include "miniz.h"
#include "daemon_pkg_installer.hpp"
#include "elfldr_remote.h"
#include "storage_analyzer.hpp"
#include <max/proc_query.h>
#include "game_profiles.hpp"
#include "globalconf.hpp"
#include "http_codec.hpp"
#include "max_cjson.hpp"
#include "miniz.h"
#include "pkg_meta_reader.hpp"
#include "plugin_manager_runtime.hpp"
#include "plugin_ui_bridge_server.hpp"
#include "ps5_pkg_crypto.hpp"
#include "remote_audio.hpp"
#include "remote_pkg_http.hpp"
#include "save_data_store.hpp"
#include "sprx_plugin_manager_runtime.hpp"
#include "webui_qr.hpp"

#include <max/fps_sample.h>
#include <max/fs.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/net.h>
#include <max/notify.h>
#include <max/settings.hpp>
#include <max/version.h>

#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
#include <ps5/kernel.h>
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
extern "C" int sceUserServiceGetForegroundUser(int *userId);

namespace max::daemon::remote_pkg_http::detail {

using max::daemon::http::dl_status_name;
using max::daemon::http::extract_json_bool;
using max::daemon::http::extract_json_int;
using max::daemon::http::extract_json_string;
using max::daemon::http::extract_json_u64;
using max::daemon::http::fs_task_op_name;
using max::daemon::http::FsTaskItem;
using max::daemon::http::FsTaskOp;
using max::daemon::http::FsTaskQueue;
using max::daemon::http::FsTaskSnapshot;
using max::daemon::http::HttpRequest;
using max::daemon::http::HttpRouter;
using max::daemon::http::is_safe_abs_path;
using max::daemon::http::is_valid_tid;
using max::daemon::http::json_escape;
using max::daemon::http::parse_fs_task_op;
using max::daemon::http::PkgStreamManager;
using max::daemon::http::PkgStreamReq;
using max::daemon::http::query_param;
using max::daemon::http::sanitize_pkg_name;
using max::daemon::http::url_decode;
using max::daemon::http::url_encode;

void register_system_routes(HttpRouter &api, HttpRouter &stream) {
  (void)api.register_route("GET", "/manifest.json", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    send_json(fd, 200,
              "{\"name\":\"MaxHEN Studio\",\"short_name\":\"MaxHEN\","
              "\"start_url\":\"/\",\"display\":\"standalone\","
              "\"background_color\":\"#070b14\",\"theme_color\":\"#38bdf8\","
              "\"icons\":[{\"src\":\"/icon.png\",\"sizes\":\"192x192\",\"type\":\"image/png\"}]}");
    return;
  });
  (void)api.register_route("GET", "/api/qr.png", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("GET", "/api/screen/latest", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("GET", "/icon.png", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    handle_fs_download(fd, "/data/MaxHEN/maxhen.png", true, "");
    return;
  });
  (void)api.register_route("GET", "/api/audio/status", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
    j += ",\"duration_ms\":" + std::to_string(st.duration_ms);
    j += ",\"elapsed_ms\":" + std::to_string(st.elapsed_ms);
    j += ",\"remote_cmd_seq\":" + std::to_string(st.remote_cmd_seq);
    j += ",\"remote_cmd\":\"" + json_escape(st.remote_cmd) + "\"";
    j += ",\"volume\":" + std::to_string(st.volume);
    j += ",\"title\":\"" + json_escape(st.title) + "\"";
    j += ",\"error\":\"" + json_escape(st.error) + "\"";
    j += ",\"port\":\"" + json_escape(st.port_info) + "\"}";
    send_json(fd, 200, j);
    return;
  });
  (void)api.register_route("GET", "/api/games/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
      const bool has_icon = FsTaskQueue::path_exists(icon);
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
            const max::daemon::SfoMetadata sf =
                max::daemon::parse_sfo_bytes(buf.data(), buf.size());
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
  });
  (void)api.register_route("GET", "/api/config/raw", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    handle_fs_read(fd, "/data/MaxHEN/config.ini");
    return;
  });
  (void)api.register_route("GET", "/api/usbc_dp/status", [](const HttpRequest &rq) {
    send_json(rq.fd, 200, max::daemon::usbc_dp::status_json());
    return;
  });
  (void)api.register_route("GET", "/api/direct_eth/status", [](const HttpRequest &rq) {
    send_json(rq.fd, 200, max::daemon::direct_eth::status_json());
    return;
  });
  (void)api.register_route("GET", "/api/cooling/telemetry", [](const HttpRequest &rq) {
    int cpu = 0, soc = 0;
    read_console_temps(cpu, soc);
    send_json(rq.fd, 200,
              max::daemon::telemetry::telemetry_json(
                  cpu, soc, read_console_fan_pct(), fan_guard_active(),
                  fan_night_active(), fan_selftest_active()));
    return;
  });
  (void)api.register_route("POST", "/api/fan/selftest", [](const HttpRequest &rq) {
    start_fan_selftest();
    send_json(rq.fd, 200,
              "{\"ok\":true,\"message\":\"Fan self-test started (4s spin-up)\"}");
    return;
  });
  (void)api.register_route("POST", "/api/usbc_dp/conf", [](const HttpRequest &rq) {
    std::string conf, err;
    (void)extract_json_string(rq.body, "conf", conf);
    const bool ok = max::daemon::usbc_dp::save_adapters_conf(conf, err);
    send_json(rq.fd, ok ? 200 : 400,
              ok ? max::daemon::usbc_dp::status_json()
                 : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  });
  (void)api.register_route("GET", "/api/logs/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("GET", "/api/logs/tail", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("GET", "/api/logs/bundle", [](const HttpRequest &rq) {
    const int fd = rq.fd;
    (void)::mkdir("/data/MaxHEN", 0777);
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string zip_path = "/data/MaxHEN/tmp/maxhen_diag_bundle.zip";
    (void)::unlink(zip_path.c_str());
    mz_zip_archive za{};
    if (!mz_zip_writer_init_file(&za, zip_path.c_str(), 0)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to create bundle\"}");
      return;
    }
    const char *files[] = {
        "/data/MaxHEN/MaxHEN.log",
        "/data/MaxHEN/MaxHEN_crash.log",
        "/data/MaxHEN/config.ini",
        "/data/MaxHEN/playtime.cfg",
    };
    for (const char *p : files) {
      struct stat st {};
      if (::stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
        const char *base = std::strrchr(p, '/');
        const char *arc_name = base ? (base + 1) : p;
        if (std::strcmp(arc_name, "config.ini") == 0) {
          std::string raw;
          const int cfd = ::open(p, O_RDONLY);
          if (cfd >= 0) {
            char cbuf[4096];
            ssize_t nr = 0;
            while (raw.size() < 256 * 1024 && (nr = ::read(cfd, cbuf, sizeof(cbuf))) > 0) {
              raw.append(cbuf, static_cast<size_t>(nr));
            }
            ::close(cfd);
          }
          if (!raw.empty()) {
            std::string redacted;
            redacted.reserve(raw.size());
            size_t ls = 0;
            while (ls < raw.size()) {
              const size_t le = raw.find('\n', ls);
              const std::string line =
                  (le == std::string::npos) ? raw.substr(ls) : raw.substr(ls, le - ls);
              ls = (le == std::string::npos) ? raw.size() : (le + 1);
              const size_t eq = line.find('=');
              if (eq != std::string::npos) {
                std::string k = line.substr(0, eq);
                for (char &ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (k.find("token") != std::string::npos || k.find("secret") != std::string::npos ||
                    k.find("password") != std::string::npos || k.find("api_key") != std::string::npos ||
                    k.find("cookie") != std::string::npos || k.find("auth") != std::string::npos) {
                  redacted += line.substr(0, eq + 1) + "[REDACTED]\n";
                  continue;
                }
              }
              redacted += line + "\n";
            }
            (void)mz_zip_writer_add_mem(&za, arc_name, redacted.data(), redacted.size(), MZ_BEST_SPEED);
          }
        } else {
          (void)mz_zip_writer_add_file(&za, arc_name, p, nullptr, 0, MZ_BEST_SPEED);
        }
      }
    }
    uint64_t kseq = 0;
    const std::string kt = max::daemon::klog::tail(0, 65536, kseq);
    if (!kt.empty()) {
      (void)mz_zip_writer_add_mem(&za, "klog_tail.txt", kt.data(), kt.size(),
                                  MZ_BEST_SPEED);
    }
    if (DIR *cd = ::opendir("/data/MaxHEN/crashes")) {
      while (const dirent *de = ::readdir(cd)) {
        if (de->d_name[0] == '.')
          continue;
        const std::string cp = std::string("/data/MaxHEN/crashes/") + de->d_name;
        struct stat cst {};
        if (::stat(cp.c_str(), &cst) == 0 && S_ISREG(cst.st_mode)) {
          const std::string arc = std::string("crashes/") + de->d_name;
          (void)mz_zip_writer_add_file(&za, arc.c_str(), cp.c_str(), nullptr, 0,
                                       MZ_BEST_SPEED);
        }
      }
      ::closedir(cd);
    }
    (void)mz_zip_writer_finalize_archive(&za);
    (void)mz_zip_writer_end(&za);
    handle_fs_download(fd, zip_path, false);
    (void)::unlink(zip_path.c_str());
    return;
  });
  (void)api.register_route("GET", "/api/cheats/games", [](const HttpRequest &rq) {
    std::string running_tid;
    int running_appid = 0;
    const bool has_running = get_running_app_tid(running_tid, running_appid);

    std::vector<std::string> cheat_files;
    if (DIR *d = ::opendir("/data/MaxHEN/cheats")) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] != '.') cheat_files.emplace_back(de->d_name);
      }
      ::closedir(d);
    }
    std::vector<std::string> patch_files;
    if (DIR *d = ::opendir("/data/MaxHEN/patches/xml")) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] != '.') patch_files.emplace_back(de->d_name);
      }
      ::closedir(d);
    }

    auto games = storage_analyzer::analyze_games();
    std::string j = "{\"ok\":true,\"running\":" + std::string(has_running ? "true" : "false") +
                    ",\"running_tid\":\"" + json_escape(running_tid) + "\",\"games\":[";
    bool first = true;
    for (const auto &g : games) {
      int ccount = 0, pcount = 0;
      for (const auto &cf : cheat_files) {
        if (cf.rfind(g.title_id, 0) == 0) ++ccount;
      }
      for (const auto &pf : patch_files) {
        if (pf.find(g.title_id) != std::string::npos) ++pcount;
      }
      if (!first) j += ",";
      first = false;
      j += "{\"title_id\":\"" + json_escape(g.title_id) +
           "\",\"name\":\"" + json_escape(g.name) +
           "\",\"icon_path\":\"" + json_escape(g.icon_path) +
           "\",\"running\":" + std::string(has_running && g.title_id == running_tid ? "true" : "false") +
           ",\"cheat_files\":" + std::to_string(ccount) +
           ",\"patch_files\":" + std::to_string(pcount) + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("GET", "/api/cheats/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
    auto scan_dir = [](const char *dir_path) -> std::string {
      std::string out = "[";
      bool first = true;
      DIR *d = ::opendir(dir_path);
      if (d) {
        struct dirent *de = nullptr;
        while ((de = ::readdir(d)) != nullptr) {
          if (de->d_name[0] == '.')
            continue;
          const std::string fp = std::string(dir_path) + "/" + de->d_name;
          struct stat st {};
          if (::stat(fp.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
          if (!first)
            out += ",";
          first = false;
          out += "{\"name\":\"" + json_escape(de->d_name) +
                 "\",\"path\":\"" + json_escape(fp) +
                 "\",\"size\":" + std::to_string(static_cast<uint64_t>(st.st_size)) +
                 "}";
        }
        ::closedir(d);
      }
      out += "]";
      return out;
    };
    const std::string files_json = scan_dir("/data/MaxHEN/cheats");
    const std::string patch_files_json = scan_dir("/data/MaxHEN/patches/xml");
    std::string running_tid;
    int app_id = 0;
    const bool has_running = get_running_app_tid(running_tid, app_id);
    std::string req_tid = query_param(rq.query, "tid");
    std::string tid = !req_tid.empty() ? req_tid : running_tid;
    if (tid.empty()) {
      send_json(fd, 200,
                "{\"ok\":true,\"running\":false,\"files\":" + files_json +
                    ",\"patch_files\":" + patch_files_json + "}");
      return;
    }
    const bool is_runtime = has_running && (tid == running_tid);
    max_bigapp_process_t proc{};
    int pid = 0;
    std::string proc_name = "eboot.bin";
    if (is_runtime) {
      const int rrc = max_resolve_running_bigapp(&proc);
      pid = (rrc == 0 || rrc == -2) && proc.pid > 0 ? proc.pid : get_game_pid();
      if (proc.pid <= 0) proc.pid = pid;
      if (proc.appid <= 0) proc.appid = app_id;
      if (proc.session_generation == 0 && pid > 0) {
        proc.session_generation = max_proc_generation(pid);
        if (proc.session_generation == 0) proc.session_generation = 1;
      }
      if (proc.process_name[0] != '\0') proc_name = proc.process_name;
    }
    std::string cheats_json = "{}", patches_json = "{}";
    auto &ipc = IPC_Client::get_instance(true);
    bool cok = false, pok = false;
    if (is_runtime) {
      cok = ipc.get_game_cheats(tid, cheats_json, "runtime", pid, proc.appid,
                                proc_name, proc.session_generation);
      pok = ipc.get_game_patches(tid, patches_json, "runtime", pid, proc.appid,
                                 proc_name, proc.session_generation);
    } else {
      cok = ipc.get_game_cheats(tid, cheats_json, "browse", 0, 0);
      pok = ipc.get_game_patches(tid, patches_json, "browse", 0, 0);
    }
    if (!cok || cheats_json.empty() || cheats_json[0] != '{')
      cheats_json = "{}";
    if (!pok || patches_json.empty() || patches_json[0] != '{')
      patches_json = "{}";
    send_json(fd, 200,
              "{\"ok\":true,\"running\":" + std::string(is_runtime ? "true" : "false") +
                  ",\"any_running\":" + std::string(has_running ? "true" : "false") +
                  ",\"running_tid\":\"" + json_escape(running_tid) +
                  "\",\"tid\":\"" + json_escape(tid) +
                  "\",\"pid\":" + std::to_string(pid) + ",\"appid\":" +
                  std::to_string(proc.appid) + ",\"cheats\":" + cheats_json +
                  ",\"patches\":" + patches_json + ",\"files\":" + files_json +
                  ",\"patch_files\":" + patch_files_json + "}");
    return;
  });
  (void)api.register_route("GET", "/api/tools/status", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)stream.register_route("POST", "/api/audio/push", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
  });
  (void)stream.register_route("POST", "/api/audio/cover", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
  });
  (void)stream.register_route("POST", "/api/system/speedtest_ul", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
  });
  (void)stream.register_route("POST", "/api/games/set_art", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
      (void)fs_task_queue().copy_recursive(dst, bak, false, false);
    }
    if (!stream_upload_to_file(fd, req, body_off, content_len, dst)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to save art\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Updated " + kind + ".png\"}");
    return;
  });
  (void)api.register_route("GET", "/api/klog/tail", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("POST", "/api/klog/tcp", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    bool en = false;
    if (!extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing enabled\"}");
      return;
    }
    max::daemon::klog::set_tcp_enabled(en);
    (void)update_settings_kv({{"logging.klog_server_enabled", en ? "1" : "0"}});
    send_json(fd, 200, en ? "{\"ok\":true,\"tcp_enabled\":true}" : "{\"ok\":true,\"tcp_enabled\":false}");
    return;
  });
  (void)api.register_route("GET", "/api/saves/profiles", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/saves/copy_profile", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
      (void)fs_task_queue().copy_recursive(dst_sd, snap, true, false);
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("GET", "/api/system/check_update", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string out;
    if (!IPC_Client::get_instance(true).check_update(out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update check failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  });
  (void)api.register_route("POST", "/api/system/sync_clock", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    int64_t unix_sec = 0;
    std::string utc;
    std::string err;
    if (!sync_system_clock_ntp(&unix_sec, &utc, &err)) {
      const int code = (err == "settimeofday failed") ? 500 : 502;
      send_json(fd, code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"unix\":" + std::to_string(unix_sec) + ",\"utc\":\"" + json_escape(utc) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/system/eject_disc", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/system/apply_update", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/system/download_update", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/system/auto_update", [](const HttpRequest &rq) {
    bool apply_now = true;
    bool force = false;
    if (!rq.body.empty()) {
      if (cJSON *j = cJSON_Parse(rq.body.c_str())) {
        if (const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "apply");
            cJSON_IsBool(a))
          apply_now = cJSON_IsTrue(a);
        if (const cJSON *f = cJSON_GetObjectItemCaseSensitive(j, "force");
            cJSON_IsBool(f))
          force = cJSON_IsTrue(f);
        cJSON_Delete(j);
      }
    }
    std::string out;
    const bool ok =
        max::daemon::auto_updater::run_auto_update(apply_now, force, out);
    send_json(rq.fd, ok ? 200 : 500, out);
  });
  (void)api.register_route("GET", "/api/system/auto_update_config", [](const HttpRequest &rq) {
    const auto cfg = max::daemon::auto_updater::load_config();
    send_json(rq.fd, 200,
              std::string("{\"ok\":true,\"enabled\":") +
                  (cfg.enabled ? "true" : "false") + ",\"auto_apply\":" +
                  (cfg.auto_apply ? "true" : "false") + "}");
  });
  (void)api.register_route("POST", "/api/system/auto_update_config", [](const HttpRequest &rq) {
    auto cfg = max::daemon::auto_updater::load_config();
    if (cJSON *j = cJSON_Parse(rq.body.c_str())) {
      if (const cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "enabled");
          cJSON_IsBool(e))
        cfg.enabled = cJSON_IsTrue(e);
      if (const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "auto_apply");
          cJSON_IsBool(a))
        cfg.auto_apply = cJSON_IsTrue(a);
      cJSON_Delete(j);
    }
    if (!max::daemon::auto_updater::save_config(cfg)) {
      send_json(rq.fd, 500, "{\"ok\":false,\"message\":\"Failed to save auto-update settings\"}");
      return;
    }
    send_json(rq.fd, 200,
              std::string("{\"ok\":true,\"enabled\":") +
                  (cfg.enabled ? "true" : "false") + ",\"auto_apply\":" +
                  (cfg.auto_apply ? "true" : "false") + "}");
  });
  (void)api.register_route("GET", "/api/system/browser_fullscreen", [](const HttpRequest &rq) {
    const auto st = max::daemon::get_browser_fullscreen_status();
    const bool en = g_settings.snapshot().browser_fullscreen;
    send_json(rq.fd, 200,
              std::string("{\"ok\":true,\"supported\":") +
                  (st.supported ? "true" : "false") + ",\"enabled\":" +
                  (en ? "true" : "false") + ",\"applied\":" +
                  (st.applied ? "true" : "false") + ",\"in_progress\":" +
                  (st.in_progress ? "true" : "false") + ",\"engine\":\"" +
                  json_escape(st.engine) + "\",\"message\":\"" +
                  json_escape(st.message) + "\"}");
  });
  (void)api.register_route("POST", "/api/system/browser_fullscreen", [](const HttpRequest &rq) {
    std::string action = "apply";
    (void)extract_json_string(rq.body, "action", action);
    if (action != "apply" && action != "restore") {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"action must be apply or restore\"}");
      return;
    }
    const bool restore = (action == "restore");
    const auto st = max::daemon::apply_browser_fullscreen(restore);
    const bool ok = st.supported && st.ok;
    send_json(rq.fd, st.supported ? (ok ? 200 : 500) : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"supported\":" + (st.supported ? "true" : "false") +
                  ",\"applied\":" + (st.applied ? "true" : "false") +
                  ",\"engine\":\"" + json_escape(st.engine) +
                  "\",\"message\":\"" + json_escape(st.message) + "\"}");
  });
  (void)api.register_route("POST", "/api/audio/control", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string cmd;
    (void)extract_json_string(body, "cmd", cmd);
    if (cmd == "start") {
      std::string title, artist, album;
      (void)extract_json_string(body, "title", title);
      (void)extract_json_string(body, "artist", artist);
      (void)extract_json_string(body, "album", album);
      uint64_t gen = 1;
      uint64_t duration_ms = 0;
      uint64_t seek_base_ms = 0;
      if (const size_t gp = body.find("\"gen\":"); gp != std::string::npos)
        gen = std::strtoull(body.c_str() + gp + 6, nullptr, 10);
      if (const size_t dp = body.find("\"duration_ms\":"); dp != std::string::npos)
        duration_ms = std::strtoull(body.c_str() + dp + 14, nullptr, 10);
      if (const size_t sp = body.find("\"seek_base_ms\":"); sp != std::string::npos)
        seek_base_ms = std::strtoull(body.c_str() + sp + 15, nullptr, 10);
      auto clean_line = [](std::string s) {
        for (char &c : s) {
          if (c == '\n' || c == '\r')
            c = ' ';
        }
        return s;
      };
      now_playing_set_meta(clean_line(title), clean_line(artist),
                           clean_line(album));
      max::daemon::remote_audio::start(gen, title, duration_ms, seek_base_ms);
    } else if (cmd == "pause") {
      max::daemon::remote_audio::pause();
    } else if (cmd == "resume") {
      max::daemon::remote_audio::resume();
    } else if (cmd == "toggle_pause") {
      max::daemon::remote_audio::toggle_pause();
      max::daemon::remote_audio::queue_remote_cmd(
          max::daemon::remote_audio::RemoteCmd::TogglePause);
    } else if (cmd == "next") {
      max::daemon::remote_audio::queue_remote_cmd(
          max::daemon::remote_audio::RemoteCmd::Next);
    } else if (cmd == "prev") {
      max::daemon::remote_audio::queue_remote_cmd(
          max::daemon::remote_audio::RemoteCmd::Prev);
    } else if (cmd == "stop") {
      now_playing_clear();
      max::daemon::remote_audio::stop();
    } else if (cmd == "bgm_mute") {
      bool muted = false;
      (void)extract_json_bool(body, "muted", muted);
      const int s = ::socket(AF_INET, SOCK_STREAM, 0);
      if (s >= 0) {
        struct timeval tv {10, 0};
        (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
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
  });
  (void)api.register_route("POST", "/api/config", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (extract_json_bool(body, "usbc_dp_enabled", b))
      kvs.push_back({"display.usbc_dp_enabled", b ? "1" : "0"});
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
    if (extract_json_bool(body, "fan_night_mode", b))
      kvs.push_back({"cooling.night_mode", b ? "1" : "0"});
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
    if (extract_json_bool(body, "overlay_time", b))
      kvs.push_back({"overlay.show_time", b ? "1" : "0"});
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
    if (extract_json_bool(body, "power_skip_rest", b))
      kvs.push_back({"power.skip_rest", b ? "1" : "0"});
    if (extract_json_bool(body, "debug_no_rest", b))
      kvs.push_back({"debug.no_rest", b ? "1" : "0"});
    if (extract_json_bool(body, "browser_fullscreen", b))
      kvs.push_back({"general.browser_fullscreen", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_binsrv", b))
      kvs.push_back({"services.binsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_ftpsrv", b))
      kvs.push_back({"services.ftpsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "direct_eth_enabled", b))
      kvs.push_back({"services.direct_eth", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_shsrv", b))
      kvs.push_back({"services.shsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_gdbsrv", b))
      kvs.push_back({"services.gdbsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_rpcsrv", b))
      kvs.push_back({"services.rpcsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_pbs", b))
      kvs.push_back({"services.pbs", b ? "1" : "0"});
    const bool ok = fan_ok && (kvs.empty() || update_settings_kv(kvs));
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/system/pbs", [](const HttpRequest &rq) {
    const int fd = rq.fd;
    const std::string &body = rq.body;
    std::string action = "toggle";
    (void)extract_json_string(body, "action", action);
    std::string prof = "1080p";
    (void)extract_json_string(body, "profile", prof);
    std::string err;
    bool ok = true;
    if (action == "start") {
      ok = max::daemon::pbs::start(prof, &err);
    } else if (action == "stop") {
      max::daemon::pbs::stop();
    } else if (action == "profile") {
      ok = max::daemon::pbs::set_profile(prof, &err);
    } else {
      if (max::daemon::pbs::status().running)
        max::daemon::pbs::stop();
      else
        ok = max::daemon::pbs::start(prof, &err);
    }
    const auto st = max::daemon::pbs::status();
    send_json(fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"running\":" + (st.running ? "true" : "false") +
                  ",\"active\":" + (st.active ? "true" : "false") +
                  ",\"port\":" + std::to_string(st.port) +
                  ",\"profile\":\"" + json_escape(st.profile) + "\"" +
                  ",\"error\":\"" + json_escape(err.empty() ? st.last_error : err) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/system/kstuff_toggle", [](const HttpRequest &rq) {
    int opt = 3;
    std::string tmp;
    if (extract_json_string(rq.body, "option", tmp))
      opt = std::atoi(tmp.c_str());
    std::string msg;
    const bool ok = max::daemon::tweaks::toggle_kstuff(opt, msg);
    send_json(rq.fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/system/kstuff_auto_pause", [](const HttpRequest &rq) {
    bool en = true;
    (void)extract_json_bool(rq.body, "enabled", en);
    max::daemon::tweaks::set_kstuff_auto_pause(en);
    send_json(rq.fd, 200,
              std::string("{\"ok\":true,\"enabled\":") + (en ? "true" : "false") + "}");
    return;
  });
  (void)api.register_route("POST", "/api/system/fw_spoof", [](const HttpRequest &rq) {
    std::string msg;
    const bool ok = max::daemon::tweaks::apply_fw_spoof_9999(msg);
    send_json(rq.fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/system/hush", [](const HttpRequest &rq) {
    bool en = true;
    (void)extract_json_bool(rq.body, "enabled", en);
    std::string msg;
    const bool ok = max::daemon::tweaks::set_hush_recording(en, msg);
    send_json(rq.fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/patches/official", [](const HttpRequest &rq) {
    const std::string tid = query_param(rq.query, "tid");
    if (tid.size() != 9 || (tid.rfind("CUSA", 0) != 0 && tid.rfind("PPSA", 0) != 0)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    const bool is_ps4 = (tid.rfind("CUSA", 0) == 0);
    const std::string portal =
        is_ps4
            ? ("https://orbispatches.com/" + tid)
            : ("https://prosperopatches.com/" + tid);

    std::string ver_xml_url;
    std::string patches_json = "[";
    size_t patch_count = 0;

    uint32_t console_fw = 0xFFFFFFFFu;
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
    console_fw = kernel_get_fw_version();
#endif
    auto parse_fw_bin = [](const std::string &s) -> uint32_t {
      if (s.empty()) return 0;
      if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0) {
        return static_cast<uint32_t>(std::strtoul(s.c_str() + 2, nullptr, 16));
      }
      unsigned a = 0, b = 0;
      if (std::sscanf(s.c_str(), "%x.%x", &a, &b) == 2) {
        return (a << 24) | (b << 16);
      }
      return 0xFFFFFFFFu;
    };

    auto extract_xml_attr = [](const std::string &tag, const char *attr) -> std::string {
      const std::string needle = std::string(" ") + attr + "=\"";
      const size_t pos = tag.find(needle);
      if (pos == std::string::npos) return {};
      const size_t val_start = pos + needle.size();
      const size_t val_end = tag.find('"', val_start);
      if (val_end == std::string::npos) return {};
      return tag.substr(val_start, val_end - val_start);
    };

    if (is_ps4) {
      static constexpr uint8_t kPs4UpdateKey[32] = {
          0xAD, 0x62, 0xE3, 0x7F, 0x90, 0x5E, 0x06, 0xBC, 0x19, 0x59, 0x31, 0x42,
          0x28, 0x1C, 0x11, 0x2C, 0xEC, 0x0E, 0x7E, 0xC3, 0xE9, 0x7E, 0xFD, 0xCA,
          0xEF, 0xCD, 0xBA, 0xAF, 0xA6, 0x37, 0x8D, 0x84,
      };
      const std::string msg = "np_" + tid;
      const auto mac = max::daemon::ps5_pkg::hmac_sha256(
          kPs4UpdateKey, sizeof(kPs4UpdateKey),
          reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
      char hex[65];
      for (size_t i = 0; i < mac.size(); ++i) {
        std::snprintf(hex + (i * 2), 3, "%02x", mac[i]);
      }
      ver_xml_url = "https://gs-sec.ww.np.dl.playstation.net/plo/np/" + tid +
                    "/" + std::string(hex) + "/" + tid + "-ver.xml";
      if (auto *hc = max::daemon::gdrive::default_curl_http_client()) {
        max::daemon::gdrive::HttpResponse hresp;
        if (hc->request("GET", ver_xml_url, "", "", "", hresp) &&
            hresp.status >= 200 && hresp.status < 300 && !hresp.body.empty()) {
          size_t pos = 0;
          while (patch_count < 8 &&
                 (pos = hresp.body.find("<package ", pos)) != std::string::npos) {
            const size_t end = hresp.body.find('>', pos);
            if (end == std::string::npos) break;
            const std::string tag = hresp.body.substr(pos, end - pos + 1);
            pos = end + 1;
            const std::string ver = extract_xml_attr(tag, "version");
            const std::string sver = extract_xml_attr(tag, "system_ver");
            const std::string size_str = extract_xml_attr(tag, "size");
            const std::string manifest_url = extract_xml_attr(tag, "manifest_url");
            const std::string delta_url = extract_xml_attr(tag, "delta_url");
            std::string pkg_url = delta_url;
            if (!manifest_url.empty()) {
              max::daemon::gdrive::HttpResponse mresp;
              if (hc->request("GET", manifest_url, "", "", "", mresp) &&
                  mresp.status >= 200 && mresp.status < 300) {
                std::string piece_url;
                if (extract_json_string(mresp.body, "url", piece_url) &&
                    !piece_url.empty()) {
                  pkg_url = piece_url;
                }
              }
            }
            if (ver.empty() && pkg_url.empty()) continue;
            uint32_t req_fw = parse_fw_bin(sver);
            if (req_fw <= 0x13520000u) req_fw = 0; // PS4 FW <= 13.52 always runs on PS5
            const bool compat = (req_fw <= console_fw);
            if (patch_count > 0) patches_json += ",";
            patches_json += "{\"version\":\"" + json_escape(ver) +
                            "\",\"system_ver\":\"" + json_escape(sver) +
                            "\",\"compatible\":" + std::string(compat ? "true" : "false") +
                            ",\"size\":\"" + json_escape(size_str) +
                            "\",\"url\":\"" + json_escape(pkg_url) +
                            "\",\"manifest_url\":\"" + json_escape(manifest_url) +
                            "\"}";
            ++patch_count;
          }
        }
      }
    } else if (auto *hc = max::daemon::gdrive::default_curl_http_client()) {
      max::daemon::gdrive::HttpResponse presp;
      if (hc->request("GET", portal, "", "", "", presp) &&
          presp.status >= 200 && presp.status < 300 && !presp.body.empty()) {
        std::string api_key;
        auto find_key = [&](const char *prefix, char quote) {
          const size_t p = presp.body.find(prefix);
          if (p == std::string::npos) return;
          const size_t s = p + std::strlen(prefix);
          const size_t e = presp.body.find(quote, s);
          if (e != std::string::npos && e > s && e - s < 128)
            api_key = presp.body.substr(s, e - s);
        };
        find_key("data-key=\"", '"');
        if (api_key.empty()) find_key("'key': '", '\'');
        if (!api_key.empty()) {
          max::daemon::gdrive::HttpResponse lresp;
          const std::string body =
              "{\"titleid\":\"" + tid + "\",\"key\":\"" + api_key + "\"}";
          if (hc->request("POST", "https://prosperopatches.com/api/internal/loadpatches",
                          "", "application/x-www-form-urlencoded; charset=UTF-8",
                          body, lresp) &&
              lresp.status >= 200 && lresp.status < 300 &&
              lresp.body.find("\"success\"") != std::string::npos) {
            size_t cur = 0;
            while (patch_count < 8 &&
                   (cur = lresp.body.find("\"is_latest\"", cur)) != std::string::npos) {
              const size_t nxt = lresp.body.find("\"is_latest\"", cur + 1);
              const std::string entry = lresp.body.substr(
                  cur, (nxt == std::string::npos) ? std::string::npos : (nxt - cur));
              cur = (nxt == std::string::npos) ? lresp.body.size() : nxt;
              std::string ver, fw, sz;
              if (!extract_json_string(entry, "content_ver", ver) || ver.empty())
                (void)extract_json_string(entry, "version", ver);
              (void)extract_json_string(entry, "required_firmware", fw);
              (void)extract_json_string(entry, "filesize", sz);
              if (ver.empty()) continue;
              const uint32_t req_fw = parse_fw_bin(fw);
              const bool compat = (req_fw <= console_fw);
              if (patch_count > 0) patches_json += ",";
              patches_json += "{\"version\":\"" + json_escape(ver) +
                              "\",\"system_ver\":\"" + json_escape(fw) +
                              "\",\"compatible\":" + std::string(compat ? "true" : "false") +
                              ",\"size\":\"" + json_escape(sz) +
                              "\",\"url\":\"\",\"manifest_url\":\"\"}";
              ++patch_count;
            }
          }
        }
      }
    }
    patches_json += "]";
    send_json(rq.fd, 200,
              "{\"ok\":true,\"tid\":\"" + json_escape(tid) +
                  "\",\"portal_url\":\"" + json_escape(portal) +
                  "\",\"ver_xml_url\":\"" + json_escape(ver_xml_url) +
                  "\",\"patches\":" + patches_json + "}");
    return;
  });
  (void)api.register_route("POST", "/api/tools/plugin", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/tools/payload", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/tools/kill_game", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    const int pid = get_game_pid();
    if (pid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true,\"pid\":" + std::to_string(pid) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/tools/restart_shellui", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    const int pid = get_shellui_pid();
    if (pid > 1)
      force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/cheats/toggle", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/patches/toggle", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/cheats/sync", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string out;
    const bool ok = IPC_Client::get_instance(true).download_cheats(nullptr, nullptr, out);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"async\":true,\"message\":\"Cheat sync started\"}"
                 : "{\"ok\":false,\"message\":\"Cheat sync failed\"}");
    return;
  });
  (void)api.register_route("GET", "/api/cheats/sync/status", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string out;
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_CHEAT_SYNC_STATUS, out, "", 5000);
    if (!ok || out.empty()) {
      send_json(fd, 200, "{\"state\":\"idle\"}");
      return;
    }
    send_json(fd, 200, out);
    return;
  });
  (void)api.register_route("POST", "/api/profiles", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || tid.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing tid\"}");
      return;
    }
    max::daemon::game_profiles::GameProfile gp;
    gp.enabled = true;
    gp.fan_threshold = 70;
    (void)extract_json_bool(body, "enabled", gp.enabled);
    (void)extract_json_bool(body, "overlay_enabled", gp.overlay_enabled);
    (void)extract_json_bool(body, "overlay_fps", gp.overlay_fps);
    (void)extract_json_bool(body, "force_120hz", gp.force_120hz);
    (void)extract_json_bool(body, "enable_fan_speed", gp.enable_fan_speed);
    (void)extract_json_int(body, "fan_threshold", gp.fan_threshold);
    (void)extract_json_string(body, "payload_path", gp.payload_path);
    (void)extract_json_bool(body, "payload_kill_on_exit", gp.payload_kill_on_exit);
    const bool ok = max::daemon::game_profiles::save_profile(tid, gp);
    send_json(fd, ok ? 200 : 400,
              ok ? "{\"ok\":true,\"message\":\"Profile saved\"}"
                 : "{\"ok\":false,\"message\":\"Invalid title ID\"}");
    return;
  });
  (void)api.register_route("POST", "/api/profiles/delete", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || tid.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing tid\"}");
      return;
    }
    const bool ok = max::daemon::game_profiles::delete_profile(tid);
    send_json(fd, ok ? 200 : 400,
              ok ? "{\"ok\":true,\"message\":\"Profile reset to global\"}"
                 : "{\"ok\":false,\"message\":\"Invalid title ID\"}");
    return;
  });
  auto load_hero_theme_cfg = [](std::string &theme, int &opacity) {
    theme = "sunset";
    opacity = 92;
    if (FILE *fp = std::fopen("/data/MaxHEN/hero_theme.cfg", "r")) {
      char buf[256];
      while (std::fgets(buf, sizeof(buf), fp)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
          line.pop_back();
        if (line.rfind("theme=", 0) == 0)
          theme = line.substr(6);
        else if (line.rfind("accent=", 0) == 0)
          theme = line.substr(7);
        else if (line.rfind("opacity=", 0) == 0) {
          const int p = std::atoi(line.substr(8).c_str());
          if (p >= 30 && p <= 100)
            opacity = p;
        }
      }
      std::fclose(fp);
    }
  };
  auto format_hero_theme_json = [](const std::string &theme, int opacity) {
    struct stat cst {};
    const bool has_custom =
        (::stat("/data/MaxHEN/hero_bg_custom.png", &cst) == 0 &&
         cst.st_size > 0);
    return "{\"ok\":true,\"theme\":\"" + json_escape(theme) +
           "\",\"accent\":\"" + json_escape(theme) +
           "\",\"opacity\":" + std::to_string(opacity) +
           ",\"has_custom_banner\":" + (has_custom ? "true" : "false") + "}";
  };

  (void)api.register_route("POST", "/api/hero-theme", [load_hero_theme_cfg, format_hero_theme_json](const HttpRequest &rq) {
    [[maybe_unused]] const int fd = rq.fd;
    [[maybe_unused]] const std::string &body = rq.body;
    std::string theme;
    int opacity = 92;
    bool reset_banner = false;
    load_hero_theme_cfg(theme, opacity);

    if (cJSON *j = cJSON_Parse(body.c_str())) {
      if (const cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "theme");
          cJSON_IsString(t) && t->valuestring && t->valuestring[0])
        theme = t->valuestring;
      else if (const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "accent");
               cJSON_IsString(a) && a->valuestring && a->valuestring[0])
        theme = a->valuestring;
      if (const cJSON *o = cJSON_GetObjectItemCaseSensitive(j, "opacity");
          cJSON_IsNumber(o)) {
        const int p = static_cast<int>(o->valuedouble);
        if (p >= 30 && p <= 100)
          opacity = p;
      }
      if (const cJSON *rb = cJSON_GetObjectItemCaseSensitive(j, "reset_banner");
          cJSON_IsBool(rb))
        reset_banner = cJSON_IsTrue(rb);
      cJSON_Delete(j);
    }

    if (reset_banner)
      (void)::unlink("/data/MaxHEN/hero_bg_custom.png");

    (void)::mkdir("/data/MaxHEN", 0777);
    const std::string cfg_body = "theme=" + theme + "\naccent=" + theme +
                                 "\nopacity=" + std::to_string(opacity) + "\n";
    if (write_file_atomic("/data/MaxHEN/hero_theme.cfg", cfg_body.data(),
                          cfg_body.size())) {
      send_json(fd, 200, format_hero_theme_json(theme, opacity));
    } else {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write hero_theme.cfg\"}");
    }
    return;
  });
  (void)api.register_route("POST", "/api/hero-banner", [](const HttpRequest &rq) {
    const int fd = rq.fd;
    const std::string &body = rq.body;
    if (body.size() < 16 || body.size() > 8 * 1024 * 1024) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Image must be between 16 B and 8 MB\"}");
      return;
    }
    const auto *b = reinterpret_cast<const uint8_t *>(body.data());
    const bool is_png = (b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G');
    const bool is_jpg = (b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF);
    if (!is_png && !is_jpg) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only PNG or JPEG images are supported\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN", 0777);
    if (!write_file_atomic("/data/MaxHEN/hero_bg_custom.png", body.data(),
                           body.size())) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to save custom banner\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"bytes\":" + std::to_string(body.size()) + "}");
  });
  (void)api.register_route("POST", "/api/tools/store_install", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/patches/sync", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string out;
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_SYNC_PATCHES, out, "", 60000);
    send_json(fd, ok ? 200 : 500,
              ok && !out.empty() ? out
                                 : "{\"ok\":false,\"message\":\"Patch sync failed\"}");
    return;
  });
  (void)api.register_route("POST", "/api/games/dump", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().start(FsTaskOp::Copy, false, {{src, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"async\":true,\"dest\":\"" + json_escape(dest) +
                  "\",\"message\":\"Dumping " + json_escape(tid) + " in background\"}");
    return;
  });
  (void)api.register_route("POST", "/api/games/launch", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
    max::daemon::game_profiles::on_pre_game_launch(tid);
    const int rc = launch_app_by_tid(tid.c_str());
    char rbuf[32]{};
    std::snprintf(rbuf, sizeof(rbuf), "0x%08x", static_cast<unsigned>(rc));
    send_json(fd, rc >= 0 ? 200 : 500,
              rc >= 0 ? "{\"ok\":true,\"message\":\"Launched\"}"
                      : (std::string("{\"ok\":false,\"message\":\"Launch failed (") +
                         rbuf + ")\"}"));
    return;
  });
  (void)api.register_route("POST", "/api/tools/sprx", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/config/raw", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string content;
    if (!extract_json_string(body, "content", content)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing content\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN", 0777);
    const bool ok = write_file_atomic("/data/MaxHEN/config.ini", content.data(),
                                      content.size());
    if (ok)
      (void)load_settings(true);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("GET", "/api/saves/backups", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/saves/restore", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
      (void)fs_task_queue().copy_recursive(dst_sd, snap, true, false);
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("GET", "/api/ps4mount/games", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    int st_code = 200;
    std::string resp;
    if (!proxy_local_http(8770, "GET", "/api/games", "", st_code, resp)) {
      send_json(fd, 200, "{\"ok\":false,\"offline\":true,\"message\":\"ps4mount not running on :8770\"}");
      return;
    }
    send_json(fd, st_code, resp);
    return;
  });
  (void)api.register_route("POST", "/api/ps4mount/action", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/system/backup_db", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string dest_root;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"/system_data/priv/mms/app.db", "/system_data/priv/mms/addcont.db"};
    for (const char *dbp : dbs) {
      const std::string wal = std::string(dbp) + "-wal";
      const std::string jrn = std::string(dbp) + "-journal";
      struct stat sst {};
      if (::stat(wal.c_str(), &sst) == 0 || ::stat(jrn.c_str(), &sst) == 0) {
        send_json(fd, 409, "{\"ok\":false,\"message\":\"DB has active -wal/-journal; close apps first\"}");
        return;
      }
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/system/diag_zip", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    handle_system_diag_zip(fd);
    return;
  });
  struct UrlImportState {
    std::mutex mu;
    bool running = false;
    std::string state = "idle"; // idle|running|ok|error
    std::string phase;
    int percent = 0;
    int extracted = 0;
    std::string message;
  };
  static UrlImportState g_url_import;

  auto mod_exts_for = [](bool patches_only) -> std::vector<const char *> {
    if (patches_only)
      return {".xml"};
    return {".json", ".mc4", ".shn"};
  };

  auto start_import_url_async = [mod_exts_for](
                                    int fd, const std::string &body,
                                    const char *dest_dir,
                                    const char *fallback_name,
                                    bool patches_only) {
    std::string url;
    const bool is_http =
        extract_json_string(body, "url", url) && url.rfind("http://", 0) == 0;
    const bool is_https = !is_http && url.rfind("https://", 0) == 0;
    if (!is_http && !is_https) {
      send_json(
          fd, 400,
          "{\"ok\":false,\"message\":\"URL must start with http:// or https://\"}");
      return;
    }
    {
      std::lock_guard<std::mutex> lk(g_url_import.mu);
      if (g_url_import.running) {
        send_json(fd, 409,
                  "{\"ok\":false,\"message\":\"Import already in progress\"}");
        return;
      }
      g_url_import.running = true;
      g_url_import.state = "running";
      g_url_import.phase = "downloading";
      g_url_import.percent = 10;
      g_url_import.extracted = 0;
      g_url_import.message.clear();
    }
    http::FsTaskItem item;
    item.from = url;
    item.to = dest_dir;
    const std::string fb = fallback_name;
    item.custom_fn = [url, dest_dir_s = std::string(dest_dir), fb, is_https,
                      patches_only, mod_exts_for](std::string &out_err) -> bool {
      const size_t sl = url.find_last_of('/');
      std::string fname = (sl == std::string::npos) ? fb : url.substr(sl + 1);
      const size_t qm = fname.find('?');
      if (qm != std::string::npos)
        fname.resize(qm);
      if (fname.empty() || !is_safe_segment(fname))
        fname = fb;
      const bool is_zip = http::ends_with_ci(fname, ".zip");
      mkdirs_for_parent(dest_dir_s + "/x");
      (void)::mkdir(dest_dir_s.c_str(), 0777);
      (void)::mkdir("/data/MaxHEN/tmp", 0777);
      const std::string dl_path =
          is_zip ? ("/data/MaxHEN/tmp/" + fb + ".zip")
                 : (dest_dir_s + "/" + fname);
      std::string err;
      bool dl_ok = false;
      if (is_https) {
        if (auto *hc = max::daemon::gdrive::default_curl_http_client()) {
          max::daemon::gdrive::HttpResponse resp;
          dl_ok = hc->download_to_file(url, "", dl_path, resp) &&
                  resp.status >= 200 && resp.status < 300;
          if (!dl_ok) {
            err = resp.error.empty()
                      ? ("HTTP download failed (" +
                         std::to_string(resp.status) + ")")
                      : resp.error;
          }
        } else {
          err = "HTTPS client unavailable in this build";
        }
      } else {
        dl_ok = download_http_pkg(url, dl_path, err, false);
      }
      if (!dl_ok) {
        (void)::unlink(dl_path.c_str());
        std::lock_guard<std::mutex> lk(g_url_import.mu);
        g_url_import.running = false;
        g_url_import.state = "error";
        g_url_import.phase = "error";
        g_url_import.percent = 0;
        g_url_import.message = err.empty() ? "Download failed" : err;
        out_err = g_url_import.message;
        return false;
      }
      int cnt = 1;
      if (is_zip) {
        {
          std::lock_guard<std::mutex> lk(g_url_import.mu);
          g_url_import.phase = "extracting";
          g_url_import.percent = 50;
        }
        const bool uok = http::extract_zip_flat_by_ext(
            dl_path, dest_dir_s, mod_exts_for(patches_only), cnt, err,
            [](int pct, int extracted) {
              std::lock_guard<std::mutex> lk(g_url_import.mu);
              g_url_import.percent = pct;
              g_url_import.extracted = extracted;
            });
        (void)::unlink(dl_path.c_str());
        if (!uok) {
          std::lock_guard<std::mutex> lk(g_url_import.mu);
          g_url_import.running = false;
          g_url_import.state = "error";
          g_url_import.phase = "error";
          g_url_import.percent = 0;
          g_url_import.message = err.empty() ? "Extract failed" : err;
          out_err = g_url_import.message;
          return false;
        }
      }
      std::lock_guard<std::mutex> lk(g_url_import.mu);
      g_url_import.running = false;
      g_url_import.state = "ok";
      g_url_import.phase = "done";
      g_url_import.percent = 100;
      g_url_import.extracted = cnt;
      g_url_import.message = "Imported " + std::to_string(cnt) + " file(s)";
      return true;
    };
    int q_status = 200;
    std::string q_err;
    if (!fs_task_queue().start(http::FsTaskOp::Custom, true, {std::move(item)},
                               false, q_status, q_err)) {
      std::lock_guard<std::mutex> lk(g_url_import.mu);
      g_url_import.running = false;
      g_url_import.state = "error";
      g_url_import.message = q_err.empty() ? "Task queue busy" : q_err;
      send_json(fd, q_status,
                "{\"ok\":false,\"message\":\"" +
                    json_escape(g_url_import.message) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"async\":true,\"message\":\"Import started\"}");
  };

  auto handle_import_file = [mod_exts_for](int fd, const std::string &body,
                                           const char *dest_dir,
                                           const char *fallback_name,
                                           bool patches_only) {
    std::string src_path;
    if (!extract_json_string(body, "path", src_path) ||
        !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    mkdirs_for_parent(std::string(dest_dir) + "/x");
    (void)::mkdir(dest_dir, 0777);
    const bool is_zip = http::ends_with_ci(src_path, ".zip");
    std::string err;
    if (is_zip) {
      int cnt = 0;
      if (!http::extract_zip_flat_by_ext(src_path, dest_dir,
                                         mod_exts_for(patches_only), cnt,
                                         err)) {
        send_json(fd, 500,
                  "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
        return;
      }
      send_json(fd, 200,
                "{\"ok\":true,\"extracted\":" + std::to_string(cnt) + "}");
      return;
    }
    const size_t sl = src_path.find_last_of('/');
    const std::string fname =
        (sl == std::string::npos) ? fallback_name : src_path.substr(sl + 1);
    if (!is_safe_segment(fname)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid filename\"}");
      return;
    }
    const std::string dst = std::string(dest_dir) + "/" + fname;
    if (!fs_task_queue().copy_recursive(src_path, dst, true, false)) {
      send_json(fd, 500,
                "{\"ok\":false,\"message\":\"Failed to copy file\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"saved\":\"" + json_escape(dst) + "\"}");
  };
  (void)api.register_route("GET", "/api/cheats/import/status",
                           [](const HttpRequest &rq) {
    std::lock_guard<std::mutex> lk(g_url_import.mu);
    send_json(rq.fd, 200,
              "{\"ok\":true,\"state\":\"" + g_url_import.state +
                  "\",\"phase\":\"" + json_escape(g_url_import.phase) +
                  "\",\"percent\":" + std::to_string(g_url_import.percent) +
                  ",\"extracted\":" + std::to_string(g_url_import.extracted) +
                  ",\"message\":\"" + json_escape(g_url_import.message) +
                  "\"}");
  });
  (void)api.register_route("POST", "/api/cheats/import_url",
                           [start_import_url_async](const HttpRequest &rq) {
    start_import_url_async(rq.fd, rq.body, "/data/MaxHEN/cheats",
                           "cheat_pack.zip", false);
  });
  (void)api.register_route("POST", "/api/cheats/import_file",
                           [handle_import_file](const HttpRequest &rq) {
    handle_import_file(rq.fd, rq.body, "/data/MaxHEN/cheats", "cheat.json",
                       false);
  });
  (void)api.register_route("POST", "/api/patches/import_url",
                           [start_import_url_async](const HttpRequest &rq) {
    start_import_url_async(rq.fd, rq.body, "/data/MaxHEN/patches/xml",
                           "patch_pack.zip", true);
  });
  (void)api.register_route("POST", "/api/patches/import_file",
                           [handle_import_file](const HttpRequest &rq) {
    handle_import_file(rq.fd, rq.body, "/data/MaxHEN/patches/xml", "patch.xml",
                       true);
  });
  (void)api.register_route("POST", "/api/system/restore_db", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string src_dir;
    if (!extract_json_string(body, "src", src_dir) || !is_safe_abs_path(src_dir))
      src_dir = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"app.db", "addcont.db"};
    for (const char *name : dbs) {
      const std::string sp = src_dir + "/" + name;
      const std::string dp = std::string("/system_data/priv/mms/") + name;
      const std::string wal = dp + "-wal";
      const std::string jrn = dp + "-journal";
      struct stat sst {};
      if (::stat(wal.c_str(), &sst) == 0 || ::stat(jrn.c_str(), &sst) == 0) {
        send_json(fd, 409, "{\"ok\":false,\"message\":\"Live DB has active -wal/-journal; close apps first\"}");
        return;
      }
      struct stat st {};
      if (::stat(sp.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 100) {
        char magic[16]{};
        const int sfd = ::open(sp.c_str(), O_RDONLY);
        const ssize_t nr = (sfd >= 0) ? ::read(sfd, magic, sizeof(magic)) : -1;
        if (sfd >= 0) ::close(sfd);
        if (nr != 16 || std::memcmp(magic, "SQLite format 3\0", 16) != 0) {
          send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid SQLite header in " + json_escape(name) + "\"}");
          return;
        }
        if (::stat(dp.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
          items.push_back({dp, dp + ".bak"});
        }
        items.push_back({sp, dp});
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No DB backup found in " + json_escape(src_dir) + "\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/system/clean_tmp", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
          (void)fs_task_queue().remove_recursive(fp, false);
        }
      }
      ::closedir(d);
    }
    send_json(fd, 200, "{\"ok\":true,\"freed\":" + std::to_string(freed) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/tools/notify", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string msg;
    if (!extract_json_string(body, "message", msg) || msg.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing message\"}");
      return;
    }
    max_notify(true, "%s", msg.c_str());
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("GET", "/api/media/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/media/zip", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("GET", "/api/trophies/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/trophies/backup", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/system/shutdown_stack", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Stopping MaxHEN stack...\"}");
    daemon_request_stack_shutdown();
    return;
  });
  (void)api.register_route("POST", "/api/system/emergency_poweroff", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Powering off cleanly...\"}");
    (void)max::daemon::spawn_detached_with_stack([]() {
      ::usleep(300000);
      perform_clean_poweroff();
    });
    return;
  });
  (void)api.register_route("POST", "/api/system/emergency_reboot", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Rebooting...\"}");
    (void)max::daemon::spawn_detached_with_stack([]() {
      ::usleep(300000);
      max::daemon::ntfs_mgr::unmount_all();
      ::sync();
      ::sleep(1);
      using RebootFn = int (*)();
      RebootFn fn = reinterpret_cast<RebootFn>(::dlsym(RTLD_DEFAULT, "sceKernelReboot"));
      if (fn) {
        (void)fn();
        ::sleep(10);
      }
      ::sync();
      (void)::syscall(55, 0);
    });
    return;
  });
  (void)api.register_route("GET", "/api/stats.json", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    handle_info(fd);
    return;
  });
  (void)api.register_route("GET", "/metrics", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("GET", "/api/system/speedtest_dl", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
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
    if (hn > 0 && !FsTaskQueue::write_all_fd(fd, hdr, static_cast<size_t>(hn)))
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
  });
  (void)api.register_route("GET", "/api/system/mounts", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/store/fetch", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("GET", "/api/klog/crashes", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/klog/snapshot", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
    const std::string p = max::daemon::klog::capture_crash_snapshot("manual snapshot");
    if (p.empty()) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write crash snapshot\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(p) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/trophies/restore", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), true, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Restoring trophies in background\"}");
    return;
  });
  (void)api.register_route("POST", "/api/trophies/delete", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string tpath;
    if (!extract_json_string(body, "path", tpath) || !is_safe_abs_path(tpath) ||
        tpath.rfind("/user/home/", 0) != 0 ||
        (tpath.find("/trophy2/") == std::string::npos &&
         tpath.find("/trophy/") == std::string::npos)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid trophy path\"}");
      return;
    }
    if (!fs_task_queue().remove_recursive(tpath)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to remove trophy folder\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("GET", "/api/saves/live", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/saves/delete_live", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    const bool ok = fs_task_queue().remove_recursive(sd);
    (void)fs_task_queue().remove_recursive(md);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false,\"message\":\"Delete failed\"}");
    return;
  });
  (void)api.register_route("GET", "/api/saves/scan_usb_ps4", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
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
  });
  (void)api.register_route("POST", "/api/saves/import_ps4", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().copy_recursive(src_path, dst_sd, true)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to copy save into PS5 savedata\"}");
      return;
    }
    if (!meta_path.empty() && is_safe_abs_path(meta_path)) {
      mkdirs_for_parent(dst_md);
      (void)fs_task_queue().copy_recursive(meta_path, dst_md, true);
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, false);
    send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\",\"uid\":\"" + json_escape(uid) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/saves/vault", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    send_json(fd, 200, max::daemon::game_profiles::get_save_vault_json());
    return;
  });
  (void)api.register_route("POST", "/api/saves/vault_sync", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string tid;
    if (extract_json_string(body, "tid", tid) && is_valid_tid(tid)) {
      max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
      send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\"}");
      return;
    }
    const int n = max::daemon::game_profiles::sync_all_save_vault();
    send_json(fd, 200, "{\"ok\":true,\"synced\":" + std::to_string(n) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/system/open_browser", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/browser/fetch", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string url;
    std::string custom_rules;
    bool shields = true;
    bool block_popups = true;
    if (!extract_json_string(body, "url", url) ||
        (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// and https:// URLs are supported\"}");
      return;
    }
    (void)extract_json_bool(body, "shields", shields);
    (void)extract_json_bool(body, "block_popups", block_popups);
    (void)extract_json_string(body, "custom_rules", custom_rules);
    static constexpr const char *kAdHosts[] = {
        "doubleclick.net", "googlesyndication.com", "google-analytics.com",
        "googletagmanager.com", "adservice.google", "taboola.com",
        "outbrain.com", "popads.net", "propellerads.com", "adnxs.com",
        "criteo.com", "scorecardresearch.com", "facebook.net",
        "amazon-adsystem.com", "pubmatic.com", "rubiconproject.com",
        "openx.net", "adsafeprotected.com", "moatads.com", "zedo.com",
        "revcontent.com", "mgid.com", "exoclick.com", "trafficjunky.com",
        "juicyads.com", "clickadu.com", "adsterra.com", "monetag.com",
        "hilltopads.net", "adcash.com", "popcash.net", "onclickalgo.com",
        "bidswitch.net", "casalemedia.com", "yieldmo.com", "sharethrough.com",
        "smartadserver.com", "33across.com", "spotxchange.com", "coinhive.com",
        "coin-hive.com", "jsecoin.com", "hotjar.com", "clarity.ms", "quantserve.com",
        "googleads.g.doubleclick.net", "youtube.com/pagead", "youtube.com/api/stats/ads",
        "s.youtube.com/api/stats/ads", "ad.doubleclick.net", "pagead2.googlesyndication.com"
    };
    auto is_ad_str = [&](const std::string &s) -> bool {
      for (const char *h : kAdHosts) {
        if (s.find(h) != std::string::npos) return true;
      }
      size_t cp = 0;
      while (cp < custom_rules.size()) {
        size_t ce = custom_rules.find_first_of(",|\n", cp);
        if (ce == std::string::npos) ce = custom_rules.size();
        const std::string tok = custom_rules.substr(cp, ce - cp);
        if (tok.size() >= 3 && s.find(tok) != std::string::npos) return true;
        cp = ce + 1;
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
    bool fetched_ok = false;
    if (auto *hc = max::daemon::gdrive::default_curl_http_client()) {
      max::daemon::gdrive::HttpResponse hresp;
      fetched_ok = hc->download_to_file(url, "", tmp_p, hresp) &&
                   hresp.status >= 200 && hresp.status < 400;
      if (!fetched_ok) {
        err = !hresp.error.empty()
                  ? hresp.error
                  : ("HTTP status " + std::to_string(hresp.status));
      }
    } else {
      fetched_ok = download_http_pkg(url, tmp_p, err, false);
    }
    if (!fetched_ok) {
      (void)::unlink(tmp_p.c_str());
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      if (st.st_size > 4 * 1024 * 1024) {
        (void)::unlink(tmp_p.c_str());
        send_json(fd, 200,
                  "{\"ok\":true,\"is_download\":true,\"download_url\":\"" +
                      json_escape(url) + "\"}");
        return;
      }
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
      strip_tag_with_ad("<ins", "</ins>");
      if (block_popups) {
        size_t wp = 0;
        while ((wp = html.find("window.open(", wp)) != std::string::npos) {
          html.replace(wp, 12, "void(0&&");
          ++blocked_count;
        }
      }
    }
    // Inject <base href="...">, Brave cosmetic CSS, and postMessage link/form bridge
    const std::string shield_css =
        shields
            ? "<style>[id*=\"ad-\"],[class*=\"ad-banner\"],[class*=\"adsbox\"],.adsbygoogle,iframe[src*=\"ads\"]{display:none!important;}</style>"
            : "";
    const std::string nav_bridge =
        "<script>(function(){document.addEventListener('click',function(e){var a=e.target&&e.target.closest?e.target.closest('a[href]'):null;if(!a)return;var h=a.href||'';if(!/^https?:/i.test(h))return;e.preventDefault();parent.postMessage({type:'mh_nav',url:h},'*');},true);document.addEventListener('submit',function(e){var f=e.target;if(!f||f.tagName!=='FORM')return;var act=f.action||location.href;if(!/^https?:/i.test(act))return;if((f.method||'get').toLowerCase()==='get'){e.preventDefault();var u=new URL(act);var fd=new FormData(f);fd.forEach(function(v,k){u.searchParams.set(k,String(v));});parent.postMessage({type:'mh_nav',url:u.toString()},'*');}},true);window.open=function(u){if(u&&/^https?:/i.test(u))parent.postMessage({type:'mh_popup',url:u},'*');return null;};})();</script>";
    const size_t hp = html.find("<head>");
    const std::string base_tag = "<base href=\"" + url + "\">" + shield_css + nav_bridge;
    if (hp != std::string::npos) html.insert(hp + 6, base_tag);
    else html = base_tag + html;
    send_json(fd, 200,
              "{\"ok\":true,\"blocked\":false,\"blocked_count\":" +
                  std::to_string(blocked_count) + ",\"url\":\"" +
                  json_escape(url) + "\",\"html\":\"" + json_escape(html) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/browser/profile", [](const HttpRequest &rq) {
    const int pfd = ::open("/data/MaxHEN/browser_profile.json", O_RDONLY);
    if (pfd < 0) {
      send_json(rq.fd, 200, "{\"ok\":true,\"profile\":{}}");
      return;
    }
    struct stat st {};
    std::string raw;
    if (::fstat(pfd, &st) == 0 && st.st_size > 0 && st.st_size <= 512 * 1024) {
      raw.resize(static_cast<size_t>(st.st_size));
      if (!read_at(pfd, 0, raw.data(), raw.size())) raw.clear();
    }
    ::close(pfd);
    if (raw.empty()) raw = "{}";
    send_json(rq.fd, 200, "{\"ok\":true,\"profile\":" + raw + "}");
    return;
  });
  (void)api.register_route("POST", "/api/browser/profile", [](const HttpRequest &rq) {
    if (rq.body.empty() || rq.body.size() > 512 * 1024) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid profile payload\"}");
      return;
    }
    const bool ok = atomic_write_file("/data/MaxHEN/browser_profile.json",
                                      rq.body.data(), rq.body.size());
    send_json(rq.fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/system/after_task_power", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string mode_s;
    (void)extract_json_string(body, "mode", mode_s);
    int mode = 0;
    if (mode_s == "rest") mode = 1;
    else if (mode_s == "shutdown") mode = 2;
    g_post_task_power.store(mode, std::memory_order_release);
    send_json(fd, 200, "{\"ok\":true,\"mode\":" + std::to_string(mode) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/saves/vault_mirror_usb", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    const int n = max::daemon::game_profiles::mirror_vault_to_usb();
    if (n < 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No /mnt/usb0 drive detected\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"mirrored\":" + std::to_string(n) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/saves/resign_param", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
            if (k_abs + 11 <= buf.size() &&
                std::memcmp(&buf[k_abs], "ACCOUNT_ID\0", 11) == 0 &&
                d_len >= 8 && d_abs + 8 <= buf.size()) {
              std::memcpy(&buf[d_abs], &acct_id, 8);
              (void)::lseek(sfd, static_cast<off_t>(d_abs), SEEK_SET);
              if (FsTaskQueue::write_all_fd(sfd, &acct_id, 8))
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
  });
  (void)api.register_route("POST", "/api/bridge/scan", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("GET", "/api/bridge/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("POST", "/api/bridge/pull", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().start(FsTaskOp::UrlDl, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/bridge/push", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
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
            struct timeval tv {10, 0};
            (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
            int one = 1;
            (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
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
  });
  (void)api.register_route("POST", "/api/sync/peer", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("GET", "/api/playtime", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             send_json(fd, 200,
                                       max::daemon::game_profiles::get_playtime_json());
                             });
  (void)api.register_route("GET", "/api/profiles", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;

                             const std::string tid = query_param(query, "tid");
                             send_json(fd, 200,
                                       tid.empty()
                                           ? max::daemon::game_profiles::get_all_profiles_json()
                                           : max::daemon::game_profiles::get_profile_json(tid));
                             });
  (void)api.register_route("GET", "/api/hero-theme", [load_hero_theme_cfg, format_hero_theme_json](const HttpRequest &rq) {
    std::string theme;
    int opacity = 92;
    load_hero_theme_cfg(theme, opacity);
    send_json(rq.fd, 200, format_hero_theme_json(theme, opacity));
  });
  (void)api.register_route("GET", "/", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             const size_t html_len = static_cast<size_t>(
                                 max_web_studio_html_end - max_web_studio_html_start);
                             send_response(fd, 200, "OK",
                                           "text/html; charset=utf-8",
                                           max_web_studio_html_start, html_len);
                             });
  (void)api.register_route("GET", "/api/info", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             handle_info(fd);
                             });
}

} // namespace max::daemon::remote_pkg_http::detail
