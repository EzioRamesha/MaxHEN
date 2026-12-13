#pragma once

#include <max/plugin_session.hpp>
#include <max/plugin_ui.hpp>
#include <string>

namespace max::daemon::plugin_ui_bridge {

bool start(plugin_ui::ProtocolBroker &broker, plugin_ui::Registry &registry);
void stop();
void restart();
bool is_listening();
bool is_client_connected();
bool install_pkg(const std::string &system_pkg_path);
bool install_pkg_ex(const std::string &system_pkg_path,
                    const std::string &content_id, uint64_t pkg_size);
plugin_session::EventSource &event_source();

/**
 * Serve one already-accepted ShellUI bridge socket using the same attach /
 * publish / shutdown / close lifecycle as server_thread(). Useful for host
 * concurrency tests without binding a system_tmp path.
 */
void serve_connected_client(int client, plugin_ui::ProtocolBroker &broker,
                            plugin_ui::Registry &registry);

} // namespace max::daemon::plugin_ui_bridge
