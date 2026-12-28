/* Copyright (C) 2025 MaxHEN / LightningMods

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

// Include files
#include <cstdint>
#include <sys/ioctl.h>
#include <max/ucred.h>
#include <max/net.h>
#include <max/proc_query.h>
#include <max/platform.h>
#include "daemon_auto_updater.hpp"
#include "backport_overlay.hpp"
#include "daemon_freeze_watchdog.hpp"
#include "daemon_ftp.hpp"
#include "daemon_pbs.hpp"
#include "browser_fullscreen.hpp"
#include "daemon_headset.hpp"
#include "daemon_klog.hpp"
#include "daemon_ntfs.hpp"
#include "daemon_services.hpp"
#include "daemon_ops.hpp"
#include "game_profiles.hpp"
#include "remote_pkg_http.hpp"
#include <atomic>
#include <memory>
#include "max_thread.hpp"
#include <dlfcn.h>
#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>
#include <thread>
#include <unistd.h>
#include <string>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>

// System includes
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/_pthreadtypes.h>
#include <sys/signal.h>
#include <netinet/in.h>
#include <max/klog_sdk.h>

// Project includes
#include "daemon_housekeeping.hpp"
#include "globalconf.hpp"
#include "force_120hz.hpp"
#include "ipc.hpp"
#include "plugin_ipc_server.hpp"
#include "plugin_manager_runtime.hpp"
#include "app_lifecycle_runtime.hpp"
#include "sprx_plugin_manager_runtime.hpp"
#include "startup_navigation.hpp"
#include "welcome_toast.hpp"
#include <max/net.h>
#include <max/debug_settings_route_policy.hpp>
#include <max/fault_frame.h>
#include <max/fault_policy.h>
#include <max/notify.h>
#include <max/ready.h>

// Structure definitions
typedef struct {
    int32_t type;             // 0x00
    int32_t req_id;           // 0x04
    int32_t priority;         // 0x08
    int32_t msg_id;           // 0x0C
    int32_t target_id;        // 0x10
    int32_t user_id;          // 0x14
    int32_t unk1;             // 0x18
    int32_t unk2;             // 0x1C
    int32_t app_id;           // 0x20
    int32_t error_num;        // 0x24
    int32_t unk3;             // 0x28
    char use_icon_image_uri;  // 0x2C
    char message[1024];       // 0x2D
    char uri[1024];           // 0x42D
    char unkstr[1024];        // 0x82D
  } OrbisNotificationRequest; // Size = 0xC30

typedef struct app_info {
  uint32_t app_id;
  uint64_t unknown1;
  uint32_t app_type;
  char title_id[10];
  char unknown2[0x3c];
} app_info_t;

// External C declarations
extern "C" {
    int sceKernelSendNotificationRequest(int32_t device,
        OrbisNotificationRequest *req,
        size_t size, int32_t blocking);
    int sceSystemServiceGetAppIdOfRunningBigApp(void);
    int sceNetCtlInit();
    int sceUserServiceInitialize(const int *);
    int sceKernelMprotect(void *addr, size_t len, int prot);
    int sceKernelGetProcessName(int pid, char *name);
    int sceKernelGetAppInfo(int pid, app_info_t *info);

    // PayloadAPI definitions
#if !defined(__ORBIS__) && !defined(PS4)
    #include <ps5/payload.h>
#endif

    int sceNotificationSend(int userId, bool isLogged, const char* payload);
}

static constexpr auto DEFAULT_PRIORITY = 256;

static void sig_handler(int signo, siginfo_t *info, void *uctx);

namespace {

void timed_sync(uint32_t timeout_ms) noexcept {
  auto done = std::make_shared<std::atomic<bool>>(false);
  if (!max::daemon::spawn_detached_with_stack([done]() {
        ::sync();
        done->store(true, std::memory_order_release);
      })) {
    ::sync();
    return;
  }
  uint32_t waited = 0;
  while (waited < timeout_ms && !done->load(std::memory_order_acquire)) {
    ::usleep(50 * 1000);
    waited += 50;
  }
  if (!done->load(std::memory_order_acquire)) {
    LOG_WARN("[poweroff] sync() timed out after %u ms (deadlocked mount); "
             "continuing safe poweroff",
             timeout_ms);
  }
}

void on_emergency_freeze_event(const char *reason, bool severe_freeze) {
  static std::atomic<bool> g_backup_busy{false};
  if (g_backup_busy.exchange(true, std::memory_order_acq_rel))
    return;
  const std::string why = reason ? reason : "crash";
  (void)max::daemon::spawn_detached_with_stack([why, severe_freeze]() {
    LOG_WARN("[emergency] Triggering auto save backup (%s, severe=%d)",
             why.c_str(), severe_freeze ? 1 : 0);
    const bool skip_heavy_usb =
        (why.find("USB CAM") != std::string::npos ||
         why.find("OOM") != std::string::npos ||
         why.find("VFS/storage") != std::string::npos);
    int saved = 0;
    int usb = -1;
    if (why.find("VFS/storage") == std::string::npos &&
        why.find("OOM") == std::string::npos) {
      saved = max::daemon::game_profiles::sync_all_save_vault();
      if (!skip_heavy_usb)
        usb = max::daemon::game_profiles::mirror_vault_to_usb();
    }
    LOG_INFO("[emergency] Auto save backup complete (vault=%d usb=%d)",
             saved, usb);
    if (severe_freeze && get_auto_poweroff_on_freeze()) {
      max_notify(1,
                 "Freeze detected (%s)! %d saves secured%s — safe poweroff...",
                 why.c_str(), saved, usb >= 0 ? " + USB0" : "");
      perform_clean_poweroff();
    } else {
      max_notify(1, "MaxHEN Emergency Save Backup (%s): %d saves secured%s",
                 why.c_str(), saved, usb >= 0 ? " + USB0" : "");
    }
    g_backup_busy.store(false, std::memory_order_release);
  });
}

alignas(16) char g_sig_altstack[65536];

void install_crash_handlers() {
  stack_t ss{};
  ss.ss_sp = g_sig_altstack;
  ss.ss_size = sizeof(g_sig_altstack);
  ss.ss_flags = 0;
  (void)sigaltstack(&ss, nullptr);

  struct sigaction action {};
  action.sa_sigaction = sig_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  int signals[16] = {};
  const size_t count =
      max_fault_fatal_signals(signals, sizeof(signals) / sizeof(signals[0]));
  for (size_t i = 0; i < count; ++i)
    sigaction(signals[i], &action, nullptr);
}

/**
 * Starts all managed daemon services with symmetric start()/stop() (join)
 * lifecycles and zero detached wild threads.
 */
