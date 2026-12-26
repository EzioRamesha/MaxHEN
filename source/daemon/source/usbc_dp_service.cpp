#include "usbc_dp_service.hpp"

#include "http_codec.hpp"
#include <max/log.h>
#include <max/notify.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#endif

namespace max::daemon::usbc_dp {
namespace {

constexpr const char *kPrimaryConfPath = "/data/ps5-usbc-dp.conf";
constexpr const char *kFallbackConfPath = "/data/MaxHEN/usbc_dp.conf";
constexpr size_t kMaxConfigBytes = 1024;
constexpr unsigned kReferenceDeviceCount = 3;
constexpr unsigned kMaxCustomDevices = 5;

struct SupportedDevice {
  uint16_t vendor_id;
  uint16_t product_min;
  uint16_t product_max;
  uint16_t reserved;
  uint32_t flags;
};

struct SupportedDevices {
  uint8_t port{};
  uint8_t count{};
  uint8_t reserved[2]{};
  SupportedDevice entries[8]{};
};

static_assert(sizeof(SupportedDevice) == 12);
static_assert(sizeof(SupportedDevices) == 100);

constexpr SupportedDevices kReferenceDevices{
    .port = 0,
    .count = kReferenceDeviceCount,
    .reserved = {},
    .entries = {
        {0x054c, 0x0cde, 0x0cde, 0, 2},
        {0x054c, 0x0d6b, 0x0d75, 0, 0},
        {0x05e3, 0x0000, 0xffff, 0, 0},
    },
};
constexpr SupportedDevice kDefaultAdapter{0x057e, 0x2003, 0x2003, 0, 0};

std::string_view trim_line(std::string_view line) {
  line = line.substr(0, line.find('#'));
  const size_t first = line.find_first_not_of(" \t\r");
  if (first == std::string_view::npos)
    return {};
  const size_t last = line.find_last_not_of(" \t\r");
  return line.substr(first, last - first + 1);
}

bool parse_hex_id(std::string_view text, uint16_t &id) {
  if (text.size() != 4 || text.starts_with("0x") || text.starts_with("0X"))
    return false;
  unsigned value = 0;
  const auto [parsed, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value, 16);
  if (ec != std::errc{} || parsed != text.data() + text.size())
    return false;
  id = static_cast<uint16_t>(value);
  return true;
}

bool parse_adapters_text(std::string_view text, SupportedDevices &devices,
                         std::string &out_err) {
  devices = kReferenceDevices;
  unsigned line_no = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos)
      nl = text.size();
    ++line_no;
    const std::string_view line = trim_line(text.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty())
      continue;
    if (line.size() != 9 || line[4] != ':') {
      out_err = "Line " + std::to_string(line_no) + ": expected VID:PID (e.g. 057e:2003)";
      return false;
    }
    if (devices.count >= kReferenceDeviceCount + kMaxCustomDevices) {
      out_err = "Too many adapters (max " + std::to_string(kMaxCustomDevices) + ")";
      return false;
    }
    uint16_t vid = 0, pid = 0;
    if (!parse_hex_id(line.substr(0, 4), vid) ||
        !parse_hex_id(line.substr(5, 4), pid) || vid == 0 || vid == 0xffff) {
      out_err = "Line " + std::to_string(line_no) + ": invalid hex VID:PID";
      return false;
    }
    bool dup = false;
    for (unsigned i = 0; i < devices.count; ++i) {
      const auto &e = devices.entries[i];
      if (e.vendor_id == vid && pid >= e.product_min && pid <= e.product_max) {
        dup = true;
        break;
      }
    }
    if (!dup)
      devices.entries[devices.count++] = {vid, pid, pid, 0, 0};
  }
  if (devices.count == kReferenceDeviceCount)
    devices.entries[devices.count++] = kDefaultAdapter;
  return true;
}

std::string read_small_file(const char *path) {
  struct stat st {};
  if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > static_cast<off_t>(kMaxConfigBytes)) {
    return "";
  }
  const int fd = ::open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return "";
  std::string buf(static_cast<size_t>(st.st_size), '\0');
  const ssize_t n = ::read(fd, buf.data(), buf.size());
  ::close(fd);
  if (n <= 0)
    return "";
  buf.resize(static_cast<size_t>(n));
  return buf;
}

struct ServiceState {
  std::mutex mu;
  std::condition_variable cv;
  std::thread worker;
  bool enabled = false;
  bool stop_requested = false;
  std::string state = "off";
  std::string route = "hdmi";
  std::string last_error;
  uint32_t lanes = 0;
  uint32_t rate = 0;
} g_svc;

