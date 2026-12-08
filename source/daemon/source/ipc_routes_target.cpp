/* Copyright (C) 2026 MaxHEN
 *
 * Crit daemon IPC routes: TargetPatchEngine live memory patch execution.
 */
#include "daemon_ipc_routes.hpp"

#include "max_cjson.hpp"
#include "target_patch_runtime.hpp"

#include <string>

namespace max::daemon::ipc_routes {
namespace {

using max::ipc::PayloadKind;
using max::ipc::Reply;
using max::ipc::RequestContext;
using max::ipc::RouteEntry;

Reply handle_target_patch_sync(const RequestContext &ctx) {
  bool err = true;
  std::string resp = max::daemon::target_runtime::handle_patch_sync_rpc(
      const_cast<cJSON *>(ctx.json), err);
  return err ? Reply::failed(std::move(resp)) : Reply::ok(std::move(resp));
}

Reply handle_target_patch_toggle(const RequestContext &ctx) {
  bool err = true;
  std::string resp = max::daemon::target_runtime::handle_patch_toggle_rpc(
      const_cast<cJSON *>(ctx.json), err);
  return err ? Reply::failed(std::move(resp)) : Reply::ok(std::move(resp));
}

Reply handle_target_patch_clear(const RequestContext &ctx) {
  const int pid = max_cjson::int_item(ctx.json, "pid", -1);
  const char *tid = max_cjson::string_item(ctx.json, "tid", "");
  max::daemon::target_runtime::handle_patch_clear(pid, tid ? tid : "");
  return Reply::ok("ok");
}

constexpr RouteEntry kTargetRoutes[] = {
    {BREW_TARGET_PATCH_SYNC, PayloadKind::Json, handle_target_patch_sync,
     "BREW_TARGET_PATCH_SYNC"},
    {BREW_TARGET_PATCH_TOGGLE, PayloadKind::Json, handle_target_patch_toggle,
     "BREW_TARGET_PATCH_TOGGLE"},
    {BREW_TARGET_PATCH_CLEAR, PayloadKind::Json, handle_target_patch_clear,
     "BREW_TARGET_PATCH_CLEAR"},
};

} // namespace

void register_target_routes(max::ipc::CommandRouter &router) {
  (void)router.register_routes(kTargetRoutes);
}

} // namespace max::daemon::ipc_routes
