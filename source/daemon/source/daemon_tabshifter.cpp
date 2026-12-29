#include "daemon_tabshifter.hpp"

#include "http_codec.hpp"
#include <max/log.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::tabshifter {
namespace {

constexpr const char *kAppInfoDb = "/system_data/priv/mms/appinfo.db";
constexpr const char *kAppDb = "/system_data/priv/mms/app.db";
constexpr const char *kBackupDir = "/data/MaxHEN/db_backups";
constexpr const char *kAppInfoBak = "/data/MaxHEN/db_backups/appinfo.db.bak";
constexpr const char *kAppBak = "/data/MaxHEN/db_backups/app.db.bak";

std::mutex g_mu;

bool file_exists(const std::string &p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0;
}

bool has_active_journal(const std::string &db_path) {
  struct stat st {};
  if (::stat((db_path + "-journal").c_str(), &st) == 0 && st.st_size > 0) {
    return true;
  }
  if (::stat((db_path + "-wal").c_str(), &st) == 0 && st.st_size > 0) {
    return true;
  }
  return false;
}

bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out,
                     std::string &err_out) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    err_out = "Cannot open " + path;
    return false;
  }
  const std::streamsize sz = ifs.tellg();
  if (sz < 100 || sz > 256 * 1024 * 1024) {
    err_out = "Unexpected DB size for " + path;
    return false;
  }
  ifs.seekg(0, std::ios::beg);
  out.resize(static_cast<size_t>(sz));
  if (!ifs.read(reinterpret_cast<char *>(out.data()), sz)) {
    err_out = "Read failed for " + path;
    return false;
  }
  return true;
}

bool create_backup_if_needed(const std::string &src, const std::string &dst,
                             std::string &err_out) {
  if (file_exists(dst)) {
    return true;
  }
  ::mkdir("/data/MaxHEN", 0777);
  ::mkdir(kBackupDir, 0777);
  std::vector<uint8_t> data;
  if (!read_file_bytes(src, data, err_out)) {
    return false;
  }
  const std::string tmp = dst + ".tmp";
  std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open() ||
      !ofs.write(reinterpret_cast<const char *>(data.data()),
                 static_cast<std::streamsize>(data.size()))) {
    err_out = "Failed writing backup " + tmp;
    return false;
  }
  ofs.close();
  if (::rename(tmp.c_str(), dst.c_str()) != 0) {
    err_out = "Failed finalizing backup " + dst;
    return false;
  }
  return true;
}

bool write_bytes_verified(const std::string &path,
                          const std::vector<uint8_t> &data,
                          std::string &err_out) {
  FILE *fp = std::fopen(path.c_str(), "r+b");
  if (!fp) {
    err_out = "Cannot open for write: " + path;
    return false;
  }
  if (std::fwrite(data.data(), 1, data.size(), fp) != data.size()) {
    std::fclose(fp);
    err_out = "Write failed for " + path;
    return false;
  }
  std::fflush(fp);
  ::fsync(fileno(fp));
  std::fclose(fp);

  std::vector<uint8_t> verify;
  if (!read_file_bytes(path, verify, err_out) || verify != data) {
    err_out = "Readback verification mismatch for " + path;
    return false;
  }
  return true;
}

