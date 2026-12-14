#pragma once

#include "daemon_mem_scan.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

namespace max::daemon::mem_scan {

struct ProcessSection {
  uint64_t start = 0;
  size_t length = 0;
  bool is_text = false;
  bool is_data = false;
};

struct ProcessEbootInfo {
  uint64_t image_base = 0;
  std::vector<ProcessSection> sections;
};

class ProcessMemory {
public:
  virtual ~ProcessMemory() = default;
  virtual bool find_eboot(pid_t pid, ProcessEbootInfo &out) const = 0;
  virtual bool read(pid_t pid, uint64_t addr, void *dst, size_t len) const = 0;
  virtual bool write(pid_t pid, uint64_t addr, const void *src,
                     size_t len) const = 0;
  virtual bool is_process_alive(pid_t pid) const = 0;
};

class MemScanner {
public:
  explicit MemScanner(ProcessMemory &mem,
                      std::string cheats_dir = "/data/MaxHEN/cheats");

  bool initial_scan(pid_t pid, ValueType type, const std::string &val_str,
                    std::vector<ScanHit> &out_hits, size_t &out_total,
                    uint64_t &out_base, std::string &err);

  bool next_scan(pid_t pid, NextCmp cmp, const std::string &val_str,
                 std::vector<ScanHit> &out_hits, size_t &out_total,
                 uint64_t &out_base, std::string &err);

  bool write_value(pid_t pid, uint64_t addr, ValueType type,
                   const std::string &val_str, std::string &err);

  bool set_freeze(pid_t pid, uint64_t addr, ValueType type,
                  const std::string &val_str, bool enable);
  std::vector<FreezeEntry> list_freezes() const;
  void clear_freezes();
  // Applies all active freezes once, pruning entries whose process exited.
  // Returns true if any freezes remain active.
  bool tick_freezes();

  bool export_cheat_json(const std::string &title_id,
                         const std::string &version,
                         const std::string &cheat_name, uint64_t addr,
                         ValueType type, const std::string &val_str,
                         std::string &out_path, std::string &err) const;

  bool aob_scan(pid_t pid, const std::string &pattern_str, bool exec_only,
                std::vector<ScanHit> &out_hits, size_t &out_total,
                uint64_t &out_base, std::string &err) const;

  bool adopt_cheat_json(pid_t pid, const std::string &title_id,
                        const std::string &cheat_path, std::string &out_path,
                        size_t &out_relocated, size_t &out_total_mods,
                        std::string &err) const;

private:
  struct Candidate {
    uint64_t addr = 0;
    uint64_t prev_bits = 0;
  };

  ProcessMemory &mem_;
  std::string cheats_dir_;

  mutable std::mutex scan_mu_;
  pid_t scan_pid_ = -1;
  uint64_t scan_base_ = 0;
  ValueType scan_type_ = ValueType::U32;
  std::vector<Candidate> candidates_;

  mutable std::mutex freeze_mu_;
  std::vector<FreezeEntry> freezes_;
};

} // namespace max::daemon::mem_scan