bool start_daemon_services() {
  if (app_jailbreak_runtime_start()) {
    if (!app_lifecycle_listener_start()) {
      max::daemon::app_lifecycle::stop();
    }
  } else {
    LOG_WARN("[lifecycle] Big App listener disabled: AppJailbreak runtime is "
             "not ready");
  }

  if (!start_crit_ipc_server()) {
    LOG_ERROR("[daemon] required crit IPC server startup failed");
    app_lifecycle_listener_stop();
    app_jailbreak_runtime_stop();
    return false;
  }

  if (!max::daemon::plugin_ipc::start())
    LOG_WARN("[daemon] plugin IPC server failed to start");

  if (!max::daemon::housekeeping::start())
    LOG_WARN("[daemon] unified housekeeping reactor failed to start");

  if (!fps_sampler_start())
    LOG_WARN("[daemon] FPS sampler service failed to start");

  if (!max::daemon::remote_pkg_http::start())
    LOG_WARN("[daemon] Remote PKG Web UI failed to start");

  max::daemon::klog::set_emergency_backup_callback(on_emergency_freeze_event);

  if (!max::daemon::klog::start())
    LOG_WARN("[daemon] klog streamer failed to start");

  if (!max::daemon::freeze_watchdog::start(on_emergency_freeze_event))
    LOG_WARN("[daemon] freeze watchdog failed to start");

  if (!max::daemon::backport_overlay::start())
    LOG_WARN("[daemon] backport overlay worker failed to start");

  max::daemon::services::sync();

  if (!max::daemon::headset::start())
    LOG_WARN("[daemon] VR headset watcher failed to start");

  return true;
}

} // namespace