void set_status(const char *state, const char *route, const std::string &err,
                uint32_t lanes = 0, uint32_t rate = 0) {
  std::lock_guard<std::mutex> lk(g_svc.mu);
  g_svc.state = state;
  g_svc.route = route;
  g_svc.last_error = err;
  g_svc.lanes = lanes;
  g_svc.rate = rate;
}

bool sleep_or_stop(unsigned ms) {
  std::unique_lock<std::mutex> lk(g_svc.mu);
  return !g_svc.cv.wait_for(lk, std::chrono::milliseconds(ms),
                            [] { return g_svc.stop_requested; });
}

#ifdef __PROSPERO__
enum class DisplayRoute { Unknown, Hdmi, UsbC };
enum class LinkState { Error, Disconnected, Training, Ready };

struct AvQuery {
  uint32_t port;
  uint32_t reserved;
  void *result;
};
struct EdidQuery {
  uint64_t port;
  uint8_t *data;
  uint8_t *count;
};
struct PipelineQuery {
  uint32_t kind;
  uint32_t reserved1;
  uint32_t reserved2;
  uint32_t bytes;
  uint32_t *reply;
  uint64_t reserved3;
};
struct PortList {
  uint8_t count;
  uint8_t reserved[3];
  uint8_t entries[4][4];
};
struct PortModeRequest {
  uint8_t port;
  uint8_t mode;
  uint8_t reserved[2];
};
struct PortState {
  uint8_t port{};
  uint8_t connection{};
  uint8_t type{};
  uint8_t vconn{};
  uint8_t power{};
  uint8_t mux{};
  uint8_t orientation{};
  uint8_t alternate_mode{};
  uint8_t pin_assignment{};
  uint8_t hotplug_detect{};
  uint8_t reserved[2]{};
  bool operator==(const PortState &) const = default;
};

constexpr auto kGetConnection = _IOWR(0x9a, 0x20, AvQuery);
constexpr auto kGetEdid = _IOWR(0x9a, 0x2b, EdidQuery);
constexpr auto kGetTraining = _IOWR(0x9a, 0x2d, AvQuery);
constexpr auto kGetPipeline = _IOW(0x82, 0x18, PipelineQuery);
constexpr auto kGetPorts = _IOR(0xb9, 2, PortList);
constexpr auto kGetState = _IOWR(0xb9, 13, PortState);
constexpr auto kSetPortMode = _IOW(0xb9, 14, PortModeRequest);
constexpr auto kGetPortMode = _IOWR(0xb9, 15, PortModeRequest);
constexpr auto kSetSupportedDevices = _IOW(0xb9, 23, SupportedDevices);

static_assert(kGetConnection == 0xc0109a20UL && kGetEdid == 0xc0189a2bUL &&
              kGetTraining == 0xc0109a2dUL && kGetPipeline == 0x80208218UL);
static_assert(kGetPorts == 0x4014b902UL && kGetState == 0xc00cb90dUL &&
              kSetPortMode == 0x8004b90eUL && kGetPortMode == 0xc004b90fUL &&
              kSetSupportedDevices == 0x8064b917UL);

using FnConfigureLayout = int (*)(int, uintptr_t, uintptr_t, uintptr_t);
using FnGetPipelineStatus = int (*)(void *, void *);

struct VideoOutApi {
  FnConfigureLayout configure_layout = nullptr;
  FnGetPipelineStatus get_pipeline_status = nullptr;
  bool resolved = false;
};

VideoOutApi resolve_video_out() {
  VideoOutApi api;
  void *h = ::dlopen("/system/common/lib/libSceVideoOut.sprx", RTLD_NOLOAD);
  if (!h)
    h = ::dlopen("libSceVideoOut.sprx", RTLD_NOLOAD);
  if (!h)
    return api;
  api.configure_layout = reinterpret_cast<FnConfigureLayout>(
      ::dlsym(h, "sceVideoOutSysConfigureLayout"));
  api.get_pipeline_status = reinterpret_cast<FnGetPipelineStatus>(
      ::dlsym(h, "sceVideoOutSysGetPipelineStatus"));
  api.resolved = (api.configure_layout != nullptr &&
                  api.get_pipeline_status != nullptr);
  return api;
}

