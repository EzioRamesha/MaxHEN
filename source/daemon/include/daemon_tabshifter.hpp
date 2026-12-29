#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::tabshifter {

struct AppTabEntry {
  std::string title_id;
  std::string title_name;
  std::string tab; // "games" (1162) or "media" (2236) or "other"
  bool update_blocked = false;
};

/** Decodes a SQLite3 Huffman-like 64-bit varint. Returns bytes consumed (0 on error). */
size_t decode_sqlite_varint(const uint8_t *buf, size_t len, uint64_t &out);

/** Scans raw SQLite3 database bytes (zero-lock) for installed app entries. */
bool scan_db_apps(const std::string &db_path, std::vector<AppTabEntry> &out,
                  std::string &err_out);

bool list_apps(std::vector<AppTabEntry> &out, std::string &err_out);
bool move_app_tab(const std::string &title_id, const std::string &target_tab,
                  std::string &err_out);
bool set_update_blocked(const std::string &title_id, bool block,
                        std::string &err_out);
bool restore_db_backup(std::string &err_out);

} // namespace max::daemon::tabshifter
