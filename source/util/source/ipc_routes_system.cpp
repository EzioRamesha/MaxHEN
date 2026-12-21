/* Copyright (C) 2026 MaxHEN
 *
 * Util daemon IPC routes: connection probes, PID, game version lookup, payload
 * launch, settings sync, daemon teardown, and retired compatibility ordinals.
 */
#include "util_ipc_routes.hpp"

#include "cheats/sync/http_transport_ps5.hpp"
#include "common_utils.h"
#include "faulthandler.h"
#include "ipc.hpp"
#include "max_cjson.hpp"
#include "miniz.h"
#include "util_language.h"
#include "util_platform.h"

#include <max/ipc_validation.hpp>
#include <max/payload.h>
#include <max/platform.h>
#include <max/ready.h>
#include <max/version.h>

#include <cerrno>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <unistd.h>

namespace max::util::ipc_routes {
namespace {

using max::ipc::PayloadKind;
using max::ipc::Reply;
using max::ipc::RequestContext;
using max::ipc::RouteEntry;

Reply handle_test_connection(const RequestContext &) { return Reply::ok(); }

Reply handle_daemon_pid(const RequestContext &) {
  return Reply::ok(std::to_string(static_cast<int>(getpid())));
}

Reply handle_get_game_ver(const RequestContext &ctx) {
  const std::string tid = max_cjson::string_item(ctx.json, "tid", "");
  if (!max::ipc::is_safe_title_id(tid)) {
    max_notify(true, "notify.game.tid_failed");
    return Reply::invalid("invalid tid");
  }

  char game_version[32] = {};
  if (util_resolve_game_version(tid.c_str(), game_version,
                                sizeof(game_version)) < 0 ||
      game_version[0] == '\0') {
    max_notify(true, "notify.game.version_failed");
    LOG_ERROR("Failed to get game version for %s", tid.c_str());
    return Reply::failed("version unavailable");
  }

  LOG_DEBUG("Resolved %s version: %s", tid.c_str(), game_version);
  return Reply::ok(game_version);
}

Reply handle_launch_payload(const RequestContext &ctx) {
  const std::string payload_path =
      max_cjson::string_item(ctx.json, "payload_path", "");
  const std::string title_id =
      max_cjson::string_item(ctx.json, "title_id", "");

  if (!max::ipc::is_safe_abs_path(payload_path)) {
    LOG_ERROR("BREW_UTIL_LAUNCH_PAYLOAD: invalid payload_path");
    return Reply::invalid("invalid payload_path");
  }

  LOG_INFO("Launching payload %s (key: %s)", payload_path.c_str(),
           title_id.c_str());
  const bool has_path_identity = max::ipc::is_payload_identity_key(
      title_id, MAX_PAYLOAD_IDENTITY_SIZE - 1);
  const bool launched =
      has_path_identity
          ? load_payload_with_key(payload_path.c_str(), title_id.c_str())
          : load_payload(payload_path.c_str());
  if (!launched) {
    max_notify(true, "notify.payload.load_failed", payload_path.c_str(),
                 title_id.c_str());
    return Reply::failed("payload launch failed");
  }

  max_notify(true, "notify.payload.launched", payload_path.c_str(),
               title_id.c_str());
  return Reply::ok();
}

Reply handle_reload_settings(const RequestContext &) {
  load_settings();
  return Reply::ok();
}

Reply handle_kill_daemon(const RequestContext &ctx) {
  /* Reply before exiting — use _exit() so detached workers (CheatSyncService,
   * IPC clients) cannot race with C++ static destructors, and never call
   * stop_util_ipc_server() from inside an IpcServer worker thread (which would
   * mutually pthread_join with ipc_server_loop). */
  fault_handler_set_enabled(false);
  max_ready_clear(MAX_READY_UTIL);
  ctx.flush_reply(Reply::ok());
  usleep(50 * 1000);
  (void)unlink(UTIL_IPC_SOC);
  _exit(1337);
}

Reply handle_retired_util_command(const RequestContext &ctx) {
  LOG_WARN("Util IPC retired command 0x%X: unsupported",
           static_cast<unsigned>(ctx.command));
  return Reply::invalid("unsupported legacy command");
}

Reply handle_check_update(const RequestContext &) {
  max::cheats::sync::Ps5HttpTransport http;
  max::cheats::sync::HttpRequest req{};
  req.url = "https://api.github.com/repos/EzioRamesha/MaxHEN/releases/latest";
  req.method = "GET";
  req.accept = "application/vnd.github+json";
  req.user_agent = "MaxHEN-Updater/1.0";
  req.timeout_ms = 15000;
  req.max_body_bytes = 256 * 1024;

  std::string body;
  const auto st = http.perform(req, [&](const void *p, size_t n) {
    body.append(static_cast<const char *>(p), n);
    return max::cheats::sync::SyncStatus::Ok;
  });
  if (st != max::cheats::sync::SyncStatus::Ok) {
    return Reply::failed(
        std::string("Update check failed: ") +
        max::cheats::sync::sync_status_name(st));
  }

  cJSON *root = cJSON_Parse(body.c_str());
  if (!root) {
    return Reply::failed("Invalid GitHub release JSON");
  }
  const cJSON *tag_item = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
  const cJSON *html_item = cJSON_GetObjectItemCaseSensitive(root, "html_url");
  const cJSON *pub_item = cJSON_GetObjectItemCaseSensitive(root, "published_at");
  const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
  std::string dl_url;
  if (cJSON_IsArray(assets)) {
    const int n = cJSON_GetArraySize(assets);
    for (int i = 0; i < n; ++i) {
      const cJSON *a = cJSON_GetArrayItem(assets, i);
      const cJSON *an = cJSON_GetObjectItemCaseSensitive(a, "name");
      const cJSON *au =
          cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
      if (cJSON_IsString(an) && cJSON_IsString(au) &&
          std::string(an->valuestring) == "MaxHEN.elf") {
        dl_url = au->valuestring;
        break;
      }
    }
  }
  cJSON *out = cJSON_CreateObject();
  cJSON_AddBoolToObject(out, "ok", 1);
  cJSON_AddStringToObject(out, "current", MAXHEN_VERSION);
  cJSON_AddStringToObject(
      out, "latest", cJSON_IsString(tag_item) ? tag_item->valuestring : "");
  cJSON_AddStringToObject(
      out, "url", cJSON_IsString(html_item) ? html_item->valuestring : "");
  cJSON_AddStringToObject(
      out, "published_at", cJSON_IsString(pub_item) ? pub_item->valuestring : "");
  cJSON_AddStringToObject(out, "download_url", dl_url.c_str());
  char *printed = cJSON_PrintUnformatted(out);
  std::string resp = printed ? printed : "{}";
  if (printed)
    cJSON_free(printed);
  cJSON_Delete(out);
  cJSON_Delete(root);
  return Reply::ok(std::move(resp));
}

static void copy_file_atomic(const std::string &src, const std::string &dst) {
  const int in_fd = ::open(src.c_str(), O_RDONLY);
  if (in_fd < 0)
    return;
  const std::string tmp = dst + ".tmp";
  const int out_fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    ::close(in_fd);
    return;
  }
  std::vector<char> buf(64 * 1024);
  bool ok = true;
  for (;;) {
    const ssize_t r = ::read(in_fd, buf.data(), buf.size());
    if (r == 0)
      break;
    if (r < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    size_t off = 0;
    while (off < static_cast<size_t>(r)) {
      const ssize_t w = ::write(out_fd, buf.data() + off,
                                static_cast<size_t>(r) - off);
      if (w <= 0) {
        if (w < 0 && errno == EINTR)
          continue;
        ok = false;
        break;
      }
      off += static_cast<size_t>(w);
    }
    if (!ok)
      break;
  }
  ::close(in_fd);
  if (ok && ::fsync(out_fd) != 0)
    ok = false;
  if (::close(out_fd) != 0)
    ok = false;
  if (ok && ::rename(tmp.c_str(), dst.c_str()) == 0) {
    const size_t slash = dst.find_last_of('/');
    if (slash != std::string::npos) {
      const int dfd = ::open(dst.substr(0, slash).c_str(), O_RDONLY);
      if (dfd >= 0) {
        (void)::fsync(dfd);
        ::close(dfd);
      }
    }
  } else {
    (void)::unlink(tmp.c_str());
  }
}

static bool contains_ci(const char *hay, const char *needle) {
  if (!hay || !needle)
    return false;
  const size_t nlen = std::strlen(needle);
  for (const char *p = hay; *p; ++p) {
    size_t i = 0;
    while (i < nlen && p[i] &&
           std::tolower(static_cast<unsigned char>(p[i])) ==
               std::tolower(static_cast<unsigned char>(needle[i]))) {
      ++i;
    }
    if (i == nlen)
      return true;
  }
  return false;
}

static bool sync_existing_elf_in_dir(const std::string &dir,
                                     const std::string &src, int depth) {
  if (depth > 3)
    return false;
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return false;
  bool updated_any = false;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (de->d_name[0] == '.')
      continue;
    const std::string full = dir + "/" + de->d_name;
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      if (sync_existing_elf_in_dir(full, src, depth + 1))
        updated_any = true;
    } else if (S_ISREG(st.st_mode) && contains_ci(de->d_name, "maxhen") &&
               contains_ci(de->d_name, ".elf")) {
      copy_file_atomic(src, full);
      updated_any = true;
    }
  }
  ::closedir(d);
  return updated_any;
}

