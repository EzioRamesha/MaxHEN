#include "http_routes_internal.hpp"

#include "daemon_crashsym.hpp"
#include "http_codec.hpp"

#include <cstdio>

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_string;
using http::extract_json_u64;
using http::is_safe_abs_path;
using http::json_escape;

void register_crashsym_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/crashsym/modules",
                           [](const HttpRequest &rq) {
    const auto mods = crashsym::list_elf_modules();
    std::string j = "{\"ok\":true,\"modules\":[";
    for (size_t i = 0; i < mods.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "\"" + json_escape(mods[i]) + "\"";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("GET", "/api/crashsym/crashes",
                           [](const HttpRequest &rq) {
    const auto files = crashsym::list_crash_files();
    std::string j = "{\"ok\":true,\"crashes\":[";
    for (size_t i = 0; i < files.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "\"" + json_escape(files[i]) + "\"";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/crashsym/symbolicate",
                           [](const HttpRequest &rq) {
    std::string mod, dump;
    uint64_t base = 0;
    (void)extract_json_string(rq.body, "module_path", mod);
    (void)extract_json_string(rq.body, "dump_text", dump);
    (void)extract_json_u64(rq.body, "base_addr", base);
    if (!mod.empty() && !is_safe_abs_path(mod)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"Invalid module path\"}");
      return;
    }
    const auto res = crashsym::symbolicate_text(mod, base, dump);
    std::string j = "{\"ok\":true,\"results\":[";
    for (size_t i = 0; i < res.size(); i++) {
      if (i > 0) j.push_back(',');
      char hex_in[32]{};
      char hex_off[32]{};
      std::snprintf(hex_in, sizeof(hex_in), "0x%llx",
                    static_cast<unsigned long long>(res[i].input_addr));
      std::snprintf(hex_off, sizeof(hex_off), "0x%llx",
                    static_cast<unsigned long long>(res[i].offset));
      j += "{\"addr\":\"" + std::string(hex_in) + "\",\"matched\":" +
           (res[i].matched ? "true" : "false") + ",\"module\":\"" +
           json_escape(res[i].module_name) + "\",\"symbol\":\"" +
           json_escape(res[i].symbol_name) + "\",\"offset\":\"" +
           std::string(hex_off) + "\"}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });
}

} // namespace max::daemon::remote_pkg_http::detail
