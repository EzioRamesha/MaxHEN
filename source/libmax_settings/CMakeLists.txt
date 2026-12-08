# MaxHEN shared settings (single INI schema for daemon / util / shellui)

add_library(max_settings STATIC source/settings.cpp)
max_configure_library(max_settings C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS C_G0)
target_include_directories(max_settings PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
