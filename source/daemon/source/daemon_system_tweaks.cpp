/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PS5 system stability & compatibility tweaks.
 */
#include "daemon_system_tweaks.hpp"

#include <max/log.h>
#include <max/proc_query.h>
#include <max/rtld_inspector.hpp>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
#include <ps5/kernel.h>
#include <sys/sysctl.h>
#endif

namespace max::daemon::tweaks {
namespace {

std::mutex g_mu;
std::atomic<bool> g_kstuff_ps5_paused{false};
std::atomic<bool> g_kstuff_ps4_paused{false};
std::atomic<bool> g_kstuff_auto_pause{false};
std::atomic<int> g_kstuff_auto_paused_opt{0};
std::atomic<uint64_t> g_kstuff_launch_gen{0};
std::atomic<bool> g_fw_spoofed{false};
std::atomic<bool> g_hush_active{false};

#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
bool resolve_sysentvec(intptr_t &out_ps5, intptr_t &out_ps4) noexcept {
  out_ps5 = 0;
  out_ps4 = 0;
  switch (kernel_get_fw_version() & 0xffff0000u) {
  case 0x3000000u:
  case 0x3100000u:
  case 0x3200000u:
  case 0x3210000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xca0cd8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xca0e50;
    return true;
  case 0x4000000u:
  case 0x4020000u:
  case 0x4030000u:
  case 0x4500000u:
  case 0x4510000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xd11bb8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xd11d30;
    return true;
  case 0x5000000u:
  case 0x5020000u:
  case 0x5100000u:
  case 0x5500000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe00be8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe00d60;
    return true;
  case 0x6000000u:
  case 0x6020000u:
  case 0x6500000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe210a8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe21220;
    return true;
  case 0x7000000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe21a98;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe21c10;
    return true;
  case 0x7010000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe21ab8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe21c30;
    return true;
  case 0x7200000u:
  case 0x7400000u:
  case 0x7600000u:
  case 0x7610000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe21b78;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe21cf0;
    return true;
  case 0x8000000u:
  case 0x8200000u:
  case 0x8400000u:
  case 0x8600000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xe21ca8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xe21e20;
    return true;
  case 0x9000000u:
  case 0x9050000u:
  case 0x9200000u:
  case 0x9400000u:
  case 0x9600000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdba648;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdba7c0;
    return true;
  case 0x10000000u:
  case 0x10010000u:
  case 0x10200000u:
  case 0x10400000u:
  case 0x10600000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdba6d8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdba850;
    return true;
  case 0x11000000u:
  case 0x11200000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdcbc78;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdcbdf0;
    return true;
  case 0x11400000u:
  case 0x11600000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdcbc98;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdcbe10;
    return true;
  case 0x12000000u:
  case 0x12020000u:
  case 0x12100000u:
  case 0x12200000u:
  case 0x12400000u:
  case 0x12600000u:
  case 0x12700000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdcc978;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdccaf0;
    return true;
  case 0x13000000u:
  case 0x13200000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xddd8b8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xddda30;
    return true;
  case 0x13400000u:
  case 0x13420000u:
  case 0x13600000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xddd8f8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xddda70;
    return true;
  case 0x14000000u:
  case 0x14100000u:
  case 0x14200000u:
  case 0x14220000u:
  case 0x14230000u:
    out_ps5 = KERNEL_ADDRESS_DATA_BASE + 0xdeddb8;
    out_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdedf48;
    return true;
  default:
    return false;
  }
}

uintptr_t kscan(uintptr_t base, size_t limit, const void *needle, size_t nlen) {
  if (!needle || nlen == 0 || nlen > 2048)
    return 0;
  uint8_t buf[2048]{};
  size_t scanned = 0;
  while (limit == 0 || scanned < limit) {
    size_t chunk = sizeof(buf);
    if (limit && scanned + chunk > limit)
      chunk = limit - scanned;
    if (kernel_copyout(base + scanned, buf, chunk) != 0)
      return 0;
    for (size_t j = 0; j + nlen <= chunk; ++j) {
      if (std::memcmp(buf + j, needle, nlen) == 0)
        return base + scanned + j;
    }
    scanned += chunk;
  }
  return 0;
}

struct HushPatchState {
  int pid = -1;
  intptr_t real_fn = 0;
  intptr_t gadget = 0;
  std::vector<intptr_t> slots;
};
HushPatchState g_hush;
#endif

} // namespace

bool toggle_kstuff(int option, std::string &msg_out) noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
#if defined(MAX_HOST_TEST) || defined(__ORBIS__) || defined(PS4)
  (void)option;
  msg_out = "Kstuff toggle is PS5-only";
  return false;
#else
  intptr_t sv5 = 0, sv4 = 0;
  if (!resolve_sysentvec(sv5, sv4)) {
    msg_out = "Unsupported firmware for kstuff toggle";
    return false;
  }
  auto flip = [](intptr_t addr, int desired_paused, bool &en_out) -> bool {
    const uint16_t cur = static_cast<uint16_t>(kernel_getshort(addr + 14));
    if (cur != 0xffffu && cur != 0xdeb7u)
      return false;
    uint16_t next = cur;
    if (desired_paused < 0) {
      next = (cur == 0xffffu) ? 0xdeb7u : 0xffffu;
    } else {
      next = desired_paused ? 0xffffu : 0xdeb7u;
    }
    if (next != cur)
      kernel_setshort(addr + 14, next);
    en_out = (next == 0xdeb7u);
    return true;
  };
  bool en5 = false, en4 = false;
  if (option == 1) {
    if (!flip(sv5, -1, en5)) {
      msg_out = "Unexpected sysentvec sentinel (kstuff not active?)";
      return false;
    }
    g_kstuff_ps5_paused.store(!en5, std::memory_order_release);
    msg_out = en5 ? "kstuff PS5 enabled" : "kstuff PS5 paused";
  } else if (option == 2) {
    if (!flip(sv4, -1, en4)) {
      msg_out = "Unexpected sysentvec sentinel (kstuff not active?)";
      return false;
    }
    g_kstuff_ps4_paused.store(!en4, std::memory_order_release);
    msg_out = en4 ? "kstuff PS4 enabled" : "kstuff PS4 paused";
  } else {
    if (!flip(sv5, -1, en5) || !flip(sv4, -1, en4)) {
      msg_out = "Unexpected sysentvec sentinel (kstuff not active?)";
      return false;
    }
    g_kstuff_ps5_paused.store(!en5, std::memory_order_release);
    g_kstuff_ps4_paused.store(!en4, std::memory_order_release);
    msg_out = (en5 && en4) ? "kstuff PS5+PS4 enabled" : "kstuff PS5+PS4 paused";
  }
  LOG_INFO("[tweaks] %s", msg_out.c_str());
  return true;
#endif
}

