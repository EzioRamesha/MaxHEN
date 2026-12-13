#include "plugin_ui_bridge_server.hpp"

#include <max/ipc_server.hpp>
#ifndef MAX_HOST_TEST
#include <max/kernel_sdk.h>
#endif
#include <max/log.h>
#include <max/plugin_ui_bridge.hpp>
#include <max/system_tmp.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::plugin_ui_bridge {
namespace {

constexpr size_t kMaxQueuedEventsPerOwner = 64;

class EventQueue final : public plugin_session::EventSource {
public:
  void push(const plugin_ui::ActionEvent &event) {
    std::vector<uint8_t> encoded;
    if (!plugin_bridge::encode_ui_event(event, encoded)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto &queue = by_owner_[event.owner];
    if (queue.size() >= kMaxQueuedEventsPerOwner) queue.pop_front();
    queue.push_back(std::move(encoded));
  }

  plugin_ui::WireResponse poll(std::string_view owner) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = by_owner_.find(std::string(owner));
    if (found == by_owner_.end() || found->second.empty())
      return {plugin_ui::Status::NotFound, {}};
    std::vector<uint8_t> event = std::move(found->second.front());
    found->second.pop_front();
    if (found->second.empty()) by_owner_.erase(found);
    return {plugin_ui::Status::Ok, std::move(event)};
  }

