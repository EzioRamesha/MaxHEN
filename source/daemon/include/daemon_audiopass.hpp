#pragma once

#include <cstdint>
#include <string>

namespace max::daemon::audiopass {

struct AudioPassStatus {
  bool supported = false;
  int active_mode = 0xFF; // 0xFF = stock auto
  std::string active_label;
  std::string last_error;
};

bool set_mode(int mode, std::string *err_out = nullptr);
void reset_on_exit();
AudioPassStatus status();

} // namespace max::daemon::audiopass
