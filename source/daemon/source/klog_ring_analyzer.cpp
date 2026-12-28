/* Copyright (C) 2026 MaxHEN
 *
 * Pure KlogRingAnalyzer module implementation.
 */
#include "klog_ring_analyzer.hpp"

#include <cstring>

namespace max::daemon {

KlogRingAnalyzer::KlogRingAnalyzer(size_t ring_cap)
    : ring_cap_(ring_cap > 0 ? ring_cap : kDefaultRingCap) {}

bool KlogRingAnalyzer::is_real_sigsegv(std::string_view s) {
  size_t pos = 0;
  while ((pos = s.find("SIGSEGV", pos)) != std::string_view::npos) {
    const size_t line_end = s.find('\n', pos);
    const std::string_view line =
        s.substr(pos, (line_end == std::string_view::npos ? s.size() : line_end) - pos);
    if (line.find("normal") == std::string_view::npos)
      return true;
    pos += 7;
  }
  return false;
}

std::string KlogRingAnalyzer::detect_crash_reason(std::string_view s) {
  if (s.empty())
    return {};
  if (s.find("kernel panic") != std::string_view::npos)
    return "kernel panic";
  if (s.find("page fault") != std::string_view::npos)
    return "page fault";
  if (s.find("Fatal trap") != std::string_view::npos)
    return "Fatal trap";
  if (s.find("Fatal error") != std::string_view::npos)
    return "Fatal error";
  if (s.find("GPU hang") != std::string_view::npos ||
      s.find("ring timeout") != std::string_view::npos)
    return "GPU hang";
  if (s.find("thermal shutdown") != std::string_view::npos)
    return "thermal shutdown";
  if (s.find("Out of memory") != std::string_view::npos ||
      s.find("kmem_malloc") != std::string_view::npos)
    return "OOM / kernel memory exhaustion";
  if (s.find("CAM status: CCB request") != std::string_view::npos)
    return "USB CAM I/O error";
  if (is_real_sigsegv(s))
    return "SIGSEGV";
  return {};
}

std::string KlogRingAnalyzer::extract_tid_from_chunk(std::string_view s) {
  for (const char *pfx : {"PPSA", "CUSA"}) {
    size_t pos = 0;
    while ((pos = s.find(pfx, pos)) != std::string_view::npos) {
      if (pos + 9 <= s.size()) {
        bool ok = true;
        for (size_t i = 4; i < 9; ++i) {
          const unsigned char c = static_cast<unsigned char>(s[pos + i]);
          if (c < '0' || c > '9') {
            ok = false;
            break;
          }
        }
        if (ok)
          return std::string(s.substr(pos, 9));
      }
      pos += 4;
    }
  }
  return {};
}

int KlogRingAnalyzer::count_unmount_markers(std::string_view s) {
  int hits = 0;
  for (const char *pat :
       {"ppr_pfs_unmount()", "skip unmount.", "sceSblPfsClearKey(",
        "processUnmount: LNC_ISOK::0x80020010"}) {
    const size_t plen = std::strlen(pat);
    size_t pos = 0;
    while ((pos = s.find(pat, pos)) != std::string_view::npos) {
      ++hits;
      pos += plen;
    }
  }
  return hits;
}

void KlogRingAnalyzer::append_bytes(std::string_view chunk) {
  if (chunk.empty())
    return;
  if (chunk.size() >= ring_cap_) {
    const char *start = chunk.data() + (chunk.size() - ring_cap_);
    ring_.assign(start, chunk.data() + chunk.size());
  } else {
    if (ring_.size() + chunk.size() > ring_cap_) {
      const size_t drop = (ring_.size() + chunk.size()) - ring_cap_;
      ring_.erase(ring_.begin(), ring_.begin() + static_cast<ptrdiff_t>(drop));
    }
    ring_.insert(ring_.end(), chunk.data(), chunk.data() + chunk.size());
  }
  total_seq_ += chunk.size();
}

KlogAction KlogRingAnalyzer::ingest(std::string_view chunk, std::time_t now) {
  KlogAction act{};
  if (chunk.empty())
    return act;

  append_bytes(chunk);

  // Scan overlap (carry_ + chunk) so markers split across read() boundaries
  // are never missed.
  const size_t carry_len = carry_.size();
  std::string scan_buf;
  std::string_view scan_view = chunk;
  if (carry_len > 0) {
    scan_buf.reserve(carry_len + chunk.size());
    scan_buf.append(carry_);
    scan_buf.append(chunk.data(), chunk.size());
    scan_view = scan_buf;
  }

  // Update carry_ with up to 64 trailing bytes of the combined buffer.
  constexpr size_t kCarryMax = 64;
  if (scan_view.size() <= kCarryMax) {
    carry_.assign(scan_view.data(), scan_view.size());
  } else {
    carry_.assign(scan_view.data() + (scan_view.size() - kCarryMax), kCarryMax);
  }

  std::string crash_reason = detect_crash_reason(scan_view);
  if (crash_reason == "kernel panic" || crash_reason == "thermal shutdown" ||
      scan_view.find("KDB: enter") != std::string_view::npos) {
    last_panic_ts_ = now;
    act.severe_freeze = true;
  } else if (crash_reason == "Fatal trap") {
    last_app_crash_ts_ = now;
    act.severe_freeze = true; // preserves unit-test Severe flag for Fatal trap
  } else if (crash_reason == "GPU hang") {
    last_gpu_hang_ts_ = now;
    act.severe_freeze = true;
  } else if (crash_reason == "USB CAM I/O error") {
    last_usb_cam_ts_ = now;
  } else if (crash_reason == "SIGSEGV" || crash_reason == "Fatal error" ||
             crash_reason == "page fault" ||
             crash_reason == "OOM / kernel memory exhaustion") {
    last_app_crash_ts_ = now;
  }
  if (scan_view.find("ShellCoreMain::Update() for") != std::string_view::npos ||
      scan_view.find("Main thread has frozen") != std::string_view::npos) {
    last_shellcore_freeze_ts_ = now;
  }

  // Count unmount markers that end within the new chunk (avoid double-counting
  // markers that already ended inside carry_).
  int um_hits = 0;
  for (const char *pat :
       {"ppr_pfs_unmount()", "skip unmount.", "sceSblPfsClearKey(",
        "processUnmount: LNC_ISOK::0x80020010"}) {
    const size_t plen = std::strlen(pat);
    size_t pos = 0;
    while ((pos = scan_view.find(pat, pos)) != std::string_view::npos) {
      if (pos + plen > carry_len)
        ++um_hits;
      pos += plen;
    }
  }
  if (um_hits > 0) {
    if (unmount_win_ts_ == 0 || now < unmount_win_ts_ ||
        (now - unmount_win_ts_ > 5)) {
      unmount_win_ts_ = now;
      unmount_win_hits_ = um_hits;
      unmount_deadlock_ = false;
    } else {
      unmount_win_hits_ += um_hits;
    }
    if (unmount_win_hits_ >= 12) {
      unmount_deadlock_ = true;
      const std::string tid = extract_tid_from_chunk(scan_view);
      if (!tid.empty())
        unmount_tid_ = tid;
      if (crash_reason.empty()) {
        crash_reason = unmount_tid_.empty()
                           ? "PFS unmount deadlock"
                           : ("PFS unmount deadlock (" + unmount_tid_ + ")");
      }
      if (unmount_win_hits_ >= 30)
        act.severe_freeze = true;
    }
  }

  if (!crash_reason.empty()) {
    last_crash_reason_ = crash_reason;
    act.crash_reason = crash_reason;
    if (last_crash_ts_ == 0 || now < last_crash_ts_ ||
        (now - last_crash_ts_ >= 30)) {
      last_crash_ts_ = now;
      act.write_snapshot = true;
    }
    if (last_backup_ts_ == 0 || now < last_backup_ts_ ||
        (now - last_backup_ts_ >= 60)) {
      last_backup_ts_ = now;
      act.trigger_emergency_backup = true;
    }
  }
  return act;
}

std::string KlogRingAnalyzer::tail(uint64_t since_seq, size_t max_bytes,
                                   uint64_t &out_seq) const {
  out_seq = total_seq_;
  if (ring_.empty())
    return {};
  const uint64_t ring_start_seq = total_seq_ - ring_.size();
  size_t start_idx = 0;
  if (since_seq >= total_seq_)
    return {};
  if (since_seq > ring_start_seq)
    start_idx = static_cast<size_t>(since_seq - ring_start_seq);
  size_t avail = ring_.size() - start_idx;
  if (max_bytes > 0 && avail > max_bytes) {
    start_idx = ring_.size() - max_bytes;
    avail = max_bytes;
  }
  return std::string(ring_.data() + start_idx, avail);
}

std::vector<char> KlogRingAnalyzer::recent_snapshot(size_t max_bytes) const {
  if (ring_.empty())
    return {};
  const size_t start = ring_.size() > max_bytes ? ring_.size() - max_bytes : 0;
  return std::vector<char>(ring_.begin() + static_cast<ptrdiff_t>(start),
                           ring_.end());
}

void KlogRingAnalyzer::clear() {
  ring_.clear();
  carry_.clear();
}

crash_engine::KlogFaultSnapshot
KlogRingAnalyzer::fault_snapshot(std::time_t now) const {
  crash_engine::KlogFaultSnapshot snap{};
  const auto fresh = [now](std::time_t ts, std::time_t win) {
    return ts != 0 && now >= ts && (now - ts) <= win;
  };
  snap.kernel_panic = fresh(last_panic_ts_, 15);
  snap.gpu_hang = fresh(last_gpu_hang_ts_, 15);
  snap.shellcore_frozen = fresh(last_shellcore_freeze_ts_, 3);
  snap.app_crash = fresh(last_app_crash_ts_, 15);
  snap.usb_cam_error = fresh(last_usb_cam_ts_, 15);
  snap.unmount_deadlock = unmount_deadlock_ && fresh(unmount_win_ts_, 10);
  snap.unmount_hits = fresh(unmount_win_ts_, 10) ? unmount_win_hits_ : 0;
  return snap;
}

} // namespace max::daemon
