#pragma once

#include "dl_queue.hpp"
#include "fs_task_queue.hpp"
#include "http_router.hpp"
#include "pkg_stream.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
extern const char max_web_studio_html_start[];
extern const char max_web_studio_html_end[];
}

namespace max::daemon::remote_pkg_http::detail {

constexpr const char *kPkgStageDir = "/data/MaxHEN/pkgs";
constexpr size_t kIoBufBytes = 2 * 1024 * 1024;
constexpr size_t kCopyBufBytes = 4 * 1024 * 1024;
constexpr size_t kMaxTextEditBytes = 512 * 1024;

extern std::atomic<int> g_post_task_power;
extern std::time_t g_start_time;

int launch_app_by_tid(const char *tid);
void send_response(int fd, int status, const char *status_text,
                   const char *content_type, const char *body, size_t len);
void send_json(int fd, int status, const std::string &json);

std::string sanitize_file_name(std::string raw);
bool is_safe_segment(std::string_view s);
bool is_protected_root(const std::string &p);
bool is_protected_resolved_path(const std::string &p);
void get_fs_space(const std::string &p, uint64_t &free_b, uint64_t &total_b);

http::FsTaskQueue &fs_task_queue();
http::PkgStreamManager &pkg_stream_mgr();
http::DlQueue &dl_queue();

bool download_http_pkg(const std::string &url, const std::string &dest_path,
                       std::string &err_out, bool track_task = false);
bool is_port_open_local(uint16_t port);
void handle_info(int fd);
bool sha256_file_hex(const std::string &path, std::string &out_hex);
bool read_at(int fd, uint64_t offset, void *buf, size_t len);

struct SfoFields {
  std::string title;
  std::string title_id;
  std::string category;
  std::string version;
};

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

void parse_sfo_bytes(const uint8_t *sfo, size_t sfo_sz, SfoFields &out);
PkgMeta inspect_pkg_file(const std::string &file_path);
void mkdirs_for_parent(const std::string &file_path);
bool unzip_archive(const std::string &zip_path_in, const std::string &dest_dir,
                   int &out_files, std::string &err, bool track_task = false);
bool zip_create_archive(const std::string &src, const std::string &dst_zip,
                        std::string &err, bool track_task = false);
void handle_fs_list(int fd, std::string dir_path);
void handle_fs_download(int fd, const std::string &file_path,
                        bool inline_view = false,
                        const std::string &range_hdr = "");
void handle_pkg_preview(int fd, const std::string &file_path);
void handle_pkg_icon(int fd, const std::string &file_path);
void handle_pkg_entry(int fd, const std::string &file_path,
                      const std::string &id_str);
void handle_fs_read(int fd, const std::string &file_path);
bool stream_upload_to_file(int fd, const std::string &req, size_t body_off,
                           uint64_t content_len, const std::string &dest_path);
bool proxy_http_host(const std::string &host_ip, uint16_t port,
                     const std::string &method,
                     const std::string &path_and_query,
                     const std::string &req_body, int &out_status,
                     std::string &out_body);
bool proxy_local_http(uint16_t port, const std::string &method,
                      const std::string &path_and_query,
                      const std::string &req_body, int &out_status,
                      std::string &out_body);
void handle_system_diag_zip(int fd);
void now_playing_set_meta(const std::string &title, const std::string &artist,
                          const std::string &album);
void now_playing_set_cover(const std::vector<uint8_t> &img);
void now_playing_clear();

void register_fs_routes(http::HttpRouter &api, http::HttpRouter &stream);
void register_pkg_routes(http::HttpRouter &api, http::HttpRouter &stream);
void register_system_routes(http::HttpRouter &api, http::HttpRouter &stream);
void register_mem_routes(http::HttpRouter &api);
void register_gdrive_routes(http::HttpRouter &api);

} // namespace max::daemon::remote_pkg_http::detail