Reply handle_install_payload_url(const RequestContext &ctx) {
  if (!ctx.json)
    return Reply::invalid("Invalid JSON");
  const cJSON *repo_item = cJSON_GetObjectItemCaseSensitive(ctx.json, "repo");
  const cJSON *asset_item = cJSON_GetObjectItemCaseSensitive(ctx.json, "asset");
  if (!cJSON_IsString(repo_item) || !repo_item->valuestring ||
      !cJSON_IsString(asset_item) || !asset_item->valuestring) {
    return Reply::invalid("Missing repo or asset");
  }
  const std::string repo = repo_item->valuestring;
  const std::string asset = asset_item->valuestring;
  if (repo.find("..") != std::string::npos || asset.find('/') != std::string::npos ||
      asset.find("..") != std::string::npos || asset.empty()) {
    return Reply::invalid("Invalid repo or asset");
  }

  max::cheats::sync::Ps5HttpTransport http;
  const std::string api_url =
      "https://api.github.com/repos/" + repo + "/releases/latest";
  std::string dl_url =
      "https://github.com/" + repo + "/releases/latest/download/" + asset;
  std::string tag = "latest";
  {
    max::cheats::sync::HttpRequest api_req{};
    api_req.url = api_url.c_str();
    api_req.method = "GET";
    api_req.accept = "application/vnd.github+json";
    api_req.user_agent = "MaxHEN-Store/1.0";
    api_req.timeout_ms = 15000;
    api_req.max_body_bytes = 256 * 1024;
    std::string body;
    if (http.perform(api_req, [&](const void *p, size_t n) {
          body.append(static_cast<const char *>(p), n);
          return max::cheats::sync::SyncStatus::Ok;
        }) == max::cheats::sync::SyncStatus::Ok) {
      if (cJSON *root = cJSON_Parse(body.c_str())) {
        const cJSON *ti = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
        if (cJSON_IsString(ti) && ti->valuestring)
          tag = ti->valuestring;
        const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
        if (cJSON_IsArray(assets)) {
          for (int i = 0; i < cJSON_GetArraySize(assets); ++i) {
            const cJSON *a = cJSON_GetArrayItem(assets, i);
            const cJSON *an = cJSON_GetObjectItemCaseSensitive(a, "name");
            const cJSON *au = cJSON_GetObjectItemCaseSensitive(
                a, "browser_download_url");
            if (cJSON_IsString(an) && cJSON_IsString(au) &&
                std::string(an->valuestring) == asset) {
              dl_url = au->valuestring;
              break;
            }
          }
        }
        cJSON_Delete(root);
      }
    }
  }

  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/payloads", 0777);
  const std::string tmp_path = "/data/MaxHEN/payloads/" + asset + ".tmp";
  const std::string final_path = "/data/MaxHEN/payloads/" + asset;
  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return Reply::failed("Cannot open payload staging file");

  max::cheats::sync::HttpRequest dl_req{};
  dl_req.url = dl_url.c_str();
  dl_req.method = "GET";
  dl_req.user_agent = "MaxHEN-Store/1.0";
  dl_req.timeout_ms = 45000;
  dl_req.max_body_bytes = 32 * 1024 * 1024;
  size_t total_bytes = 0;
  unsigned char magic[4]{};
  bool write_err = false;
  const auto st = http.perform(dl_req, [&](const void *p, size_t n) {
    const auto *cur = static_cast<const unsigned char *>(p);
    for (size_t i = 0; i < n && total_bytes + i < 4; ++i)
      magic[total_bytes + i] = cur[i];
    size_t rem = n;
    while (rem > 0) {
      const ssize_t w = ::write(fd, cur, rem);
      if (w <= 0) {
        if (w < 0 && errno == EINTR)
          continue;
        write_err = true;
        return max::cheats::sync::SyncStatus::Io;
      }
      cur += w;
      rem -= static_cast<size_t>(w);
    }
    total_bytes += n;
    return max::cheats::sync::SyncStatus::Ok;
  });
  (void)::close(fd);
  if (st != max::cheats::sync::SyncStatus::Ok || write_err ||
      total_bytes < 512 || std::memcmp(magic, "\x7f" "ELF", 4) != 0) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed("Payload download failed or invalid ELF");
  }
  if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed("Failed to save payload ELF");
  }
  return Reply::ok("{\"ok\":true,\"path\":\"" + final_path +
                   "\",\"tag\":\"" + tag + "\",\"bytes\":" +
                   std::to_string(total_bytes) + "}");
}