static void sig_handler(int signo, siginfo_t *info, void *uctx) {
    (void)uctx;
    /* Disarm immediately so disabled or re-entrant faults never return to the
     * faulting instruction (which would spin forever on SIGSEGV/SIGBUS/SIGILL). */
    if (!is_handler_enabled.exchange(false, std::memory_order_acq_rel)) {
        max_log_emergency("signal handler disabled, exiting on signal %d", signo);
        _exit(max_fault_exit_code(signo));
    }
    const void *fault_addr = info ? info->si_addr : nullptr;
    const int fault_code = info ? info->si_code : 0;
    max_log_emergency("signal %d (code=%d addr=%p) received; main MaxHEN has crashed",
                      signo, fault_code, fault_addr);
    max_print_backtrace(max_log_emergency);
    {
      // Async-signal-safe stock fan restore on fatal crash so console never stays pinned.
      const int ffd = ::open("/dev/icc_fan", O_RDONLY, 0);
      if (ffd >= 0) {
        uint8_t fbuf[28]{};
        if (::ioctl(ffd, 0xC01C8F08UL, fbuf) == 0) {
          fbuf[4] = 0;
          fbuf[5] = 91; // Stock 91 C automatic threshold
          fbuf[6] = 0;
          fbuf[7] = 0;
          (void)::ioctl(ffd, 0xC01C8F07UL, fbuf);
        }
        ::close(ffd);
      }
    }
    (void)max_ready_clear(MAX_READY_DAEMON);
    max_notify_emergency(1, "notify.crash.main");
    _exit(max_fault_exit_code(signo));
}

