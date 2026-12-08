#pragma once

#include <cstdint>
#include <string_view>
#include <sys/types.h>
#include <vector>

#include <max/sprx_catalog.hpp>
#include <max/target_coordinator.hpp>

namespace max::daemon::sprx_plugins {

inline constexpr const char *kSprxDir = "/data/MaxHEN/sprx";
inline constexpr const char *kCatalogPath =
    "/data/MaxHEN/sprx/catalog.ini";

void start();
void reconcile();
std::vector<max::sprx::SprxInventoryEntry> inventory();
max::sprx::SprxOperationResult reload_catalog();
max::sprx::SprxOperationResult load_now(std::string_view id);
max::sprx::SprxOperationResult set_enabled(std::string_view id,
                                             bool enabled);
max::sprx::SprxOperationResult set_auto_start(std::string_view id,
                                                bool auto_start);
max::sprx::SprxOperationResult bind_target(std::string_view id,
                                             max::sprx::SprxTargetScope scope);
/** Removes only the manifest entry; it never deletes the module file. */
max::sprx::SprxOperationResult remove(std::string_view id);
bool has_auto_start_for(pid_t pid, std::string_view title_id);
bool are_nids_ready(pid_t pid);
void reconcile_for_session(pid_t pid, std::string_view title_id,
                           const max::target::SessionCancelToken &token);
void on_big_app_exited(pid_t pid, uint32_t app_id,
                       std::string_view title_id);
void stop();

} // namespace max::daemon::sprx_plugins