DisplayRoute current_route() {
  const int fd = ::open("/dev/dce", O_RDONLY);
  if (fd < 0)
    return DisplayRoute::Unknown;
  alignas(16) uint32_t status[4]{0, UINT32_MAX, UINT32_MAX, 0};
  const PipelineQuery query{29, 0, 0, sizeof(status), status, 0};
  const int rc = ::ioctl(fd, kGetPipeline, &query);
  ::close(fd);
  if (rc != 0 || status[1] != 2 || status[2] > 1)
    return DisplayRoute::Unknown;
  return status[2] == 1 ? DisplayRoute::UsbC : DisplayRoute::Hdmi;
}

bool hdmi_ready(const VideoOutApi &api) {
  if (!api.get_pipeline_status)
    return false;
  alignas(32) uint32_t flags[8]{UINT32_MAX, UINT32_MAX};
  return api.get_pipeline_status(flags, nullptr) == 0 && flags[0] == 0 &&
         flags[1] == 0;
}

int select_route(const VideoOutApi &api, DisplayRoute r) {
  if (!api.configure_layout)
    return -1;
  if (r == DisplayRoute::Hdmi)
    return api.configure_layout(0x80, 0, 0, 0);
  if (r == DisplayRoute::UsbC)
    return api.configure_layout(0x81, 0, 0, 0);
  return -1;
}

bool wait_for_route(DisplayRoute expected) {
  unsigned matches = 0;
  for (unsigned i = 0; i < 6; ++i) {
    if (!sleep_or_stop(500))
      return false;
    matches = (current_route() == expected) ? (matches + 1) : 0;
    if (matches == 2)
      return true;
  }
  return false;
}

struct Receiver {
  uint8_t edid[128]{};
  uint32_t lanes = 0;
  uint32_t rate = 0;
  bool valid() const {
    static constexpr uint8_t kHeader[8]{0x00, 0xff, 0xff, 0xff,
                                        0xff, 0xff, 0xff, 0x00};
    return lanes >= 1 && lanes <= 4 && rate != 0 &&
           std::memcmp(edid, kHeader, sizeof(kHeader)) == 0;
  }
};

int av_connection(int av_fd) {
  uint32_t state = UINT32_MAX;
  const AvQuery q{1, 0, &state};
  if (::ioctl(av_fd, kGetConnection, &q) != 0 || state > 1)
    return -1;
  return static_cast<int>(state);
}

LinkState read_receiver(Receiver &out) {
  out = {};
  const int fd = ::open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0)
    return LinkState::Error;
  const int conn = av_connection(fd);
  LinkState st = (conn == 0) ? LinkState::Disconnected : LinkState::Error;
  if (conn == 1) {
    alignas(32) uint8_t edid_blocks[1024]{};
    alignas(32) uint32_t training_status[16]{};
    uint8_t block_count = 0;
    const EdidQuery eq{1, edid_blocks, &block_count};
    const AvQuery tq{1, 0, training_status};
    st = LinkState::Training;
    if (::ioctl(fd, kGetEdid, &eq) == 0 && block_count > 0 &&
        block_count <= 4 && ::ioctl(fd, kGetTraining, &tq) == 0 &&
        av_connection(fd) == 1) {
      std::memcpy(out.edid, edid_blocks, sizeof(out.edid));
      out.lanes = training_status[0];
      out.rate = training_status[1];
      st = LinkState::Ready;
    }
  }
  ::close(fd);
  return st;
}

bool known_usbc_controller() {
  struct Field {
    const char *name;
    uint32_t val;
  };
  static constexpr Field kExpected[]{
      {"major", 1},    {"minor", 24}, {"branch", 4},
      {"revision", 9182}, {"modify", 32}, {"edition", 69},
  };
  for (const auto &f : kExpected) {
    char key[64];
    std::snprintf(key, sizeof(key), "machdep.aeolia.emc.version.%s", f.name);
    uint32_t v = 0;
    size_t sz = sizeof(v);
    if (::sysctlbyname(key, &v, &sz, nullptr, 0) != 0 || sz != sizeof(v) ||
        v != f.val)
      return false;
  }
  return true;
}