/** Initializes the daemon, starts its workers, and publishes readiness. */
int main() {
  /* Raw elfldr uploads default to "payload.elf"; publish our stable name. */
  (void)syscall(SYS_thr_set_name, -1, "max_daemon.elf");
  (void)signal(SIGPIPE, SIG_IGN);

  max_log_configure("MaxHEN", "/data/MaxHEN/MaxHEN.log");
  max_log_configure_crash("/data/MaxHEN/MaxHEN_crash.log");
  max::daemon::freeze_watchdog::init_session_marker();
  /* Real linked kernel export (not a dlsym function-pointer variable). */
  max_notify_set_send(reinterpret_cast<max_notify_send_fn>(
      sceKernelSendNotificationRequest));
  max_notify_set_rich_send(reinterpret_cast<max_notify_rich_send_fn>(
      sceNotificationSend));

  char buz[255];

  sceNetCtlInit();
  sceUserServiceInitialize(&DEFAULT_PRIORITY);
  LOG_DEBUG("daemon entered");

  const int instance_lock_fd = max_instance_lock_acquire(MAX_READY_DAEMON);
  if (instance_lock_fd < 0) {
    LOG_WARN("[daemon] instance lock already held; exiting duplicate pid=%d",
             (int)getpid());
    return 0;
  }

  /* Settings (incl. notify i18n language) before any user-facing toast. */
  load_settings();

  OrbisKernelSwVersion sys_ver{};
  if (sceKernelGetProsperoSystemSwVersion(&sys_ver) != 0)
    sys_ver.version = 0;
  const int fw_ver = (sys_ver.version >> 16);
#if !defined(__ORBIS__) && !defined(PS4) && !defined(MAX_HOST_TEST)
  if ((sys_ver.version & 0xffff0000u) == 0x14230000u &&
      KERNEL_ADDRESS_ALLPROC == 0 && KERNEL_ADDRESS_DATA_BASE != 0) {
    const_cast<intptr_t &>(KERNEL_ADDRESS_TEXT_BASE) =
        KERNEL_ADDRESS_DATA_BASE - 0x0CE0000;
    const_cast<intptr_t &>(KERNEL_ADDRESS_ALLPROC) =
        KERNEL_ADDRESS_DATA_BASE + 0x28D9EA0;
    const_cast<intptr_t &>(KERNEL_ADDRESS_SECURITY_FLAGS) =
        KERNEL_ADDRESS_DATA_BASE + 0x0DA4064;
    LOG_INFO("[fw] Applied 14.23 kernel offset fallback (data=0x%lx)",
             static_cast<unsigned long>(KERNEL_ADDRESS_DATA_BASE));
  }
#endif
  const auto debug_settings_route =
      max::debug_settings_route::DebugSettingsRoutePolicy::for_system_version(
          sys_ver.version);

  install_crash_handlers();

  LOG_INFO("=========== starting MaxHEN (0x%X) ... ===========", fw_ver);
  (void)sceKernelMprotect(&buz[0], 100, 0x7); // probe mprotect / kstuff state
  const bool toolbox_only = (fw_ver >= 0x10000);
  max::daemon::force_120hz::init(static_cast<uint32_t>(fw_ver),
                                   g_settings.snapshot().unlock_hfr_vrr);

  /* Drop any stale FPS-overlay ready flag from older builds/configs. */
  max_ready_clear(MAX_FLAG_FPS_OVERLAY);

  /* libmax_proc big-app / name lookups used by get_game_pid / inject paths. */
  max_proc_set_sce_hooks(
      [](int pid, char *name) -> int {
        return sceKernelGetProcessName(pid, name);
      },
      [](pid_t pid, void *info) -> int {
        return sceKernelGetAppInfo(pid, static_cast<app_info_t *>(info));
      },
      []() -> int { return get_running_bigapp_id_fast(); });

  (void)max_net_get_ip_address(&buz[0], sizeof(buz));
  if (!max::daemon::app_lifecycle::start())
    LOG_ERROR("[lifecycle] startup failed; Big App SPRX events disabled");
  // Load the catalog before the SceSysCore listener can publish an event.
  // Big App lifecycle events then use reconcile() against this initialized
  // catalog, rather than racing a second initial start().
  max::daemon::sprx_plugins::start();
  if (!start_daemon_services()) {
    (void)max_ready_clear(MAX_READY_DAEMON);
    return 1;
  }
  for (int attempt = 0;
       attempt < 40 && !crit_ipc_is_listening(); ++attempt)
    usleep(50 * 1000);
  for (int attempt = 0;
       attempt < 100 && !max::daemon::plugin_ipc::is_listening(); ++attempt)
    usleep(50 * 1000);
  if (max::daemon::plugin_ipc::is_listening())
    max::daemon::plugins::start();
  else
    LOG_ERROR("[plugins] startup skipped because plugin IPC is not listening");
  if (!max_ready_signal_pid(MAX_READY_DAEMON, getpid())) {
    LOG_ERROR("[daemon] failed to publish readiness marker");
    (void)max_ready_clear(MAX_READY_DAEMON);
    return 1;
  }

  LOG_DEBUG("is toolbox only: %s | ver: %x", toolbox_only ? "Yes" : "No",
            sys_ver.version);

#if !defined(__ORBIS__) && !defined(PS4)
  /* Toolbox injection is independent from the optional post-load navigation. */
  cmd_enable_toolbox();
#endif

  const max::Settings boot_settings = g_settings.snapshot();

  const std::string welcome_toast_json = max::daemon::make_welcome_toast_json(
      debug_settings_route.toolbox_uri(
          max::debug_settings_route::UriKind::Simple));
  max_notify_try_rich(welcome_toast_json.c_str(), "notify.boot.welcome");
  {
    char ip_buf[MAX_NET_IP_ADDRESS_SIZE] = {};
    if (max_net_get_ip_address(ip_buf, sizeof(ip_buf)) == MAX_NET_IP_OK) {
      max_notify(1, "Web UI & Remote PKG: http://%s:9080/", ip_buf);
    }
  }
  LOG_INFO("StartUp thread created!! - welcome to MaxHEN");

  if (max::daemon::freeze_watchdog::unclean_shutdown_detected()) {
    max_notify(1, "Recovered from unclean shutdown — Save Vault intact");
  }
  max::daemon::apply_startup_destination(boot_settings);
#if !defined(__ORBIS__) && !defined(PS4)
  max::daemon::auto_updater::start_boot_check_if_enabled();
  max::daemon::start_boot_browser_fullscreen_if_enabled();
#endif

  daemon_wait_for_stack_shutdown();
  max::daemon::ftp::stop();
  max::daemon::pbs::stop();
  max::daemon::backport_overlay::stop();
  max::daemon::freeze_watchdog::stop();
  max::daemon::remote_pkg_http::quiesce_active_writers(1500);
  max::daemon::ntfs_mgr::unmount_all();
  timed_sync(3000);
  max::daemon::freeze_watchdog::clear_session_marker();
  cmd_shutdown_max_stack();
  return 0;
}