uint16_t rd16be(const uint8_t *p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

bool is_title_id_ascii(const uint8_t *p) {
  const bool pfx =
      (std::memcmp(p, "PPSA", 4) == 0 || std::memcmp(p, "CUSA", 4) == 0 ||
       std::memcmp(p, "NPXS", 4) == 0 || std::memcmp(p, "NPWR", 4) == 0);
  if (!pfx) return false;
  for (int i = 4; i < 9; i++) {
    if (p[i] < '0' || p[i] > '9') return false;
  }
  return true;
}

bool patch_equal_len_in_live_pages(std::vector<uint8_t> &db,
                                   const std::string &title_id,
                                   const std::string &old_tok,
                                   const std::string &new_tok) {
  if (old_tok.size() != new_tok.size() || db.size() < 100) {
    return false;
  }
  uint32_t pg_size = rd16be(&db[16]);
  if (pg_size == 1) pg_size = 65536;
  if (pg_size < 512 || (db.size() % pg_size) != 0) {
    return false;
  }
  const size_t num_pages = db.size() / pg_size;
  bool patched_any = false;

  for (size_t pg = 0; pg < num_pages; pg++) {
    const size_t hdr_off = (pg == 0) ? 100 : 0;
    uint8_t *page = db.data() + pg * pg_size;
    if (page[hdr_off] != 0x0D) { // leaf table B-tree page only
      continue;
    }
    const uint16_t cell_count = rd16be(page + hdr_off + 3);
    const size_t ptr_arr_off = hdr_off + 8;
    for (uint16_t c = 0; c < cell_count; c++) {
      if (ptr_arr_off + c * 2 + 2 > pg_size) break;
      const uint16_t cell_off = rd16be(page + ptr_arr_off + c * 2);
      if (cell_off >= pg_size) continue;
      uint64_t payload_sz = 0, rowid = 0;
      const size_t n1 = decode_sqlite_varint(page + cell_off, pg_size - cell_off, payload_sz);
      if (n1 == 0) continue;
      const size_t n2 = decode_sqlite_varint(page + cell_off + n1,
                                             pg_size - cell_off - n1, rowid);
      if (n2 == 0) continue;
      const size_t body_off = cell_off + n1 + n2;
      const size_t avail = std::min<size_t>(static_cast<size_t>(payload_sz),
                                            pg_size - body_off);
      if (avail < title_id.size() + old_tok.size()) continue;
      std::string_view cell_sv(reinterpret_cast<const char *>(page + body_off),
                               avail);
      if (cell_sv.find(title_id) == std::string_view::npos) {
        continue;
      }
      size_t pos = cell_sv.find(old_tok);
      while (pos != std::string_view::npos) {
        std::memcpy(page + body_off + pos, new_tok.data(), new_tok.size());
        patched_any = true;
        pos = cell_sv.find(old_tok, pos + new_tok.size());
      }
    }
  }
  return patched_any;
}

} // namespace

size_t decode_sqlite_varint(const uint8_t *buf, size_t len, uint64_t &out) {
  out = 0;
  if (!buf || len == 0) return 0;
  for (size_t i = 0; i < 8 && i < len; i++) {
    uint8_t b = buf[i];
    out = (out << 7) | (b & 0x7Fu);
    if ((b & 0x80u) == 0) {
      return i + 1;
    }
  }
  if (len >= 9) {
    out = (out << 8) | buf[8];
    return 9;
  }
  return 0;
}

bool scan_db_apps(const std::string &db_path, std::vector<AppTabEntry> &out,
                  std::string &err_out) {
  out.clear();
  std::vector<uint8_t> db;
  if (!read_file_bytes(db_path, db, err_out)) {
    return false;
  }
  if (std::memcmp(db.data(), "SQLite format 3\0", 16) != 0) {
    err_out = "Not a valid SQLite3 database";
    return false;
  }
  uint32_t pg_size = rd16be(&db[16]);
  if (pg_size == 1) pg_size = 65536;
  if (pg_size < 512 || (db.size() % pg_size) != 0) {
    err_out = "Invalid SQLite page size";
    return false;
  }

  const size_t num_pages = db.size() / pg_size;
  for (size_t pg = 0; pg < num_pages; pg++) {
    const size_t hdr_off = (pg == 0) ? 100 : 0;
    const uint8_t *page = db.data() + pg * pg_size;
    if (page[hdr_off] != 0x0D) continue;
    const uint16_t cell_count = rd16be(page + hdr_off + 3);
    const size_t ptr_arr_off = hdr_off + 8;

    for (uint16_t c = 0; c < cell_count; c++) {
      if (ptr_arr_off + c * 2 + 2 > pg_size) break;
      const uint16_t cell_off = rd16be(page + ptr_arr_off + c * 2);
      if (cell_off >= pg_size) continue;
      uint64_t payload_sz = 0, rowid = 0;
      const size_t n1 = decode_sqlite_varint(page + cell_off, pg_size - cell_off, payload_sz);
      if (n1 == 0) continue;
      const size_t n2 = decode_sqlite_varint(page + cell_off + n1,
                                             pg_size - cell_off - n1, rowid);
      if (n2 == 0) continue;
      const size_t body_off = cell_off + n1 + n2;
      const size_t avail = std::min<size_t>(static_cast<size_t>(payload_sz),
                                            pg_size - body_off);
      std::string_view sv(reinterpret_cast<const char *>(page + body_off), avail);
      for (size_t i = 0; i + 9 <= avail; i++) {
        if (is_title_id_ascii(page + body_off + i)) {
          std::string tid(sv.substr(i, 9));
          bool seen = false;
          for (const auto &e : out) {
            if (e.title_id == tid) {
              seen = true;
              break;
            }
          }
          if (!seen) {
            AppTabEntry e;
            e.title_id = tid;
            e.title_name = tid;
            if (sv.find("2236") != std::string_view::npos) {
              e.tab = "media";
            } else if (sv.find("1162") != std::string_view::npos) {
              e.tab = "games";
            } else {
              e.tab = "other";
            }
            e.update_blocked = (sv.find("99.999.999") != std::string_view::npos ||
                                sv.find("http://localhost") != std::string_view::npos);
            out.push_back(std::move(e));
          }
          break;
        }
      }
    }
  }
  return true;
}