bool configure_usbc_controller(const SupportedDevices &devices,
                               unsigned &out_timeout_s, std::string &out_err) {
  if (!known_usbc_controller()) {
    out_err = "Unsupported USB-C controller version";
    return false;
  }
  const int ctrl = ::open("/dev/usbc", O_RDWR | O_NONBLOCK | O_NOFOLLOW);
  const int av = ::open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
  if (ctrl < 0 || av < 0) {
    if (ctrl >= 0) ::close(ctrl);
    if (av >= 0) ::close(av);
    out_err = "Cannot open /dev/usbc or /dev/av_control";
    return false;
  }

  constexpr PortList kExpectedPorts{.count = 1, .reserved = {}, .entries = {{0, 1, 0, 0}}};
  PortList ports{};
  if (::ioctl(ctrl, kGetPorts, &ports) != 0 ||
      std::memcmp(&ports, &kExpectedPorts, sizeof(ports)) != 0) {
    ::close(av);
    ::close(ctrl);
    out_err = "Unexpected USB-C port layout";
    return false;
  }

  PortState st{};
  if (::ioctl(ctrl, kGetState, &st) != 0) {
    ::close(av);
    ::close(ctrl);
    out_err = "Failed reading USB-C port state";
    return false;
  }

  const int conn = av_connection(av);
  if (conn == 1 || st.alternate_mode == 2) {
    ::close(av);
    ::close(ctrl);
    out_timeout_s = 30;
    return true;
  }

  SupportedDevices req = devices;
  if (::ioctl(ctrl, kSetSupportedDevices, &req) != 0) {
    const int e = errno;
    ::close(av);
    ::close(ctrl);
    out_err = "SetSupportedDevices failed (errno=" + std::to_string(e) + ")";
    return false;
  }

  const bool empty_port = (st.connection == 1 && st.type == 0);
  if (!empty_port) {
    // Re-cycle attached adapter so PD controller re-negotiates DP Alt-Mode.
    PortModeRequest detect_req{0, 3, {0, 0}};
    PortModeRequest normal_req{0, 5, {0, 0}};
    (void)::ioctl(ctrl, kSetPortMode, &detect_req);
    (void)sleep_or_stop(1000);
    if (::ioctl(ctrl, kSetPortMode, &normal_req) != 0)
      (void)::ioctl(ctrl, kSetPortMode, &normal_req);
    out_timeout_s = 30;
    max_notify(1, "%s", "Keep USB-C adapter connected. Waiting for DisplayPort...");
  } else {
    out_timeout_s = 180;
    max_notify(1, "%s", "Connect your USB-C DisplayPort adapter now.");
  }

  ::close(av);
  ::close(ctrl);
  return true;
}

void restore_hdmi(const VideoOutApi &api, const char *reason) {
  (void)select_route(api, DisplayRoute::Hdmi);
  const bool ok = wait_for_route(DisplayRoute::Hdmi);
  LOG_INFO("[usbc-dp] Restored HDMI (%s, verified=%d)", reason, ok ? 1 : 0);
  set_status("hdmi_recovered", "hdmi", ok ? reason : "HDMI recovery unconfirmed");
  max_notify(1, "%s", ok ? "Switched video output back to HDMI."
                        : "HDMI recovery unconfirmed.");
}