namespace {
std::atomic<bool> g_auto_poweroff_on_freeze{false};
} // namespace

void set_auto_poweroff_on_freeze(bool enabled) noexcept {
  g_auto_poweroff_on_freeze.store(enabled, std::memory_order_release);
}

bool get_auto_poweroff_on_freeze() noexcept {
  return g_auto_poweroff_on_freeze.load(std::memory_order_acquire);
}

void perform_clean_poweroff() noexcept {
  max::daemon::freeze_watchdog::mark_shutting_down();
  max::daemon::freeze_watchdog::clear_session_marker();
  // Hard deadline: if ftp/pbs/unmount/sceKernelPowerOff hangs on a deadlocked
  // subsystem, force SYS_reboot(RB_POWEROFF) after 12s so user never needs
  // a hard power-button hold.
  (void)max::daemon::spawn_detached_with_stack([]() {
    ::sleep(12);
    (void)::syscall(55, 0x4000);
  });
  max::daemon::ftp::stop();
  max::daemon::pbs::stop();
  max::daemon::backport_overlay::stop();
  // Quiesce active file/PKG/download writers first so no partial files remain.
  max::daemon::remote_pkg_http::quiesce_active_writers(1500);
  // Flush and cleanly unmount any raw-block NTFS volumes first.
  max::daemon::ntfs_mgr::unmount_all();
  timed_sync(3000);
  max::daemon::freeze_watchdog::clear_session_marker();
  using PowerOffFn = int (*)();
  PowerOffFn fn = reinterpret_cast<PowerOffFn>(
      ::dlsym(RTLD_DEFAULT, "sceSystemServicePowerOff"));
  if (!fn) {
    fn = reinterpret_cast<PowerOffFn>(
        ::dlsym(RTLD_DEFAULT, "sceKernelPowerOff"));
  }
  if (fn) {
    (void)fn();
    // Give SceSystemService/SceShellCore up to 8s to show the power-off
    // screen, flush SQLite DBs, and cleanly unmount PFS before raw SYS_reboot.
    ::sleep(8);
  }
  // FreeBSD RB_POWEROFF (0x4000) via SYS_reboot (55) without RB_HALT (0x08),
  // since RB_HALT can leave the CPU halted with a solid white LED.
  timed_sync(1500);
  (void)::syscall(55, 0x4000);
}