bool set_kstuff_paused(bool paused, int option, std::string &msg_out) noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
#if defined(MAX_HOST_TEST) || defined(__ORBIS__) || defined(PS4)
  (void)paused;
  (void)option;
  msg_out = "Kstuff toggle is PS5-only";
  return false;
#else
  intptr_t sv5 = 0, sv4 = 0;
  if (!resolve_sysentvec(sv5, sv4)) {
    msg_out = "Unsupported firmware for kstuff toggle";
    return false;
  }
  auto set_one = [paused](intptr_t addr) -> bool {
    const uint16_t cur = static_cast<uint16_t>(kernel_getshort(addr + 14));
    if (cur != 0xffffu && cur != 0xdeb7u)
      return false;
    const uint16_t next = paused ? 0xffffu : 0xdeb7u;
    if (next != cur)
      kernel_setshort(addr + 14, next);
    return true;
  };
  if ((option == 1 || option == 3) && !set_one(sv5)) {
    msg_out = "Unexpected PS5 sysentvec sentinel";
    return false;
  }
  if ((option == 2 || option == 3) && !set_one(sv4)) {
    msg_out = "Unexpected PS4 sysentvec sentinel";
    return false;
  }
  if (option == 1 || option == 3)
    g_kstuff_ps5_paused.store(paused, std::memory_order_release);
  if (option == 2 || option == 3)
    g_kstuff_ps4_paused.store(paused, std::memory_order_release);
  msg_out = paused ? "kstuff paused" : "kstuff enabled";
  LOG_INFO("[tweaks] %s (opt=%d)", msg_out.c_str(), option);
  return true;