bool list_apps(std::vector<AppTabEntry> &out, std::string &err_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (file_exists(kAppInfoDb)) {
    return scan_db_apps(kAppInfoDb, out, err_out);
  }
  if (file_exists(kAppDb)) {
    return scan_db_apps(kAppDb, out, err_out);
  }
  err_out = "System appinfo.db / app.db not found";
  return false;
}

bool move_app_tab(const std::string &title_id, const std::string &target_tab,
                  std::string &err_out) {
  if (!http::is_valid_tid(title_id)) {
    err_out = "Invalid Title ID";
    return false;
  }
  const std::string from_tok = (target_tab == "media") ? "1162" : "2236";
  const std::string to_tok = (target_tab == "media") ? "2236" : "1162";

  std::lock_guard<std::mutex> lk(g_mu);
  const std::string dbs[2] = {kAppInfoDb, kAppDb};
  const std::string baks[2] = {kAppInfoBak, kAppBak};
  bool any_patched = false;

  for (int i = 0; i < 2; i++) {
    if (!file_exists(dbs[i])) continue;
    if (has_active_journal(dbs[i])) {
      err_out = "Active -journal/-wal detected on " + dbs[i] + "; refusing write";
      return false;
    }
    if (!create_backup_if_needed(dbs[i], baks[i], err_out)) {
      return false;
    }
    std::vector<uint8_t> data;
    if (!read_file_bytes(dbs[i], data, err_out)) {
      return false;
    }
    if (patch_equal_len_in_live_pages(data, title_id, from_tok, to_tok)) {
      if (!write_bytes_verified(dbs[i], data, err_out)) {
        return false;
      }
      any_patched = true;
    }
  }
  if (!any_patched) {
    err_out = "No matching live-cell concept entry (1162/2236) found for " + title_id;
    return false;
  }
  LOG_INFO("[tabshifter] Moved %s to %s", title_id.c_str(), target_tab.c_str());
  return true;
}

bool set_update_blocked(const std::string &title_id, bool block,
                        std::string &err_out) {
  if (!http::is_valid_tid(title_id)) {
    err_out = "Invalid Title ID";
    return false;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  if (!file_exists(kAppInfoDb)) {
    err_out = "appinfo.db not found";
    return false;
  }
  if (has_active_journal(kAppInfoDb)) {
    err_out = "Active -journal/-wal detected; refusing write";
    return false;
  }
  if (!create_backup_if_needed(kAppInfoDb, kAppInfoBak, err_out)) {
    return false;
  }
  std::vector<uint8_t> data;
  if (!read_file_bytes(kAppInfoDb, data, err_out)) {
    return false;
  }
  const std::string from_url = block ? "https://gs-sec.ww." : "http://localhost  ";
  const std::string to_url = block ? "http://localhost  " : "https://gs-sec.ww.";
  if (!patch_equal_len_in_live_pages(data, title_id, from_url, to_url)) {
    err_out = "No patchable update URL cell found for " + title_id;
    return false;
  }
  return write_bytes_verified(kAppInfoDb, data, err_out);
}

bool restore_db_backup(std::string &err_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  bool restored = false;
  const std::string dbs[2] = {kAppInfoDb, kAppDb};
  const std::string baks[2] = {kAppInfoBak, kAppBak};
  for (int i = 0; i < 2; i++) {
    if (!file_exists(baks[i]) || !file_exists(dbs[i])) continue;
    if (has_active_journal(dbs[i])) {
      err_out = "Active -journal/-wal detected; cannot restore";
      return false;
    }
    std::vector<uint8_t> data;
    if (!read_file_bytes(baks[i], data, err_out)) return false;
    if (!write_bytes_verified(dbs[i], data, err_out)) return false;
    restored = true;
  }
  if (!restored) {
    err_out = "No database backup found";
    return false;
  }
  return true;
}

} // namespace max::daemon::tabshifter