  void disconnect(std::string_view owner) override {
    std::lock_guard<std::mutex> lock(mutex_);
    by_owner_.erase(std::string(owner));
  }

private:
  std::mutex mutex_;
  std::map<std::string, std::deque<std::vector<uint8_t>>> by_owner_;
};

std::mutex g_lifecycle_mutex;
std::atomic_bool g_running{false};
std::atomic_bool g_restart_requested{false};
bool g_started = false;
pthread_t g_server_thread{};
std::mutex g_wake_mutex;
int g_wake_write = -1;
std::atomic<int> g_listener{-1};
std::mutex g_listen_wait_mutex;
std::condition_variable g_listen_cv;
std::atomic_bool g_server_exited{true};

void notify_listen_wait() noexcept {
  std::lock_guard<std::mutex> lock(g_listen_wait_mutex);
  g_listen_cv.notify_all();
}
std::atomic<int> g_client{-1};
std::mutex g_publish_mutex;
std::mutex g_send_mutex;
std::mutex g_client_lifecycle_mutex;
std::mutex g_snapshot_mutex;
std::vector<uint8_t> g_snapshot;
uint64_t g_snapshot_generation = 0;
plugin_ui::ProtocolBroker *g_broker = nullptr;
EventQueue g_events;

bool send_message_locked(int socket, plugin_bridge::MessageType type,
                         std::span<const uint8_t> payload) {
  if (socket < 0 || payload.size() > plugin_bridge::kMaxPayloadSize) return false;
  uint8_t header_bytes[plugin_bridge::kFrameHeaderSize];
  if (!plugin_bridge::encode_frame_header(
          {type, static_cast<uint32_t>(payload.size())}, header_bytes))
    return false;
  return ipc_network_send_full(socket, header_bytes, sizeof(header_bytes)) ==
             static_cast<int>(sizeof(header_bytes)) &&
         (payload.empty() ||
          ipc_network_send_full(socket, payload.data(),
                                static_cast<int32_t>(payload.size())) ==
              static_cast<int>(payload.size()));
}

void publish_snapshot(const plugin_ui::RegistrySnapshot &snapshot, void *) {
  std::vector<uint8_t> encoded;
  std::string error;
  if (!plugin_bridge::encode_snapshot(snapshot, encoded, &error)) {
    LOG_ERROR("[plugin-bridge] snapshot encode failed: %s", error.c_str());
    return;
  }
  std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
  {
    std::lock_guard<std::mutex> lock(g_snapshot_mutex);
    if (snapshot.generation < g_snapshot_generation) return;
    g_snapshot = encoded;
    g_snapshot_generation = snapshot.generation;
  }
  /* Hold g_send_mutex across reading g_client, sending, and error shutdown so
   * close_client() cannot close and allow OS FD reuse mid-publish. */
  std::lock_guard<std::mutex> send_lock(g_send_mutex);
  const int client = g_client.load(std::memory_order_acquire);
  if (client >= 0 &&
      !send_message_locked(client, plugin_bridge::MessageType::Snapshot,
                           encoded))
    (void)shutdown(client, SHUT_RDWR);
}

bool attach_client(int client) {
  /* Bound blocking snapshot writes so a stalled/suspended ShellUI cannot pin
   * g_send_mutex or g_publish_mutex indefinitely. */
  struct timeval snd_tv {};
  snd_tv.tv_sec = 0;
  snd_tv.tv_usec = 500 * 1000;
  (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

  std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
  std::vector<uint8_t> snapshot;
  {
    std::lock_guard<std::mutex> lock(g_snapshot_mutex);
    snapshot = g_snapshot;
  }
  std::lock_guard<std::mutex> send_lock(g_send_mutex);
  if (!send_message_locked(client, plugin_bridge::MessageType::Snapshot,
                           snapshot))
    return false;
  std::lock_guard<std::mutex> life_lock(g_client_lifecycle_mutex);
  g_client.store(client, std::memory_order_release);
  return true;
}

void handle_action(std::span<const uint8_t> payload) {
  plugin_bridge::ActionRequest action;
  if (!plugin_bridge::decode_action(payload, action) || !g_broker) {
    LOG_WARN("[plugin-bridge] rejected malformed ShellUI action");
    return;
  }
  plugin_ui::ActionEvent event;
  const plugin_ui::Status status = g_broker->dispatch_action(
      action.handle, action.node_id, action.value, event);
  if (status != plugin_ui::Status::Ok) {
    LOG_WARN("[plugin-bridge] action rejected handle=%llu node=%s status=%d",
             static_cast<unsigned long long>(action.handle),
             action.node_id.c_str(), static_cast<int>(status));
    return;
  }
  g_events.push(event);
}

void serve_client(int client) {
  while (g_running.load(std::memory_order_acquire)) {
    uint8_t header_bytes[plugin_bridge::kFrameHeaderSize];
    if (ipc_network_recv_full(client, header_bytes, sizeof(header_bytes)) !=
        static_cast<int>(sizeof(header_bytes)))
      break;
    plugin_bridge::FrameHeader header;
    if (!plugin_bridge::decode_frame_header(header_bytes, header) ||
        header.type != plugin_bridge::MessageType::Action)
      break;
    std::vector<uint8_t> payload(header.payload_size);
    if (!payload.empty() &&
        ipc_network_recv_full(client, payload.data(),
                              static_cast<int32_t>(payload.size())) !=
            static_cast<int>(payload.size()))
      break;
    handle_action(payload);
  }
}

void shutdown_client() {
  /* Shutdown under g_client_lifecycle_mutex (never held across blocking send/recv)
   * so restart()/stop() can immediately wake a stalled send() or recv(), while
   * close_client() still serializes close() against both lifecycle and send locks. */
  std::lock_guard<std::mutex> life_lock(g_client_lifecycle_mutex);
  const int client = g_client.load(std::memory_order_acquire);
  if (client >= 0) (void)shutdown(client, SHUT_RDWR);
}

void close_client(int expected) {
  shutdown_client();
  std::lock_guard<std::mutex> send_lock(g_send_mutex);
  std::lock_guard<std::mutex> life_lock(g_client_lifecycle_mutex);
  if (g_client.compare_exchange_strong(expected, -1)) {
    (void)shutdown(expected, SHUT_RDWR);
    ipc_network_close(expected);
  }
}

bool set_bridge_fd_nonblocking_cloexec(int fd) noexcept {
  const int fl = fcntl(fd, F_GETFL, 0);
  const int fdfl = fcntl(fd, F_GETFD, 0);
  return fl >= 0 && fdfl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0 &&
         fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) == 0;
}

void wake_bridge_server() noexcept {
  std::lock_guard<std::mutex> lock(g_wake_mutex);
  if (g_wake_write >= 0) {
    const uint8_t b = 1;
    const ssize_t ignored = write(g_wake_write, &b, sizeof(b));
    (void)ignored;
  }
}

void *server_thread(void *) {
  struct ServerExit {
    ~ServerExit() {
      g_server_exited.store(true, std::memory_order_release);
      notify_listen_wait();
    }
  } server_exit;

  constexpr uintptr_t kRetryTimerIdent = 1u;
  constexpr intptr_t kRetryMs = 250;

  const int kq = kqueue();
  if (kq < 0)
    return nullptr;
  int wake_pipe[2] = {-1, -1};
  if (pipe(wake_pipe) != 0 || !set_bridge_fd_nonblocking_cloexec(wake_pipe[0]) ||
      !set_bridge_fd_nonblocking_cloexec(wake_pipe[1])) {
    if (wake_pipe[0] >= 0)
      close(wake_pipe[0]);
    if (wake_pipe[1] >= 0)
      close(wake_pipe[1]);
    close(kq);
    return nullptr;
  }
  struct kevent wev {};
  EV_SET(&wev, static_cast<uintptr_t>(wake_pipe[0]), EVFILT_READ,
         EV_ADD | EV_ENABLE, 0, 0, nullptr);
  if (kevent(kq, &wev, 1, nullptr, 0, nullptr) != 0) {
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    close(kq);
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(g_wake_mutex);
    g_wake_write = wake_pipe[1];
  }

  int listener = -1;
  bool retry_armed = false;

  auto close_listener_local = [&]() {
    if (listener < 0)
      return;
    const int old_fd = listener;
    listener = -1;
    int expected = old_fd;
    if (g_listener.compare_exchange_strong(expected, -1)) {
      (void)shutdown(old_fd, SHUT_RDWR);
      ipc_network_close(old_fd);
    }
  };

  auto arm_retry = [&]() {
    if (retry_armed)
      return;
    struct kevent tev {};
    EV_SET(&tev, kRetryTimerIdent, EVFILT_TIMER,
           EV_ADD | EV_ENABLE | EV_ONESHOT, 0, kRetryMs, nullptr);
    if (kevent(kq, &tev, 1, nullptr, 0, nullptr) == 0)
      retry_armed = true;
  };

  auto try_bind = [&]() {
    if (listener >= 0 || !g_running.load(std::memory_order_acquire))
      return;
    const int s = ipc_network_listen(MAX_SYSTEM_TMP_SHELLUI_PLUGIN_SOCKET);
    if (s < 0) {
      LOG_ERROR("[plugin-bridge] listen failed: %s", std::strerror(errno));
      arm_retry();
      return;
    }
    (void)set_bridge_fd_nonblocking_cloexec(s);
    struct kevent lev {};
    EV_SET(&lev, static_cast<uintptr_t>(s), EVFILT_READ, EV_ADD | EV_ENABLE, 0,
           0, nullptr);
    if (kevent(kq, &lev, 1, nullptr, 0, nullptr) != 0) {
      ipc_network_close(s);
      arm_retry();
      return;
    }
    listener = s;
    g_listener.store(s, std::memory_order_release);
    notify_listen_wait();
    LOG_INFO("[plugin-bridge] listening on %s",
             MAX_SYSTEM_TMP_SHELLUI_PLUGIN_SOCKET);
  };

  try_bind();

  struct kevent events[8]{};
  while (g_running.load(std::memory_order_acquire)) {
    const int n = kevent(kq, nullptr, 0, events, 8, nullptr);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    for (int i = 0; i < n && g_running.load(std::memory_order_acquire); ++i) {
      const struct kevent &ev = events[i];
      if (ev.filter == EVFILT_TIMER && ev.ident == kRetryTimerIdent) {
        retry_armed = false;
        try_bind();
        continue;
      }
      if (ev.filter != EVFILT_READ)
        continue;
      const int fd = static_cast<int>(ev.ident);
      if (fd == wake_pipe[0]) {
        uint8_t scratch[32];
        while (read(wake_pipe[0], scratch, sizeof(scratch)) > 0) {
        }
        if (g_restart_requested.exchange(false, std::memory_order_acq_rel) &&
            g_running.load(std::memory_order_acquire)) {
          close_listener_local();
          try_bind();
        }
        continue;
      }
      if (fd == listener) {
        if (ev.flags & (EV_EOF | EV_ERROR)) {
          close_listener_local();
          if (g_running.load(std::memory_order_acquire))
            arm_retry();
          continue;
        }
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0)
          continue;
        /* Clear inherited O_NONBLOCK for framed ShellUI stream. */
        const int fl = fcntl(client, F_GETFL, 0);
        if (fl >= 0)
          (void)fcntl(client, F_SETFL, fl & ~O_NONBLOCK);
        if (!attach_client(client)) {
          ipc_network_close(client);
          continue;
        }
        LOG_INFO("[plugin-bridge] ShellUI connected");
        serve_client(client);
        close_client(client);
        LOG_INFO("[plugin-bridge] ShellUI disconnected");
      }
    }

    if (listener >= 0 && g_listener.load(std::memory_order_acquire) < 0 &&
        g_running.load(std::memory_order_acquire)) {
      listener = -1;
      try_bind();
    }
  }