#endif
}

bool apply_fw_spoof_9999(std::string &msg_out) noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
#if defined(MAX_HOST_TEST) || defined(__ORBIS__) || defined(PS4)
  msg_out = "FW spoof is PS5-only";
  return false;
#else
  constexpr uint32_t kFwMax = 0x99999999u;
  int patched = 0;
  static constexpr char kPs4SdkKey[] = "\0ps4_sdk_version\0";
  const uintptr_t saddr =
      kscan(KERNEL_ADDRESS_DATA_BASE, 0x2000000u, kPs4SdkKey, sizeof(kPs4SdkKey) - 1);
  if (saddr) {
    const uintptr_t ptr = saddr + 1;
    const uintptr_t ref = kscan(KERNEL_ADDRESS_DATA_BASE, 0x2000000u, &ptr, sizeof(ptr));
    if (ref) {
      kernel_setint(ref - 8, kFwMax);
      ++patched;
    }
  }
  uint32_t upd_ver = 0;
  size_t ulen = sizeof(upd_ver);
  if (sysctlbyname("machdep.upd_version", &upd_ver, &ulen, nullptr, 0) == 0 &&
      upd_ver != 0) {
    const uintptr_t base =
        KERNEL_ADDRESS_SECURITY_FLAGS > 4096 ? KERNEL_ADDRESS_SECURITY_FLAGS - 4096 : 0;
    const uintptr_t uref = kscan(base, 8192, &upd_ver, sizeof(upd_ver));
    if (uref) {
      kernel_setint(uref, kFwMax);
      ++patched;
    }
  }
  if (patched == 0) {
    msg_out = "Could not locate kernel version fields";
    return false;
  }
  g_fw_spoofed.store(true, std::memory_order_release);
  msg_out = "Firmware spoofed to 99.99 (" + std::to_string(patched) + " fields)";
  LOG_INFO("[tweaks] %s", msg_out.c_str());
  return true;
#endif
}

bool set_hush_recording(bool disable_recording, std::string &msg_out) noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
#if defined(MAX_HOST_TEST) || defined(__ORBIS__) || defined(PS4)
  (void)disable_recording;
  msg_out = "Hush recording toggle is PS5-only";
  return false;