Reply handle_sync_patches(const RequestContext &) {
  max::cheats::sync::Ps5HttpTransport http;
  std::vector<std::string> dl_urls;
  std::string tag = "latest";
  {
    max::cheats::sync::HttpRequest api_req{};
    api_req.url =
        "https://api.github.com/repos/illusionyy/libhijacker-game-patch/releases/latest";
    api_req.method = "GET";
    api_req.accept = "application/vnd.github+json";
    api_req.user_agent = "MaxHEN-PatchSync/1.0";
    api_req.timeout_ms = 15000;
    api_req.max_body_bytes = 256 * 1024;
    std::string body;
    if (http.perform(api_req, [&](const void *p, size_t n) {
          body.append(static_cast<const char *>(p), n);
          return max::cheats::sync::SyncStatus::Ok;
        }) == max::cheats::sync::SyncStatus::Ok) {
      if (cJSON *root = cJSON_Parse(body.c_str())) {
        const cJSON *ti = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
        if (cJSON_IsString(ti) && ti->valuestring)
          tag = ti->valuestring;
        const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
        if (cJSON_IsArray(assets)) {
          for (int i = 0; i < cJSON_GetArraySize(assets); ++i) {
            const cJSON *a = cJSON_GetArrayItem(assets, i);
            const cJSON *an = cJSON_GetObjectItemCaseSensitive(a, "name");
            const cJSON *au = cJSON_GetObjectItemCaseSensitive(
                a, "browser_download_url");
            if (cJSON_IsString(an) && cJSON_IsString(au)) {
              const std::string nm(an->valuestring);
              if (nm.size() > 4 && nm.substr(nm.size() - 4) == ".zip") {
                dl_urls.emplace_back(au->valuestring);
                break;
              }
            }
          }
        }
        cJSON_Delete(root);
      }
    }
  }
  dl_urls.emplace_back(
      "https://codeload.github.com/illusionyy/PS-Game-Patch/zip/refs/heads/main");
  dl_urls.emplace_back(
      "https://codeload.github.com/notmaj0r/CheatRunner_Patches/zip/refs/heads/main");

  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  (void)::mkdir("/data/MaxHEN/patches", 0777);
  (void)::mkdir("/data/MaxHEN/patches/xml", 0777);

  int total_extracted = 0;
  int sources_ok = 0;
  for (size_t idx = 0; idx < dl_urls.size(); ++idx) {
    const std::string zip_path =
        "/data/MaxHEN/tmp/patch_sync_" + std::to_string(idx) + ".zip";
    const int fd =
        ::open(zip_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
      continue;

    max::cheats::sync::HttpRequest dl_req{};
    dl_req.url = dl_urls[idx].c_str();
    dl_req.method = "GET";
    dl_req.user_agent = "MaxHEN-PatchSync/1.0";
    dl_req.timeout_ms = 45000;
    dl_req.max_body_bytes = 64 * 1024 * 1024;
    bool write_err = false;
    const auto st = http.perform(dl_req, [&](const void *p, size_t n) {
      const auto *cur = static_cast<const char *>(p);
      size_t rem = n;
      while (rem > 0) {
        const ssize_t w = ::write(fd, cur, rem);
        if (w <= 0) {
          if (w < 0 && errno == EINTR)
            continue;
          write_err = true;
          return max::cheats::sync::SyncStatus::Io;
        }
        cur += w;
        rem -= static_cast<size_t>(w);
      }
      return max::cheats::sync::SyncStatus::Ok;
    });
    (void)::close(fd);
    if (st != max::cheats::sync::SyncStatus::Ok || write_err) {
      (void)::unlink(zip_path.c_str());
      continue;
    }

    mz_zip_archive zip{};
    int extracted = 0;
    if (mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) {
      const mz_uint num = mz_zip_reader_get_num_files(&zip);
      for (mz_uint i = 0; i < num; ++i) {
        mz_zip_archive_file_stat fstat{};
        if (!mz_zip_reader_file_stat(&zip, i, &fstat) || fstat.m_is_directory)
          continue;
        std::string fname(fstat.m_filename);
        const size_t sl = fname.find_last_of('/');
        if (sl != std::string::npos)
          fname = fname.substr(sl + 1);
        if (fname.size() < 5 || fname.substr(fname.size() - 4) != ".xml")
          continue;
        const std::string out_xml = "/data/MaxHEN/patches/xml/" + fname;
        if (mz_zip_reader_extract_to_file(&zip, i, out_xml.c_str(), 0))
          ++extracted;
      }
      mz_zip_reader_end(&zip);
    }
    (void)::unlink(zip_path.c_str());
    if (extracted > 0) {
      total_extracted += extracted;
      ++sources_ok;
    }
  }
  if (total_extracted == 0)
    return Reply::failed("No .xml patches downloaded from any source");
  return Reply::ok("{\"ok\":true,\"count\":" +
                   std::to_string(total_extracted) + ",\"sources\":" +
                   std::to_string(sources_ok) + ",\"tag\":\"" + tag + "\"}");
}

Reply handle_download_kstuff(const RequestContext &) {
  max::cheats::sync::Ps5HttpTransport http;
  std::string dl_url =
      "https://github.com/EchoStretch/kstuff-ng/releases/latest/download/kstuff.elf";
  std::string tag = "latest";

  {
    max::cheats::sync::HttpRequest api_req{};
    api_req.url =
        "https://api.github.com/repos/EchoStretch/kstuff-ng/releases/latest";
    api_req.method = "GET";
    api_req.accept = "application/vnd.github+json";
    api_req.user_agent = "MaxHEN-KstuffFetcher/1.0";
    api_req.timeout_ms = 15000;
    api_req.max_body_bytes = 256 * 1024;

    std::string api_body;
    const auto api_st = http.perform(api_req, [&](const void *p, size_t n) {
      api_body.append(static_cast<const char *>(p), n);
      return max::cheats::sync::SyncStatus::Ok;
    });
    if (api_st == max::cheats::sync::SyncStatus::Ok) {
      cJSON *root = cJSON_Parse(api_body.c_str());
      if (root) {
        const cJSON *tag_item =
            cJSON_GetObjectItemCaseSensitive(root, "tag_name");
        if (cJSON_IsString(tag_item) && tag_item->valuestring &&
            tag_item->valuestring[0]) {
          tag = tag_item->valuestring;
        }
        const cJSON *assets =
            cJSON_GetObjectItemCaseSensitive(root, "assets");
        if (cJSON_IsArray(assets)) {
          const int n = cJSON_GetArraySize(assets);
          for (int i = 0; i < n; ++i) {
            const cJSON *a = cJSON_GetArrayItem(assets, i);
            const cJSON *an = cJSON_GetObjectItemCaseSensitive(a, "name");
            const cJSON *au = cJSON_GetObjectItemCaseSensitive(
                a, "browser_download_url");
            if (cJSON_IsString(an) && cJSON_IsString(au) &&
                std::string(an->valuestring) == "kstuff.elf") {
              dl_url = au->valuestring;
              break;
            }
          }
        }
        cJSON_Delete(root);
      }
    }
  }

  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  const std::string tmp_path = "/data/MaxHEN/tmp/kstuff.elf.tmp";
  const std::string final_path = "/data/MaxHEN/tmp/kstuff.elf";
  const int fd =
      ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return Reply::failed("Cannot open kstuff staging file");

  max::cheats::sync::HttpRequest dl_req{};
  dl_req.url = dl_url.c_str();
  dl_req.method = "GET";
  dl_req.user_agent = "MaxHEN-KstuffFetcher/1.0";
  dl_req.timeout_ms = 45000;
  dl_req.max_body_bytes = 32 * 1024 * 1024;

  size_t total_bytes = 0;
  unsigned char magic[4]{};
  bool write_err = false;
  const auto st = http.perform(dl_req, [&](const void *p, size_t n) {
    const auto *cur = static_cast<const unsigned char *>(p);
    for (size_t i = 0; i < n && total_bytes + i < 4; ++i)
      magic[total_bytes + i] = cur[i];
    size_t rem = n;
    while (rem > 0) {
      const ssize_t w = ::write(fd, cur, rem);
      if (w < 0) {
        if (errno == EINTR)
          continue;
        write_err = true;
        return max::cheats::sync::SyncStatus::Io;
      }
      if (w == 0) {
        write_err = true;
        return max::cheats::sync::SyncStatus::Io;
      }
      cur += w;
      rem -= static_cast<size_t>(w);
    }
    total_bytes += n;
    return max::cheats::sync::SyncStatus::Ok;
  });
  const int close_rc = ::close(fd);
  if (st != max::cheats::sync::SyncStatus::Ok || write_err || close_rc != 0 ||
      total_bytes < 4096 || std::memcmp(magic, "\x7f" "ELF", 4) != 0) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed("kstuff download failed or invalid ELF");
  }
  if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed("Failed to stage kstuff.elf");
  }
  LOG_INFO("[kstuff] fetched %s (%zu bytes) -> %s", tag.c_str(), total_bytes,
           final_path.c_str());
  return Reply::ok("{\"ok\":true,\"path\":\"" + final_path +
                   "\",\"tag\":\"" + tag + "\",\"bytes\":" +
                   std::to_string(total_bytes) + "}");
}

