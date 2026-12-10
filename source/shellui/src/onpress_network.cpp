/* Copyright (C) 2025 MaxHEN / LightningMods — OnPress network domain */
#include "account_activator.h"
#include "onpress.hpp"
#include "remote_play.hpp"

#include <arpa/inet.h>
#include <cstdlib>
#include <fstream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static OnPressResult id_disp_titleids(OnPressContext &ctx) {
  bool &dis_tids = ctx.pending.display_tids;
  if (atol(ctx.value.c_str()) == dis_tids) {
    LOG_WARN("Display TIDs already %s", dis_tids ? "Enabled" : "Disabled");
    return OnPressResult::EarlyReturn;
  }
  dis_tids = !dis_tids;
  shellui_request_home_reload();
  return OnPressResult::Handled;
}

static OnPressResult id_remote_play(OnPressContext &ctx) {
  ctx.dirty = false;
  Activator activator(true);
  if (!activator.Valid()) {
    notify("notify.account.invalid");
    return OnPressResult::Consumed;
  }
  if (activator.IsNotActivated())
    return OnPressResult::Consumed;
  return OnPressResult::NotMine;
}

static OnPressResult id_save_rp_info(OnPressContext &) {
  const int usb = usbpath();
  if (usb < 0 || g_remote_play_info.empty()) {
    notify("notify.remote_play.details_unavailable");
    return OnPressResult::EarlyReturn;
  }

  const std::string path = "/usb" + std::to_string(usb) +
                           "/remote_play_info.txt";
  std::ofstream output(path, std::ios::trunc);
  if (!output) {
    notify("notify.remote_play.save_failed");
    return OnPressResult::EarlyReturn;
  }
  output << g_remote_play_info << '\n';
  notify("notify.remote_play.saved");
  return OnPressResult::Consumed;
}

static OnPressResult id_open_maxhen_browser(OnPressContext &) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd >= 0) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9080);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0) {
      const char req[] =
          "POST /api/system/open_browser HTTP/1.1\r\n"
          "Host: 127.0.0.1:9080\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
      (void)::send(fd, req, sizeof(req) - 1, 0);
      char buf[128];
      (void)::recv(fd, buf, sizeof(buf), 0);
    }
    ::close(fd);
  }
  return OnPressResult::Consumed;
}

static const OnPressExactEntry kExact[] = {
    {"id_disp_titleids", id_disp_titleids},
    {"id_remote_play", id_remote_play},
    {"id_save_rp_info", id_save_rp_info},
    {"id_open_maxhen_browser", id_open_maxhen_browser},
};

const OnPressExactEntry *onpress_network_exact(size_t *count) {
  *count = sizeof(kExact) / sizeof(kExact[0]);
  return kExact;
}
