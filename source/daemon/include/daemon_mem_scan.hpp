#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace max::daemon::mem_scan {

enum class ValueType {
  U8 = 0,
  U16 = 1,
  U32 = 2,
  U64 = 3,
  F32 = 4,
  F64 = 5,
};

enum class NextCmp {
  Exact = 0,
  Changed = 1,
  Unchanged = 2,
  Increased = 3,
  Decreased = 4,
};

struct ScanHit {
  uint64_t addr = 0;
  uint64_t offset = 0; // relative to eboot image_base
  std::string value;
};

struct FreezeEntry {
  pid_t pid = -1;
  uint64_t addr = 0;
  ValueType type = ValueType::U32;
  uint8_t raw[8]{};
  size_t size = 4;
  std::string value_str;
};

bool parse_value_type(const std::string &s, ValueType &out);
const char *value_type_name(ValueType t);
bool parse_next_cmp(const std::string &s, NextCmp &out);

bool initial_scan(pid_t pid, ValueType type, const std::string &val_str,
                  std::vector<ScanHit> &out_hits, size_t &out_total,
                  uint64_t &out_base, std::string &err);
bool next_scan(pid_t pid, NextCmp cmp, const std::string &val_str,
               std::vector<ScanHit> &out_hits, size_t &out_total,
               uint64_t &out_base, std::string &err);
bool write_value(pid_t pid, uint64_t addr, ValueType type,
                 const std::string &val_str, std::string &err);

void set_freeze(pid_t pid, uint64_t addr, ValueType type,
                const std::string &val_str, bool enable);
std::vector<FreezeEntry> list_freezes();
void clear_freezes();

bool export_cheat_json(const std::string &title_id, const std::string &version,
                       const std::string &cheat_name, uint64_t addr,
                       ValueType type, const std::string &val_str,
                       std::string &out_path, std::string &err);

bool aob_scan(pid_t pid, const std::string &pattern_str, bool exec_only,
              std::vector<ScanHit> &out_hits, size_t &out_total,
              uint64_t &out_base, std::string &err);

bool adopt_cheat_json(pid_t pid, const std::string &title_id,
                      const std::string &cheat_path, std::string &out_path,
                      size_t &out_relocated, size_t &out_total_mods,
                      std::string &err);

} // namespace max::daemon::mem_scan
