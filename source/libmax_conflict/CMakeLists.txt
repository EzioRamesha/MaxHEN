# Foreign payload conflict detection (process-name strategies)

add_library(max_conflict STATIC source/conflict.c)
max_configure_library(max_conflict C_STANDARD 11)
target_include_directories(max_conflict PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_conflict PUBLIC max_proc)
