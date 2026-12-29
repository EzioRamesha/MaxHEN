#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::compressor {

struct CompressScanItem {
  std::string name;
  std::string path;
  uint64_t size_bytes = 0;
  bool is_archive = false;
};

struct CompressorStatus {
  bool active = false;
  std::string mode; // "idle", "compress", "decompress"
  std::string source_path;
  std::string dest_path;
  std::string current_file;
  uint64_t bytes_done = 0;
  uint64_t bytes_total = 0;
  uint64_t bytes_out = 0;
  uint32_t files_done = 0;
  uint32_t files_total = 0;
  std::string last_error;
};

/** Compresses a directory into a .maxz archive (synchronous helper for tests/workers). */
bool compress_folder_sync(const std::string &src_dir,
                          const std::string &dest_file, int level,
                          std::string &err_out);

/** Decompresses a .maxz archive into dest_dir (synchronous helper for tests/workers). */
bool decompress_archive_sync(const std::string &src_file,
                             const std::string &dest_dir,
                             std::string &err_out);

std::vector<CompressScanItem> scan_targets(const std::string &root_dir);
bool start_compress(const std::string &src_dir, const std::string &dest_file,
                    int level, std::string &err_out);
bool start_decompress(const std::string &src_file, const std::string &dest_dir,
                      std::string &err_out);
void cancel();
CompressorStatus status();

} // namespace max::daemon::compressor
