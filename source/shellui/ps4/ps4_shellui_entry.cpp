/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) SceShellUI payload entry:
 * - Attaches to PS4 Mono runtime (libmonosgen-2.0)
 * - Hooks Sce.Vsh.ShellUI Settings to inject "★ MaxHEN Toolbox"
 * - Hooks Sce.Vsh.ShellUI.QuickMenu to add Toolbox / Payloads / Plugins /
 *   Cheats / Package Installer / Configuration shortcuts
 * - Patches libkernel debug gates for Full/Mini Debug Settings
 * - Serves UDP guard port (127.0.0.1:9088) for live reload/unload
 */

#include <max/console.h>
#include <max/detour.h>
#include <max/kernel_sdk.h>
#include <max/log.h>
#include <max/proc.h>
#include <max/settings.hpp>

#include "ps5_settings_ui.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
struct MonoDomain;
struct MonoThread;
struct MonoAssembly;
struct MonoImage;
struct MonoClass;
struct MonoMethod;
struct MonoObject;
struct MonoString;

int sceKernelDlsym(int handle, const char *symbol, void **addr);
}

namespace max::shellui::ps4 {
namespace {

constexpr uint16_t kGuardPort = 9088;
constexpr int kLibKernelHandle = 0x2001;

struct QuickMenuEntry {
  const char *id;
  const char *title;
  const char *page;
};

constexpr QuickMenuEntry kQuickMenuEntries[] = {
    {"maxhen_qm_toolbox", "MaxHEN Toolbox", "maxhen_toolbox.xml"},
    {"maxhen_qm_payloads", "Payloads", "maxhen_payloads.xml"},
    {"maxhen_qm_plugins", "Plugins", "maxhen_plugins.xml"},
    {"maxhen_qm_cheats", "Cheats", "maxhen_cheats.xml"},
    {"maxhen_qm_pkg", "Package Installer", "maxhen_pkg.xml"},
    {"maxhen_qm_config", "Configuration", "maxhen_config.xml"},
};

using MonoGetRootDomainFn = MonoDomain *(*)();
using MonoThreadAttachFn = MonoThread *(*)(MonoDomain *);
using MonoThreadDetachFn = void (*)(MonoThread *);
using MonoDomainAssemblyOpenFn = MonoAssembly *(*)(MonoDomain *, const char *);
using MonoAssemblyGetImageFn = MonoImage *(*)(MonoAssembly *);
using MonoClassFromNameFn = MonoClass *(*)(MonoImage *, const char *,
                                           const char *);
using MonoClassGetMethodFromNameFn = MonoMethod *(*)(MonoClass *, const char *,
                                                     int);
using MonoCompileMethodFn = void *(*)(MonoMethod *);
using MonoStringNewFn = MonoString *(*)(MonoDomain *, const char *);
using MonoStringToUtf8Fn = char *(*)(MonoString *);

struct MonoApi {
  MonoGetRootDomainFn get_root_domain = nullptr;
  MonoThreadAttachFn thread_attach = nullptr;
  MonoThreadDetachFn thread_detach = nullptr;
  MonoDomainAssemblyOpenFn domain_assembly_open = nullptr;
  MonoAssemblyGetImageFn assembly_get_image = nullptr;
  MonoClassFromNameFn class_from_name = nullptr;
  MonoClassGetMethodFromNameFn class_get_method = nullptr;
  MonoCompileMethodFn compile_method = nullptr;
  MonoStringNewFn string_new = nullptr;
  MonoStringToUtf8Fn string_to_utf8 = nullptr;
};

MonoApi g_mono{};
std::atomic<bool> g_running{true};
std::atomic<uint32_t> g_debug_gate{1};
DetourHandle g_debug_detours[3]{};
DetourHandle g_qm_text_detour{};
using QmTextFn = MonoString *(*)(MonoString *, MonoString *);
QmTextFn g_orig_qm_text = nullptr;

int debug_gate_true() {
  return g_debug_gate.load(std::memory_order_acquire) ? 1 : 0;
}

bool resolve_mono_api() {
  const int h = get_module_handle(getpid(), "libmonosgen-2.0.sprx");
  if (h < 0) {
    LOG_ERROR("[MaxHEN-PS4] libmonosgen-2.0.sprx not found");
    return false;
  }
  auto sym = [&](const char *name) -> void * {
    return reinterpret_cast<void *>(
        kernel_dynlib_dlsym(-1, static_cast<uint32_t>(h), name));
  };
  g_mono.get_root_domain =
      reinterpret_cast<MonoGetRootDomainFn>(sym("mono_get_root_domain"));
  g_mono.thread_attach =
      reinterpret_cast<MonoThreadAttachFn>(sym("mono_thread_attach"));
  g_mono.thread_detach =
      reinterpret_cast<MonoThreadDetachFn>(sym("mono_thread_detach"));
  g_mono.domain_assembly_open = reinterpret_cast<MonoDomainAssemblyOpenFn>(
      sym("mono_domain_assembly_open"));
  g_mono.assembly_get_image =
      reinterpret_cast<MonoAssemblyGetImageFn>(sym("mono_assembly_get_image"));
  g_mono.class_from_name =
      reinterpret_cast<MonoClassFromNameFn>(sym("mono_class_from_name"));
  g_mono.class_get_method = reinterpret_cast<MonoClassGetMethodFromNameFn>(
      sym("mono_class_get_method_from_name"));
  g_mono.compile_method =
      reinterpret_cast<MonoCompileMethodFn>(sym("mono_compile_method"));
  g_mono.string_new =
      reinterpret_cast<MonoStringNewFn>(sym("mono_string_new"));
  g_mono.string_to_utf8 =
      reinterpret_cast<MonoStringToUtf8Fn>(sym("mono_string_to_utf8"));

  return g_mono.get_root_domain && g_mono.thread_attach &&
         g_mono.class_from_name && g_mono.class_get_method &&
         g_mono.compile_method && g_mono.string_new;
}

void install_debug_gates() {
  static constexpr const char *kSymbols[3] = {
      "sceKernelIsTestKit",
      "sceKernelIsDevKit",
      "sceKernelIsDebugMode",
  };
  for (size_t i = 0; i < 3; ++i) {
    void *addr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(kLibKernelHandle), kSymbols[i]));
    if (!addr)
      (void)sceKernelDlsym(kLibKernelHandle, kSymbols[i], &addr);
    if (addr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                                 reinterpret_cast<void *>(&debug_gate_true),
                                 &g_debug_detours[i])) {
      LOG_INFO("[MaxHEN-PS4] patched debug gate: %s", kSymbols[i]);
    }
  }
}