  close_listener_local();
  {
    std::lock_guard<std::mutex> lock(g_wake_mutex);
    g_wake_write = -1;
  }
  close(wake_pipe[0]);
  close(wake_pipe[1]);
  close(kq);
  return nullptr;
}

} // namespace

bool start(plugin_ui::ProtocolBroker &broker, plugin_ui::Registry &registry) {
  std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
  if (g_started)
    return true;
  {
    std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
    std::lock_guard<std::mutex> snap_lock(g_snapshot_mutex);
    g_snapshot.clear();
    g_snapshot_generation = 0;
  }
  g_broker = &broker;
  broker.set_snapshot_sink(publish_snapshot, nullptr);
  publish_snapshot(registry.snapshot(), nullptr);
  g_restart_requested.store(false, std::memory_order_release);
  g_running.store(true, std::memory_order_release);
  g_server_exited.store(false, std::memory_order_release);
  if (pthread_create(&g_server_thread, nullptr, server_thread, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    g_server_exited.store(true, std::memory_order_release);
    broker.set_snapshot_sink(nullptr, nullptr);
    return false;
  }
  /*
   * The ShellUI client sleeps a full second after a refused connect. Do not
   * return until this process is accepting, or the server thread has exited.
   * A still-retrying thread keeps the old "started, bind later" behavior.
   */
  {
    std::unique_lock<std::mutex> wait_lock(g_listen_wait_mutex);
    (void)g_listen_cv.wait_for(wait_lock, std::chrono::seconds(2), [] {
      return g_listener.load(std::memory_order_acquire) >= 0 ||
             g_server_exited.load(std::memory_order_acquire);
    });
  }
  if (g_listener.load(std::memory_order_acquire) < 0 &&
      g_server_exited.load(std::memory_order_acquire)) {
    g_running.store(false, std::memory_order_release);
    (void)pthread_join(g_server_thread, nullptr);
    broker.set_snapshot_sink(nullptr, nullptr);
    return false;
  }
  g_started = true;
  return true;
}

void stop() {
  std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
  if (!g_started)
    return;
  g_running.store(false, std::memory_order_release);
  if (g_broker)
    g_broker->set_snapshot_sink(nullptr, nullptr);
  ipc_release_listen_fd(&g_listener);
  shutdown_client();
  wake_bridge_server();
  if (!pthread_equal(pthread_self(), g_server_thread)) {
    (void)pthread_join(g_server_thread, nullptr);
  }
  unlink(MAX_SYSTEM_TMP_SHELLUI_PLUGIN_SOCKET);
  g_started = false;
}

void restart() {
  if (!g_running.load(std::memory_order_acquire))
    return;
  ipc_release_listen_fd(&g_listener);
  shutdown_client();
  g_restart_requested.store(true, std::memory_order_release);
  wake_bridge_server();
}

void serve_connected_client(int client, plugin_ui::ProtocolBroker &broker,
                            plugin_ui::Registry &registry) {
  {
    std::lock_guard<std::mutex> publish_lock(g_publish_mutex);
    std::lock_guard<std::mutex> snap_lock(g_snapshot_mutex);
    g_snapshot.clear();
    g_snapshot_generation = 0;
  }
  g_broker = &broker;
  broker.set_snapshot_sink(publish_snapshot, nullptr);
  publish_snapshot(registry.snapshot(), nullptr);
  g_running.store(true, std::memory_order_release);
  if (!attach_client(client)) {
    ipc_network_close(client);
  } else {
    serve_client(client);
    close_client(client);
  }
  g_running.store(false, std::memory_order_release);
  broker.set_snapshot_sink(nullptr, nullptr);
  g_broker = nullptr;
}

bool is_listening() {
  return g_listener.load(std::memory_order_acquire) >= 0;
}

bool is_client_connected() {
  return g_client.load(std::memory_order_acquire) >= 0;
}

#if defined(__ORBIS__) || defined(PS4)
extern "C" bool max_ps4_bgft_install_pkg(const char *pkg_path);
#elif !defined(MAX_HOST_TEST)
#include <sys/mman.h>
extern "C" int sceKernelLoadStartModule(const char *name, size_t argc,
                                        const void *argv, uint32_t flags,
                                        uint32_t opt, int *result);
extern "C" int sceKernelDlsym(int handle, const char *symbol, void **addrp);
extern "C" int sceUserServiceGetForegroundUser(int *userId);

namespace {
bool daemon_ps5_bgft_http_install(const std::string &uri,
                                  const std::string &disp,
                                  const std::string &content_id,
                                  uint64_t pkg_size) {
  struct BgftParam {
    int user_id;
    int entitlement_type;
    const char *id;
    const char *content_url;
    const char *content_ex_url;
    const char *content_name;
    const char *icon_path;
    const char *sku_id;
    uint32_t option;
    const char *playgo_scenario_id;
    const char *release_date;
    const char *package_type;
    const char *package_sub_type;
    uint64_t package_size;
  };
  static_assert(sizeof(BgftParam) == 104, "BGFT param ABI mismatch");
  struct BgftHeap {
    void *heap;
    size_t size;
  };
  static std::mutex s_bgft_mu;
  static bool s_bgft_ready = false;
  static BgftHeap s_heap{MAP_FAILED, 1024 * 1024};
  static int (*s_init)(BgftHeap *) = nullptr;
  static int (*s_reg_remote)(BgftParam *, int *) = nullptr;
  static int (*s_start)(int) = nullptr;

  std::lock_guard<std::mutex> lk(s_bgft_mu);
  if (!s_bgft_ready) {
    uint32_t bh = 0;
    if (kernel_dynlib_handle(-1, "libSceBgft.sprx", &bh) != 0) {
      const int loaded = sceKernelLoadStartModule(
          "/system/common/lib/libSceBgft.sprx", 0, nullptr, 0, 0, nullptr);
      if (loaded >= 0)
        bh = static_cast<uint32_t>(loaded);
    }
    if (bh == 0) {
      LOG_WARN("[daemon-pkg] failed to load libSceBgft.sprx");
      return false;
    }
    s_init = reinterpret_cast<int (*)(BgftHeap *)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceInit"));
    s_reg_remote = reinterpret_cast<int (*)(BgftParam *, int *)>(
        kernel_dynlib_dlsym(-1, bh,
                            "sceBgftServiceIntDebugDownloadRegisterPkg"));
    s_start = reinterpret_cast<int (*)(int)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceDownloadStartTask"));
    if (!s_init || !s_reg_remote || !s_start) {
      LOG_WARN("[daemon-pkg] missing BGFT exports");
      return false;
    }
    if (s_heap.heap == MAP_FAILED) {
      s_heap.heap = ::mmap(nullptr, s_heap.size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
      if (s_heap.heap == MAP_FAILED)
        return false;
    }
    const int irc = s_init(&s_heap);
    if (irc != 0 && static_cast<uint32_t>(irc) != 0x80990001u) {
      LOG_WARN("[daemon-pkg] sceBgftServiceInit failed rc=0x%x",
               static_cast<unsigned>(irc));
      return false;
    }
    s_bgft_ready = true;
  }

  int uid = 0x10000000;
  (void)sceUserServiceGetForegroundUser(&uid);
  BgftParam p{uid,
              5,
              content_id.c_str(),
              uri.c_str(),
              "",
              disp.c_str(),
              "",
              "",
              0x10000u,
              "0",
              "",
              "",
              "",
              pkg_size};
  int task_id = -1;
  int rc = s_reg_remote(&p, &task_id);
  if (rc != 0 || task_id < 0) {
    LOG_WARN("[daemon-pkg] BGFT remote register failed (%s) rc=0x%x",
             uri.c_str(), static_cast<unsigned>(rc));
    return false;
  }
  rc = s_start(task_id);
  if (rc != 0) {
    LOG_WARN("[daemon-pkg] BGFT start task=%d failed rc=0x%x", task_id,
             static_cast<unsigned>(rc));
    return false;
  }
  LOG_INFO("[daemon-pkg] BGFT HTTP install started: %s (task=%d)",
           disp.c_str(), task_id);
  return true;
}

bool daemon_ps5_appinst_install(const std::string &uri,
                                const std::string &content_id,
                                uint64_t pkg_size) {
  struct MetaInfo {
    const char *uri;
    const char *ex_uri;
    const char *playgo_scenario_id;
    const char *content_id;
    const char *content_name;
    const char *icon_url;
  };
  struct AppInstallPkgInfo {
    char content_id[0x30];
    int content_type;
    int content_platform;
  };
  struct PlayGoInfo {
    char languages[30][8];
    char playgo_scenario_ids[64][3];
    char content_ids[64][0x30];
    unsigned char unknown[6480];
  };
  using InitFn = int (*)();
  using InstallFn = int (*)(MetaInfo *, AppInstallPkgInfo *, PlayGoInfo *);

  const size_t sl = uri.find_last_of('/');
  std::string disp =
      (sl == std::string::npos) ? uri : uri.substr(sl + 1);
  const size_t qm = disp.find_first_of("?#");
  if (qm != std::string::npos)
    disp.resize(qm);
  if (disp.empty())
    disp = "Package";

  static std::mutex s_appinst_mu;
  static uint32_t s_handle = 0;
  static InitFn s_init = nullptr;
  static InstallFn s_install = nullptr;
  static bool s_ready = false;

  bool appinst_ok = false;
  {
    std::lock_guard<std::mutex> lk(s_appinst_mu);
    if (!s_ready) {
      if (s_handle == 0 &&
          kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &s_handle) != 0) {
        const int loaded = sceKernelLoadStartModule(
            "/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, 0,
            nullptr);
        if (loaded >= 0) {
          s_handle = static_cast<uint32_t>(loaded);
        } else {
          LOG_WARN("[daemon-pkg] load libSceAppInstUtil.sprx failed rc=0x%x",
                   static_cast<unsigned>(loaded));
        }
      }
      if (s_handle != 0) {
        s_init = reinterpret_cast<InitFn>(
            kernel_dynlib_dlsym(-1, s_handle, "sceAppInstUtilInitialize"));
        s_install = reinterpret_cast<InstallFn>(
            kernel_dynlib_dlsym(-1, s_handle,
                                "sceAppInstUtilInstallByPackage"));
        if (s_init && s_install) {
          const int irc = s_init();
          if (irc == 0)
            s_ready = true;
          else
            LOG_WARN("[daemon-pkg] sceAppInstUtilInitialize failed rc=0x%x",
                     static_cast<unsigned>(irc));
        }
      }
    }
    if (s_ready) {
      struct AppInstAuthGuard {
        uintptr_t ucred_addr = 0;
        uintptr_t orig_authid = 0;
        bool active = false;
        AppInstAuthGuard() {
          ucred_addr = static_cast<uintptr_t>(kernel_get_proc_ucred(getpid()));
          if (ucred_addr == 0)
            return;
          if (kernel_copyout(ucred_addr + 0x58, &orig_authid,
                             sizeof(uintptr_t)) != 0 ||
              orig_authid == 0)
            return;
          uintptr_t elevated = 0x3800000000000010ULL; // SHELLCORE_AUTH_ID
          active = (kernel_copyin(&elevated, ucred_addr + 0x58,
                                  sizeof(uintptr_t)) == 0);
        }
        ~AppInstAuthGuard() {
          if (active)
            (void)kernel_copyin(&orig_authid, ucred_addr + 0x58,
                                sizeof(uintptr_t));
        }
      };

      auto playgo = std::make_unique<PlayGoInfo>();
      AppInstallPkgInfo pkg_info{};
      MetaInfo meta{uri.c_str(), "", "", "", disp.c_str(), ""};
      int rc = -1;
      {
        AppInstAuthGuard auth;
        rc = s_install(&meta, &pkg_info, playgo.get());
      }
      if (rc == 0) {
        LOG_INFO("[daemon-pkg] Install started: %s", uri.c_str());
        appinst_ok = true;
      } else {
        LOG_WARN("[daemon-pkg] sceAppInstUtilInstallByPackage(%s) failed rc=0x%x",
                 uri.c_str(), static_cast<unsigned>(rc));
      }
    }
  }
  if (appinst_ok)
    return true;
  if (uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0) {
    return daemon_ps5_bgft_http_install(uri, disp, content_id, pkg_size);
  }
  return false;
}
} // namespace
#endif

bool install_pkg(const std::string &system_pkg_path) {
  return install_pkg_ex(system_pkg_path, std::string(), 0);
}

bool install_pkg_ex(const std::string &system_pkg_path,
                    const std::string &content_id, uint64_t pkg_size) {
  if (system_pkg_path.empty())
    return false;
#if defined(__ORBIS__) || defined(PS4)
  (void)content_id;
  (void)pkg_size;
  return max_ps4_bgft_install_pkg(system_pkg_path.c_str());
#else
#ifndef MAX_HOST_TEST
  if (daemon_ps5_appinst_install(system_pkg_path, content_id, pkg_size))
    return true;
#else
  (void)content_id;
  (void)pkg_size;
#endif
  std::lock_guard<std::mutex> send_lock(g_send_mutex);
  const int client = g_client.load(std::memory_order_acquire);
  if (client < 0)
    return false;
  std::vector<uint8_t> payload(system_pkg_path.begin(), system_pkg_path.end());
  if (!send_message_locked(client, plugin_bridge::MessageType::InstallPkg,
                           payload)) {
    (void)shutdown(client, SHUT_RDWR);
    return false;
  }
  return true;
#endif
}

plugin_session::EventSource &event_source() { return g_events; }

} // namespace max::daemon::plugin_ui_bridge