Reply handle_download_update(const RequestContext &ctx) {
  if (!ctx.json)
    return Reply::invalid("Invalid JSON");
  const cJSON *url_item = cJSON_GetObjectItemCaseSensitive(ctx.json, "url");
  if (!cJSON_IsString(url_item) || !url_item->valuestring)
    return Reply::invalid("Missing url");
  const std::string url = url_item->valuestring;
  if (url.rfind("https://github.com/EzioRamesha/MaxHEN/", 0) != 0 &&
      url.rfind("https://objects.githubusercontent.com/", 0) != 0) {
    return Reply::invalid("Untrusted update URL");
  }

  (void)::mkdir("/data/MaxHEN/updates", 0777);
  const std::string tmp_path = "/data/MaxHEN/updates/MaxHEN.elf.tmp";
  const std::string final_path = "/data/MaxHEN/updates/MaxHEN.elf";
  const int fd =
      ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return Reply::failed("Cannot open update staging file");

  max::cheats::sync::Ps5HttpTransport http;
  max::cheats::sync::HttpRequest req{};
  req.url = url.c_str();
  req.method = "GET";
  req.user_agent = "MaxHEN-Updater/1.0";
  req.timeout_ms = 60000;
  req.max_body_bytes = 32 * 1024 * 1024;

  size_t total_bytes = 0;
  uint8_t magic[4]{};
  size_t magic_len = 0;
  bool write_err = false;
  const auto st = http.perform(req, [&](const void *p, size_t n) {
    const auto *cur = static_cast<const char *>(p);
    if (magic_len < 4 && n > 0) {
      const size_t take = std::min(static_cast<size_t>(4 - magic_len), n);
      std::memcpy(magic + magic_len, cur, take);
      magic_len += take;
    }
    size_t rem = n;
    while (rem > 0) {
      const ssize_t w = ::write(fd, cur, rem);
      if (w < 0) {
        if (errno == EINTR)
          continue;
        write_err = true;
        return max::cheats::sync::SyncStatus::Io;
      }
      if (w == 0) {
        write_err = true;
        return max::cheats::sync::SyncStatus::Io;
      }
      cur += w;
      rem -= static_cast<size_t>(w);
    }
    total_bytes += n;
    return max::cheats::sync::SyncStatus::Ok;
  });
  const bool valid_elf =
      (magic_len == 4 && magic[0] == 0x7Fu && magic[1] == 'E' &&
       magic[2] == 'L' && magic[3] == 'F' && total_bytes >= 64 * 1024);
  const int fsync_rc = (st == max::cheats::sync::SyncStatus::Ok && !write_err &&
                        valid_elf)
                           ? ::fsync(fd)
                           : 0;
  const int close_rc = ::close(fd);
  if (st != max::cheats::sync::SyncStatus::Ok || write_err || fsync_rc != 0 ||
      close_rc != 0 || !valid_elf) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed(
        !valid_elf
            ? "Downloaded file is not a valid MaxHEN ELF binary"
            : (std::string("Update download failed: ") +
               max::cheats::sync::sync_status_name(st)));
  }
  if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return Reply::failed("Failed to stage update ELF");
  }
  (void)::mkdir("/data/payloads", 0777);
  copy_file_atomic(final_path, "/data/payloads/MaxHEN.elf");
  struct stat eta_st {};
  if (::stat("/data/etaHEN/payloads", &eta_st) == 0 && S_ISDIR(eta_st.st_mode))
    copy_file_atomic(final_path, "/data/etaHEN/payloads/MaxHEN.elf");
  struct stat pld_st {};
  if (::stat("/data/pldmgr/payloads", &pld_st) == 0 && S_ISDIR(pld_st.st_mode)) {
    if (!sync_existing_elf_in_dir("/data/pldmgr/payloads", final_path, 0)) {
      (void)::mkdir("/data/pldmgr/payloads/local", 0777);
      copy_file_atomic(final_path, "/data/pldmgr/payloads/local/MaxHEN.elf");
    }
  }
  struct stat auto_st {};
  if (::stat("/data/ps5_autoloader", &auto_st) == 0 && S_ISDIR(auto_st.st_mode))
    (void)sync_existing_elf_in_dir("/data/ps5_autoloader", final_path, 0);
  return Reply::ok("{\"ok\":true,\"path\":\"" + final_path +
                   "\",\"bytes\":" + std::to_string(total_bytes) + "}");
}

