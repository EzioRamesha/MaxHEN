/* Copyright (C) 2026 MaxHEN
 *
 * Domain route-table registration entrypoints for the crit daemon RPC server.
 */
#pragma once

#include <max/ipc_router.hpp>

namespace max::daemon::ipc_routes {

void register_system_routes(max::ipc::CommandRouter &router);
void register_fs_routes(max::ipc::CommandRouter &router);
void register_plugin_routes(max::ipc::CommandRouter &router);
void register_target_routes(max::ipc::CommandRouter &router);

} // namespace max::daemon::ipc_routes
