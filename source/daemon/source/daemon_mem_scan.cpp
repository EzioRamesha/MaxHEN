#include "daemon_mem_scan.hpp"

#include "mem_scanner.hpp"

#include <max/proc_dmap.h>
#include <max/proc_query.h>
#include <max/rtld_inspector.hpp>

#include <atomic>
#include <cerrno>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

namespace max::daemon::mem_scan {
namespace {

class Ps5ProcMemoryAdapter final : public ProcessMemory {
public:
  bool enumerate_sections(pid_t pid, ProcessEbootInfo &out) const override {
    const auto eboot = max::rtld::find_eboot_module(pid);
    if (!eboot || eboot->image_base == 0)
      return false;
    out.image_base = eboot->image_base;
    out.sections.clear();
    out.sections.reserve(eboot->sections.size());
    for (const auto &sec : eboot->sections) {
      // FW 14.00-14.42 NPT execute-only pages fault/reboot if read via copyout.
      if (sec.kind == max::rtld::SectionKind::XoText) {
        continue;
      }
      out.sections.push_back(
          {sec.start, sec.length, sec.is_text(), sec.is_data()});
    }
    return true;
  }

  bool read(pid_t pid, uint64_t addr, void *dst, size_t len) const override {
    return max_proc_copyout(pid, addr, dst, len) == 0;
  }

  bool write(pid_t pid, uint64_t addr, const void *src,
             size_t len) const override {
    if (!max_proc_is_alive(pid))
      return false;
    const uint64_t gen_before = max_proc_generation(pid);
    if (gen_before == 0)
      return false;
    if (max_proc_copyin(pid, addr, src, len) != 0)
      return false;
    return max_proc_generation(pid) == gen_before;
  }

  bool is_process_alive(pid_t pid) const override {
    return !(::kill(pid, 0) != 0 && errno == ESRCH);
  }
};

Ps5ProcMemoryAdapter &adapter() {
  static Ps5ProcMemoryAdapter inst;
  return inst;
}

MemScanner &scanner() {
  static MemScanner inst(adapter());
  return inst;
}

std::mutex g_freeze_thread_mu;
std::atomic<bool> g_freeze_running{false};
pthread_t g_freeze_thread{};

void *freeze_worker(void *) {
  while (g_freeze_running.load(std::memory_order_acquire)) {
    if (!scanner().tick_freezes()) {
      g_freeze_running.store(false, std::memory_order_release);
      break;
    }
    ::usleep(200 * 1000);
  }
  return nullptr;
}

void ensure_freeze_thread() {
  std::lock_guard<std::mutex> lock(g_freeze_thread_mu);
  if (g_freeze_running.exchange(true, std::memory_order_acq_rel))
    return;
  if (pthread_create(&g_freeze_thread, nullptr, freeze_worker, nullptr) == 0) {
    (void)pthread_detach(g_freeze_thread);
  } else {
    g_freeze_running.store(false, std::memory_order_release);
  }
}

void unpack_result(ScanResult &sr, std::vector<ScanHit> &out_hits,
                   size_t &out_total, uint64_t &out_base, std::string &err) {
  out_hits = std::move(sr.hits);
  out_total = sr.total;
  out_base = sr.base;
  err = std::move(sr.err);
}

} // namespace

bool initial_scan(pid_t pid, ValueType type, const std::string &val_str,
                  std::vector<ScanHit> &out_hits, size_t &out_total,
                  uint64_t &out_base, std::string &err) {
  ScanResult sr;
  const bool ok = scanner().initial_scan(pid, type, val_str, sr);
  unpack_result(sr, out_hits, out_total, out_base, err);
  return ok;
}

bool next_scan(pid_t pid, NextCmp cmp, const std::string &val_str,
               std::vector<ScanHit> &out_hits, size_t &out_total,
               uint64_t &out_base, std::string &err) {
  ScanResult sr;
  const bool ok = scanner().next_scan(pid, cmp, val_str, sr);
  unpack_result(sr, out_hits, out_total, out_base, err);
  return ok;
}

bool write_value(pid_t pid, uint64_t addr, ValueType type,
                 const std::string &val_str, std::string &err) {
  return scanner().write_value(pid, addr, type, val_str, err);
}

void set_freeze(pid_t pid, uint64_t addr, ValueType type,
                const std::string &val_str, bool enable) {
  if (scanner().set_freeze(pid, addr, type, val_str, enable))
    ensure_freeze_thread();
}

std::vector<FreezeEntry> list_freezes() { return scanner().list_freezes(); }

void clear_freezes() { scanner().clear_freezes(); }

bool export_cheat_json(const std::string &title_id, const std::string &version,
                       const std::string &cheat_name, uint64_t addr,
                       ValueType type, const std::string &val_str,
                       std::string &out_path, std::string &err) {
  return scanner().export_cheat_json(title_id, version, cheat_name, addr, type,
                                     val_str, out_path, err);
}

bool aob_scan(pid_t pid, const std::string &pattern_str, bool exec_only,
              std::vector<ScanHit> &out_hits, size_t &out_total,
              uint64_t &out_base, std::string &err) {
  ScanResult sr;
  const bool ok = scanner().aob_scan(pid, pattern_str, exec_only, sr);
  unpack_result(sr, out_hits, out_total, out_base, err);
  return ok;
}

bool adopt_cheat_json(pid_t pid, const std::string &title_id,
                      const std::string &cheat_path, std::string &out_path,
                      size_t &out_relocated, size_t &out_total_mods,
                      std::string &err) {
  return scanner().adopt_cheat_json(pid, title_id, cheat_path, out_path,
                                    out_relocated, out_total_mods, err);
}

} // namespace max::daemon::mem_scan