constexpr RouteEntry kSystemRoutes[] = {
    {BREW_UTIL_TEST_CONNECTION, PayloadKind::None, handle_test_connection,
     "BREW_UTIL_TEST_CONNECTION"},
    {BREW_UTIL_DAEMON_PID, PayloadKind::None, handle_daemon_pid,
     "BREW_UTIL_DAEMON_PID"},
    {BREW_UTIL_GET_GAME_VER, PayloadKind::Json, handle_get_game_ver,
     "BREW_UTIL_GET_GAME_VER"},
    {BREW_UTIL_LAUNCH_PAYLOAD, PayloadKind::Json, handle_launch_payload,
     "BREW_UTIL_LAUNCH_PAYLOAD"},
    {BREW_RELOAD_SETTINGS, PayloadKind::None, handle_reload_settings,
     "BREW_RELOAD_SETTINGS"},
    {BREW_KILL_DAEMON, PayloadKind::None, handle_kill_daemon,
     "BREW_KILL_DAEMON"},
    {BREW_UTIL_LAUNCH_ELFLDR, PayloadKind::None, handle_retired_util_command,
     "BREW_UTIL_LAUNCH_ELFLDR"},
    {BREW_UTIL_UNUSED_FTP_TOGGLE, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_FTP_TOGGLE"},
    {BREW_UTIL_UNUSED_KLOG, PayloadKind::None, handle_retired_util_command,
     "BREW_UTIL_UNUSED_KLOG"},
    {BREW_UTIL_UNUSED_DPI_TOGGLE, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_DPI_TOGGLE"},
    {BREW_UTIL_UNUSED_SHELLUI_ON_STANDBY, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_SHELLUI_ON_STANDBY"},
    {BREW_UTIL_UNUSED_RELOAD_CHEATS, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_RELOAD_CHEATS"},
    {BREW_UTIL_DOWNLOAD_KSTUFF, PayloadKind::None,
     handle_download_kstuff, "BREW_UTIL_DOWNLOAD_KSTUFF"},
    {BREW_UTIL_UNUSED_LEGACY_CMD_SERVER, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_LEGACY_CMD_SERVER"},
    {BREW_UTIL_UNUSED_LEGACY_SERVICE_SCAN, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_LEGACY_SERVICE_SCAN"},
    {BREW_UTIL_UNUSED_LEGACY_SERVICE_TOGGLE, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_LEGACY_SERVICE_TOGGLE"},
    {BREW_UTIL_UNUSED_FTP_STATUS, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_FTP_STATUS"},
    {BREW_UTIL_UNUSED_FTP_RECOVER, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_FTP_RECOVER"},
    {BREW_UTIL_UNUSED_SHADOWMOUNT_TOGGLE, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_SHADOWMOUNT_TOGGLE"},
    {BREW_UTIL_UNUSED_SHADOWMOUNT_STATUS, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_SHADOWMOUNT_STATUS"},
    {BREW_UTIL_UNUSED_DPI_STATUS, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_DPI_STATUS"},
    {BREW_UTIL_UNUSED_SET_SYSTEM_LANG, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_SET_SYSTEM_LANG"},
    {BREW_UTIL_UNUSED_CLEAR_GAME_PATCHES, PayloadKind::None,
     handle_retired_util_command, "BREW_UTIL_UNUSED_CLEAR_GAME_PATCHES"},
    {BREW_UTIL_CHECK_UPDATE, PayloadKind::None, handle_check_update,
     "BREW_UTIL_CHECK_UPDATE"},
    {BREW_UTIL_DOWNLOAD_UPDATE, PayloadKind::Json, handle_download_update,
     "BREW_UTIL_DOWNLOAD_UPDATE"},
    {BREW_UTIL_SYNC_PATCHES, PayloadKind::None, handle_sync_patches,
     "BREW_UTIL_SYNC_PATCHES"},
    {BREW_UTIL_INSTALL_PAYLOAD_URL, PayloadKind::Json,
     handle_install_payload_url, "BREW_UTIL_INSTALL_PAYLOAD_URL"},
};

} // namespace

void register_system_routes(max::ipc::CommandRouter &router) {
  (void)router.register_routes(kSystemRoutes);
}

} // namespace max::util::ipc_routes