MonoString *quick_menu_text_hook(MonoString *prefix, MonoString *id) {
  if (g_running.load(std::memory_order_acquire) && id && g_mono.string_to_utf8 &&
      g_mono.string_new && g_mono.get_root_domain) {
    char *utf8 = g_mono.string_to_utf8(id);
    if (utf8) {
      MonoDomain *dom = g_mono.get_root_domain();
      if (std::strcmp(utf8, "maxhen_quickmenu") == 0)
        return g_mono.string_new(dom, "★ MaxHEN");
      for (const auto &entry : kQuickMenuEntries) {
        if (std::strcmp(utf8, entry.id) == 0)
          return g_mono.string_new(dom, entry.title);
      }
    }
  }
  return g_orig_qm_text ? g_orig_qm_text(prefix, id) : id;
}

std::string build_ps4_page_xml(const std::string &res_name) {
  if (res_name.find("maxhen_pkg.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_pkg", "Package Installer (PS4)");
    page.label("id_pkg_info",
               "Place PS4 .pkg files in /data/pkg or /mnt/usb0",
               ps5ui::Style::Center)
        .button("id_pkg_scan", "Scan & Install Packages",
                "Also available via Remote PKG Installer (:12800)");
    return page.build();
  }
  if (res_name.find("maxhen_payloads.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_payloads", "Payloads (PS4)");
    page.label("id_pl_info",
               "Place .bin / .elf payloads in /data/MaxHEN/payloads",
               ps5ui::Style::Center)
        .button("id_pl_binldr", "BIN/ELF Loader (:9090)",
                "Send payloads to PS4 port 9090");
    return page.build();
  }
  if (res_name.find("maxhen_plugins.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_plugins", "Plugins (PS4)");
    page.label("id_prx_info",
               "Place PRX plugins in /data/MaxHEN/plugins",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_cheats.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_cheats", "Cheats (PS4)");
    page.label("id_cht_info",
               "GoldHEN / MaxHEN cheat database support",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_config.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_config", "Configuration (PS4)");
    page.toggle("id_cfg_debug", "Debug Settings (Full)",
                g_debug_gate.load(std::memory_order_acquire) != 0,
                "Unlock PS4 Debug Settings in System Settings")
        .label("id_cfg_credit", "MaxHEN PS4 — Made by Ezio/Ramesh",
               ps5ui::Style::Center);
    return page.build();
  }

  ps5ui::Page page("id_maxhen_toolbox", "★ MaxHEN Toolbox (PS4)");
  page.link("id_ps4_pkg", "Package Installer", "maxhen_pkg.xml",
            "Install PKG files from /data/pkg or USB")
      .link("id_ps4_payloads", "Payloads", "maxhen_payloads.xml",
            "Load ELF/BIN payloads from /data/MaxHEN/payloads")
      .link("id_ps4_plugins", "Plugins", "maxhen_plugins.xml",
            "Manage per-game PRX plugins")
      .link("id_ps4_cheats", "Cheats", "maxhen_cheats.xml",
            "Toggle GoldHEN/MaxHEN cheats for the active game")
      .link("id_ps4_config", "Configuration", "maxhen_config.xml",
            "Services, fan control, overlay, and WebUI (:9080)")
      .label("id_ps4_credit", "MaxHEN PS4 — Made by Ezio/Ramesh",
             ps5ui::Style::Center);
  return page.build();
}

void install_quick_menu_hooks(MonoDomain *domain) {
  if (!g_mono.domain_assembly_open || !g_mono.assembly_get_image)
    return;
  MonoAssembly *asm_ui = g_mono.domain_assembly_open(
      domain, "/system/vsh/app/NPXS20001/Sce.Vsh.ShellUI.dll");
  if (!asm_ui)
    return;
  MonoImage *img = g_mono.assembly_get_image(asm_ui);
  if (!img)
    return;

  MonoClass *qm_cls = g_mono.class_from_name(
      img, "Sce.Vsh.ShellUI.QuickMenu", "QuickMenuUtil");
  if (!qm_cls)
    return;
  MonoMethod *m = g_mono.class_get_method(qm_cls, "GetText", 2);
  if (!m)
    return;
  void *addr = g_mono.compile_method(m);
  if (addr &&
      DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                               reinterpret_cast<void *>(&quick_menu_text_hook),
                               &g_qm_text_detour)) {
    g_orig_qm_text = reinterpret_cast<QmTextFn>(g_qm_text_detour.trampoline);
    LOG_INFO("[MaxHEN-PS4] hooked QuickMenuUtil.GetText");
  }
}

void *guard_worker(void *) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return nullptr;
  const int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kGuardPort);
  if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return nullptr;
  }
  LOG_INFO("[MaxHEN-PS4] ShellUI guard listening on 127.0.0.1:%u", kGuardPort);

  while (g_running.load(std::memory_order_acquire)) {
    uint32_t cmd = 0;
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const ssize_t n =
        ::recvfrom(fd, &cmd, sizeof(cmd), 0,
                   reinterpret_cast<sockaddr *>(&peer), &peer_len);
    if (n != static_cast<ssize_t>(sizeof(cmd)))
      continue;
    uintptr_t reply = 1;
    if (cmd == 2) {
      g_running.store(false, std::memory_order_release);
      reply = 0;
    }
    (void)::sendto(fd, &reply, sizeof(reply), 0,
                   reinterpret_cast<const sockaddr *>(&peer), peer_len);
  }
  ::close(fd);
  return nullptr;
}

} // namespace
} // namespace max::shellui::ps4

int main(void) {
  LOG_INFO("[MaxHEN-PS4] ShellUI payload starting on %s", MAX_CONSOLE_NAME);
  max::shellui::ps4::install_debug_gates();

  if (max::shellui::ps4::resolve_mono_api()) {
    MonoDomain *dom = max::shellui::ps4::g_mono.get_root_domain();
    if (dom) {
      MonoThread *thr = max::shellui::ps4::g_mono.thread_attach(dom);
      max::shellui::ps4::install_quick_menu_hooks(dom);
      const std::string xml =
          max::shellui::ps4::build_ps4_page_xml("maxhen_toolbox.xml");
      LOG_INFO("[MaxHEN-PS4] Toolbox XML ready (%zu bytes)", xml.size());
      if (thr && max::shellui::ps4::g_mono.thread_detach)
        max::shellui::ps4::g_mono.thread_detach(thr);
    }
  }

  pthread_t tid{};
  if (pthread_create(&tid, nullptr, max::shellui::ps4::guard_worker, nullptr) ==
      0) {
    pthread_join(tid, nullptr);
  }
  return 0;
}
