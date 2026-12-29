#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::smb {

struct SmbShareInfo {
  std::string name;
  std::string path;
  uint64_t free_bytes = 0;
  uint64_t total_bytes = 0;
};

struct SmbConfig {
  bool enabled = false;
  uint16_t port = 445;
  bool guest_allowed = true;
  std::string server_name = "MAXHEN";
};

struct SmbStatus {
  bool running = false;
  uint16_t active_port = 0;
  uint32_t active_clients = 0;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
  std::string last_error;
  SmbConfig config;
  std::vector<SmbShareInfo> shares;
};

struct Smb2Header {
  uint16_t structure_size = 0;
  uint16_t credit_charge = 0;
  uint32_t status = 0;
  uint16_t command = 0;
  uint16_t credits = 0;
  uint32_t flags = 0;
  uint32_t next_command = 0;
  uint64_t message_id = 0;
  uint32_t reserved = 0;
  uint32_t tree_id = 0;
  uint64_t session_id = 0;
};

bool parse_smb2_header(const uint8_t *buf, size_t len, Smb2Header &out);
std::string resolve_share_relpath(const std::string &share_root,
                                  const std::string &smb_rel_utf8);

bool start(uint16_t preferred_port = 445, std::string *err_out = nullptr);
void stop();
void set_config(const SmbConfig &cfg);
SmbStatus status();

} // namespace max::daemon::smb
