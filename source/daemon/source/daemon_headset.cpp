#include "daemon_headset.hpp"

#include "daemon_ops.hpp"
#include "globalconf.hpp"

#include <max/log.h>
#include <max/rtld_inspector.hpp>

#include <atomic>
#include <cstdio>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::headset {
namespace {

constexpr const char *kVrMarkerPath = "/data/MaxHEN/tmp/vr_active";

std::atomic<bool> g_running{false};
std::atomic<bool> g_vr_active{false};
pthread_t g_thread{};
bool g_thread_started = false;

void write_vr_marker(bool active) {
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  const std::string tmp = std::string(kVrMarkerPath) + ".tmp";
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return;
  const char c = active ? '1' : '0';
  (void)::write(fd, &c, 1);
  ::close(fd);
  (void)::rename(tmp.c_str(), kVrMarkerPath);
}

void *headset_worker(void *) {
  pid_t last_pid = -1;
  bool last_active = false;
  write_vr_marker(false);

  while (g_running.load(std::memory_order_acquire)) {
    const pid_t pid =
        g_settings.snapshot().overlay_enabled ? get_game_pid() : -1;
    bool active = false;

    if (pid > 1) {
      if (pid == last_pid && last_active) {
        active = true;
      } else {
        const auto hmd =
            max::rtld::find_module_by_name(pid, "libSceHmd.sprx", true);
        active = hmd.has_value();
      }
    }

    last_pid = pid;
    if (active != last_active) {
      last_active = active;
      g_vr_active.store(active, std::memory_order_release);
      write_vr_marker(active);
      LOG_INFO("[VR] pid=%d VR headset module %s; overlay %s", (int)pid,
               active ? "detected" : "inactive", active ? "hidden" : "shown");
    }

    ::sleep(2);
  }

  g_vr_active.store(false, std::memory_order_release);
  write_vr_marker(false);
  return nullptr;
}

} // namespace

bool start() noexcept {
  if (g_running.exchange(true, std::memory_order_acq_rel))
    return true;
  if (pthread_create(&g_thread, nullptr, headset_worker, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    return false;
  }
  g_thread_started = true;
  return true;
}

void stop() noexcept {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  if (g_thread_started) {
    (void)pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

bool is_vr_active() noexcept {
  return g_vr_active.load(std::memory_order_acquire);
}

} // namespace max::daemon::headset