void worker_main() {
  const VideoOutApi api = resolve_video_out();
  if (!api.resolved) {
    LOG_ERROR("[usbc-dp] sceVideoOutSys* symbols unavailable");
    set_status("error", "unknown", "sceVideoOutSys symbols unavailable");
    return;
  }

  if (current_route() != DisplayRoute::UsbC) {
    if (current_route() != DisplayRoute::Hdmi || !hdmi_ready(api)) {
      set_status("error", "unknown", "HDMI baseline not ready");
      return;
    }

    Receiver rx{};
    const LinkState link = read_receiver(rx);
    if (link == LinkState::Error) {
      set_status("error", "hdmi", "Failed reading /dev/av_control");
      return;
    }

    unsigned timeout_s = 10;
    if (link == LinkState::Disconnected) {
      SupportedDevices devs{};
      std::string err;
      const std::string conf = read_adapters_conf();
      if (!parse_adapters_text(conf, devs, err)) {
        set_status("error", "hdmi", err);
        return;
      }
      set_status("waiting_adapter", "hdmi", "");
      if (!configure_usbc_controller(devs, timeout_s, err)) {
        set_status("error", "hdmi", err);
        return;
      }
    }

    set_status("waiting_display", "hdmi", "");
    const auto start = std::chrono::steady_clock::now();
    bool ready = false;
    while (sleep_or_stop(500)) {
      if (read_receiver(rx) == LinkState::Ready && rx.valid()) {
        ready = true;
        break;
      }
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - start)
              .count();
      if (elapsed >= static_cast<long long>(timeout_s)) {
        set_status("error", "hdmi", "Timed out waiting for USB-C DisplayPort link");
        return;
      }
    }
    if (!ready) {
      set_status("off", "hdmi", "");
      return;
    }

    LOG_INFO("[usbc-dp] DP link valid (lanes=%u rate=%u), switching to USB-C",
             rx.lanes, rx.rate);
    (void)select_route(api, DisplayRoute::UsbC);
    if (!wait_for_route(DisplayRoute::UsbC)) {
      restore_hdmi(api, "USB-C layout switch failed");
      return;
    }
    set_status("active_usbc", "usbc", "", rx.lanes, rx.rate);
    max_notify(1, "%s", "USB-C DisplayPort active. Auto-recovery monitoring enabled.");
  } else {
    set_status("active_usbc", "usbc", "");
  }

  unsigned unready = 0;
  while (sleep_or_stop(1000)) {
    if (current_route() == DisplayRoute::Hdmi) {
      set_status("hdmi_recovered", "hdmi", "Switched to HDMI");
      return;
    }
    Receiver cur{};
    const LinkState link = read_receiver(cur);
    if (link == LinkState::Disconnected) {
      restore_hdmi(api, "USB-C display disconnected");
      return;
    }
    if (link == LinkState::Ready && cur.valid()) {
      unready = 0;
      set_status("active_usbc", "usbc", "", cur.lanes, cur.rate);
      continue;
    }
    if (++unready >= 10) {
      restore_hdmi(api, "USB-C DisplayPort link lost");
      return;
    }
  }

  if (current_route() == DisplayRoute::UsbC)
    restore_hdmi(api, "USB-C DisplayPort disabled");
  else
    set_status("off", "hdmi", "");
}
#else
void worker_main() {
  set_status("off", "hdmi", "");
  while (sleep_or_stop(1000)) {
  }
}
#endif

} // namespace

std::string read_adapters_conf() {
  std::string s = read_small_file(kPrimaryConfPath);
  if (s.empty())
    s = read_small_file(kFallbackConfPath);
  if (s.empty())
    s = "057e:2003  # onn 7-port adapter (default)\n";
  return s;
}

bool save_adapters_conf(const std::string &text, std::string &out_err) {
  if (text.size() > kMaxConfigBytes) {
    out_err = "Config exceeds 1024 bytes";
    return false;
  }
  SupportedDevices devs{};
  if (!parse_adapters_text(text, devs, out_err))
    return false;

  const std::string tmp = std::string(kPrimaryConfPath) + ".tmp";
  const int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd < 0) {
    out_err = "Failed writing " + std::string(kPrimaryConfPath);
    return false;
  }
  const ssize_t w = ::write(fd, text.data(), text.size());
  ::close(fd);
  if (w != static_cast<ssize_t>(text.size()) ||
      ::rename(tmp.c_str(), kPrimaryConfPath) != 0) {
    (void)::unlink(tmp.c_str());
    out_err = "Failed committing " + std::string(kPrimaryConfPath);
    return false;
  }
  return true;
}

void sync_settings(bool enabled) {
  std::thread old_worker;
  {
    std::lock_guard<std::mutex> lk(g_svc.mu);
    if (enabled == g_svc.enabled && g_svc.worker.joinable())
      return;
    g_svc.enabled = enabled;
    g_svc.stop_requested = true;
    g_svc.cv.notify_all();
    old_worker = std::move(g_svc.worker);
  }
  if (old_worker.joinable())
    old_worker.join();

  if (!enabled) {
    set_status("off", "hdmi", "");
    return;
  }

  std::lock_guard<std::mutex> lk(g_svc.mu);
  g_svc.stop_requested = false;
  g_svc.state = "starting";
  g_svc.last_error.clear();
  g_svc.worker = std::thread(worker_main);
}

std::string status_json() {
  std::lock_guard<std::mutex> lk(g_svc.mu);
  return std::string("{\"ok\":true,\"enabled\":") +
         (g_svc.enabled ? "true" : "false") + ",\"state\":\"" +
         http::json_escape(g_svc.state) + "\",\"route\":\"" +
         http::json_escape(g_svc.route) + "\",\"lanes\":" +
         std::to_string(g_svc.lanes) + ",\"rate\":" +
         std::to_string(g_svc.rate) + ",\"error\":\"" +
         http::json_escape(g_svc.last_error) + "\",\"conf\":\"" +
         http::json_escape(read_adapters_conf()) + "\"}";
}

} // namespace max::daemon::usbc_dp