#else
  const int pid = static_cast<int>(max_find_pid("SceAvCapture"));
  if (pid <= 0) {
    msg_out = "SceAvCapture process not found";
    return false;
  }
  if (!disable_recording) {
    if (g_hush.pid == pid && g_hush.real_fn != 0 && !g_hush.slots.empty()) {
      for (intptr_t slot : g_hush.slots) {
        (void)kernel_proc_copyin(pid, &g_hush.real_fn, slot, sizeof(g_hush.real_fn));
      }
      g_hush.slots.clear();
    }
    g_hush_active.store(false, std::memory_order_release);
    msg_out = "Background gameplay recording restored";
    return true;
  }

  uint32_t venc_h = 0;
  if (kernel_dynlib_handle(pid, "libSceVenc.sprx", &venc_h) != 0 || venc_h == 0) {
    msg_out = "libSceVenc.sprx not loaded in SceAvCapture";
    return false;
  }
  const intptr_t real_fn = kernel_dynlib_dlsym(pid, venc_h, "sceVencStartEncode");
  if (real_fn <= 0) {
    msg_out = "sceVencStartEncode symbol not found";
    return false;
  }
  const auto eboot = max::rtld::find_eboot_module(pid);
  const auto *text_sec = eboot ? eboot->find_text_section() : nullptr;
  const auto *data_sec = eboot ? eboot->find_data_section() : nullptr;
  if (!text_sec || text_sec->start == 0 || text_sec->length == 0 ||
      !data_sec || data_sec->start == 0 || data_sec->length == 0) {
    msg_out = "Failed to locate SceAvCapture eboot.bin sections";
    return false;
  }
  const intptr_t eboot_base = static_cast<intptr_t>(text_sec->start);
  const size_t eboot_sz = text_sec->length;
  intptr_t gadget = 0;
  uint8_t page[4096]{};
  for (size_t off = 0; off < eboot_sz && gadget == 0; off += sizeof(page)) {
    const size_t n = std::min(sizeof(page), eboot_sz - off);
    if (kernel_proc_copyout(pid, eboot_base + static_cast<intptr_t>(off), page, n) != 0)
      continue;
    for (size_t i = 0; i + 3 <= n; ++i) {
      if (page[i] == 0x31 && page[i + 1] == 0xc0 && page[i + 2] == 0xc3) {
        gadget = eboot_base + static_cast<intptr_t>(off + i);
        break;
      }
    }
  }
  if (gadget == 0) {
    msg_out = "No xor eax,eax;ret gadget found in SceAvCapture";
    return false;
  }
  const intptr_t data_base = static_cast<intptr_t>(data_sec->start);
  const size_t data_sz = data_sec->length;
  std::vector<intptr_t> slots;
  for (size_t off = 0; off < data_sz; off += sizeof(page)) {
    const size_t n = std::min(sizeof(page), data_sz - off);
    if (kernel_proc_copyout(pid, data_base + static_cast<intptr_t>(off), page, n) != 0)
      continue;
    for (size_t i = 0; i + 8 <= n; i += 8) {
      intptr_t val = 0;
      std::memcpy(&val, page + i, 8);
      if (val == real_fn)
        slots.push_back(data_base + static_cast<intptr_t>(off + i));
    }
  }
  if (slots.empty()) {
    msg_out = "sceVencStartEncode import slot not found (already patched?)";
    return false;
  }
  for (intptr_t slot : slots) {
    (void)kernel_proc_copyin(pid, &gadget, slot, sizeof(gadget));
    intptr_t verify = 0;
    if (kernel_proc_copyout(pid, slot, &verify, sizeof(verify)) == 0 &&
        verify != gadget) {
      LOG_WARN("[tweaks] hush readback mismatch at 0x%lx", static_cast<unsigned long>(slot));
    }
  }
  g_hush.pid = pid;
  g_hush.real_fn = real_fn;
  g_hush.gadget = gadget;
  g_hush.slots = std::move(slots);
  g_hush_active.store(true, std::memory_order_release);
  msg_out = "Hush enabled (" + std::to_string(g_hush.slots.size()) + " slot(s) silenced)";
  LOG_INFO("[tweaks] %s", msg_out.c_str());
  return true;
#endif
}

TweaksStatus status() noexcept {
  TweaksStatus st{};
  st.kstuff_ps5_paused = g_kstuff_ps5_paused.load(std::memory_order_acquire);
  st.kstuff_ps4_paused = g_kstuff_ps4_paused.load(std::memory_order_acquire);
  st.kstuff_auto_pause = g_kstuff_auto_pause.load(std::memory_order_acquire);
  st.fw_spoofed = g_fw_spoofed.load(std::memory_order_acquire);
  st.hush_active = g_hush_active.load(std::memory_order_acquire);
  return st;
}

void set_kstuff_auto_pause(bool enabled) noexcept {
  g_kstuff_auto_pause.store(enabled, std::memory_order_release);
  LOG_INFO("[tweaks] kstuff auto-pause on game launch: %s", enabled ? "ON" : "OFF");
}

void on_game_started_kstuff(const std::string &title_id) noexcept {
  const uint64_t gen = g_kstuff_launch_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (!g_kstuff_auto_pause.load(std::memory_order_acquire))
    return;
  const int opt = (title_id.rfind("CUSA", 0) == 0) ? 2 : 1;
  std::thread([gen, opt]() {
    ::sleep(2);
    if (g_kstuff_launch_gen.load(std::memory_order_acquire) != gen)
      return;
    if (!g_kstuff_auto_pause.load(std::memory_order_acquire))
      return;
    std::string msg;
    if (set_kstuff_paused(true, opt, msg)) {
      g_kstuff_auto_paused_opt.store(opt, std::memory_order_release);
    }
  }).detach();
}

void on_game_exited_kstuff() noexcept {
  g_kstuff_launch_gen.fetch_add(1, std::memory_order_acq_rel);
  const int opt = g_kstuff_auto_paused_opt.exchange(0, std::memory_order_acq_rel);
  if (opt != 0) {
    std::string msg;
    (void)set_kstuff_paused(false, opt, msg);
  }
}

} // namespace max::daemon::tweaks
