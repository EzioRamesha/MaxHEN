#include "daemon_compressor.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "../../../third_party/cheat_support/miniz.h"
#include "http_codec.hpp"
#include "max_thread.hpp"
#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(PS4) && !defined(MAX_HOST_TEST)
#include <zstd.h>
#endif

namespace max::daemon::compressor {
namespace {

constexpr char kMagic[8] = {'M', 'A', 'X', 'Z', '0', '0', '0', '1'};
constexpr size_t kChunkSize = 512 * 1024;

std::mutex g_mu;
CompressorStatus g_st;
std::atomic<bool> g_cancel{false};
pthread_t g_th{};
bool g_joinable = false;

void ensure_parent_dirs(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); i++) {
    cur.push_back(path[i]);
    if (path[i] == '/') {
      if (cur.size() > 1) ::mkdir(cur.c_str(), 0777);
    }
  }
}

void collect_files(const std::string &base, const std::string &rel,
                   std::vector<std::pair<std::string, uint64_t>> &files,
                   uint64_t &total_bytes) {
  std::string dir = rel.empty() ? base : (base + "/" + rel);
  DIR *d = ::opendir(dir.c_str());
  if (!d) return;
  struct dirent *ent = nullptr;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string nm(ent->d_name);
    if (nm == "." || nm == "..") continue;
    std::string child_rel = rel.empty() ? nm : (rel + "/" + nm);
    std::string child_full = base + "/" + child_rel;
    struct stat st {};
    if (::stat(child_full.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      collect_files(base, child_rel, files, total_bytes);
    } else if (S_ISREG(st.st_mode)) {
      files.push_back({child_rel, static_cast<uint64_t>(st.st_size)});
      total_bytes += static_cast<uint64_t>(st.st_size);
    }
  }
  ::closedir(d);
}

void write_u16(std::ofstream &o, uint16_t v) {
  uint8_t b[2] = {static_cast<uint8_t>(v & 0xff),
                  static_cast<uint8_t>((v >> 8) & 0xff)};
  o.write(reinterpret_cast<const char *>(b), 2);
}
void write_u32(std::ofstream &o, uint32_t v) {
  uint8_t b[4] = {static_cast<uint8_t>(v & 0xff),
                  static_cast<uint8_t>((v >> 8) & 0xff),
                  static_cast<uint8_t>((v >> 16) & 0xff),
                  static_cast<uint8_t>((v >> 24) & 0xff)};
  o.write(reinterpret_cast<const char *>(b), 4);
}
void write_u64(std::ofstream &o, uint64_t v) {
  write_u32(o, static_cast<uint32_t>(v & 0xffffffffu));
  write_u32(o, static_cast<uint32_t>(v >> 32));
}

bool read_u16(std::ifstream &in, uint16_t &v) {
  uint8_t b[2];
  if (!in.read(reinterpret_cast<char *>(b), 2)) return false;
  v = static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
  return true;
}
bool read_u32(std::ifstream &in, uint32_t &v) {
  uint8_t b[4];
  if (!in.read(reinterpret_cast<char *>(b), 4)) return false;
  v = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
      (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
  return true;
}
bool read_u64(std::ifstream &in, uint64_t &v) {
  uint32_t lo = 0, hi = 0;
  if (!read_u32(in, lo) || !read_u32(in, hi)) return false;
  v = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
  return true;
}

bool compress_chunk(uint8_t codec, int level, const uint8_t *in, size_t in_len,
                    std::vector<uint8_t> &out) {
  if (in_len == 0) {
    out.clear();
    return true;
  }
#if !defined(PS4) && !defined(MAX_HOST_TEST)
  if (codec == 2) {
    size_t bound = ZSTD_compressBound(in_len);
    out.resize(bound);
    size_t csz = ZSTD_compress(out.data(), bound, in, in_len, level);
    if (ZSTD_isError(csz)) return false;
    out.resize(csz);
    return true;
  }
#endif
  (void)codec;
  mz_ulong dst_len = mz_compressBound(static_cast<mz_ulong>(in_len));
  out.resize(dst_len);
  int mz_lvl = std::clamp(level, 1, 9);
  if (mz_compress2(out.data(), &dst_len, in, static_cast<mz_ulong>(in_len),
                   mz_lvl) != MZ_OK) {
    return false;
  }
  out.resize(dst_len);
  return true;
}

bool decompress_chunk(uint8_t codec, const uint8_t *in, size_t in_len,
                      size_t raw_len, std::vector<uint8_t> &out) {
  if (raw_len == 0) {
    out.clear();
    return true;
  }
  out.resize(raw_len);
#if !defined(PS4) && !defined(MAX_HOST_TEST)
  if (codec == 2) {
    size_t dsz = ZSTD_decompress(out.data(), raw_len, in, in_len);
    return !ZSTD_isError(dsz) && dsz == raw_len;
  }
#endif
  if (codec == 1) {
    mz_ulong dst_len = static_cast<mz_ulong>(raw_len);
    return mz_uncompress(out.data(), &dst_len, in,
                         static_cast<mz_ulong>(in_len)) == MZ_OK &&
           dst_len == raw_len;
  }
  return false;
}

struct JobArgs {
  bool is_compress = true;
  std::string src;
  std::string dst;
  int level = 3;
};

void *job_worker(void *arg) {
  auto *ja = static_cast<JobArgs *>(arg);
  std::string err;
  bool ok = false;
  if (ja->is_compress) {
    ok = compress_folder_sync(ja->src, ja->dst, ja->level, err);
  } else {
    ok = decompress_archive_sync(ja->src, ja->dst, err);
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st.active = false;
    g_st.mode = "idle";
    if (!ok) {
      g_st.last_error = err;
    }
  }
  delete ja;
  return nullptr;
}

} // namespace

bool compress_folder_sync(const std::string &src_dir,
                          const std::string &dest_file, int level,
                          std::string &err_out) {
  std::vector<std::pair<std::string, uint64_t>> files;
  uint64_t total_bytes = 0;
  collect_files(src_dir, "", files, total_bytes);
  if (files.empty()) {
    err_out = "No files found in " + src_dir;
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st.bytes_done = 0;
    g_st.bytes_total = total_bytes;
    g_st.bytes_out = 0;
    g_st.files_done = 0;
    g_st.files_total = static_cast<uint32_t>(files.size());
  }

  ensure_parent_dirs(dest_file);
  const std::string tmp_file = dest_file + ".tmp";
  std::ofstream ofs(tmp_file, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    err_out = "Cannot create " + tmp_file;
    return false;
  }

#if !defined(PS4) && !defined(MAX_HOST_TEST)
  const uint8_t codec = 2; // ZSTD
#else
  const uint8_t codec = 1; // miniz deflate
#endif
  ofs.write(kMagic, 8);
  ofs.write(reinterpret_cast<const char *>(&codec), 1);
  write_u32(ofs, static_cast<uint32_t>(files.size()));

  std::vector<uint8_t> in_buf(kChunkSize);
  std::vector<uint8_t> out_buf;

  for (const auto &f : files) {
    if (g_cancel.load(std::memory_order_acquire)) {
      ofs.close();
      ::unlink(tmp_file.c_str());
      err_out = "Cancelled";
      return false;
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_st.current_file = f.first;
    }
    write_u16(ofs, static_cast<uint16_t>(f.first.size()));
    ofs.write(f.first.data(), static_cast<std::streamsize>(f.first.size()));
    write_u64(ofs, f.second);

    std::ifstream ifs(src_dir + "/" + f.first, std::ios::binary);
    if (!ifs.is_open()) {
      ofs.close();
      ::unlink(tmp_file.c_str());
      err_out = "Failed reading " + f.first;
      return false;
    }
    uint64_t rem = f.second;
    while (rem > 0) {
      if (g_cancel.load(std::memory_order_acquire)) {
        ofs.close();
        ::unlink(tmp_file.c_str());
        err_out = "Cancelled";
        return false;
      }
      size_t take = static_cast<size_t>(std::min<uint64_t>(rem, kChunkSize));
      if (!ifs.read(reinterpret_cast<char *>(in_buf.data()),
                    static_cast<std::streamsize>(take))) {
        ofs.close();
        ::unlink(tmp_file.c_str());
        err_out = "Read error in " + f.first;
        return false;
      }
      if (!compress_chunk(codec, level, in_buf.data(), take, out_buf)) {
        ofs.close();
        ::unlink(tmp_file.c_str());
        err_out = "Compression failed in " + f.first;
        return false;
      }
      write_u32(ofs, static_cast<uint32_t>(take));
      write_u32(ofs, static_cast<uint32_t>(out_buf.size()));
      ofs.write(reinterpret_cast<const char *>(out_buf.data()),
                static_cast<std::streamsize>(out_buf.size()));
      rem -= take;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.bytes_done += take;
        g_st.bytes_out += out_buf.size() + 8;
      }
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_st.files_done++;
    }
  }

  ofs.flush();
  ofs.close();
  if (::rename(tmp_file.c_str(), dest_file.c_str()) != 0) {
    ::unlink(tmp_file.c_str());
    err_out = "Failed renaming output archive";
    return false;
  }
  return true;
}

bool decompress_archive_sync(const std::string &src_file,
                             const std::string &dest_dir,
                             std::string &err_out) {
  std::ifstream ifs(src_file, std::ios::binary);
  if (!ifs.is_open()) {
    err_out = "Cannot open " + src_file;
    return false;
  }
  char magic[8]{};
  uint8_t codec = 0;
  uint32_t file_count = 0;
  if (!ifs.read(magic, 8) || std::memcmp(magic, kMagic, 8) != 0 ||
      !ifs.read(reinterpret_cast<char *>(&codec), 1) ||
      !read_u32(ifs, file_count)) {
    err_out = "Invalid .maxz archive header";
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st.bytes_done = 0;
    g_st.bytes_total = 0;
    g_st.bytes_out = 0;
    g_st.files_done = 0;
    g_st.files_total = file_count;
  }

  std::vector<uint8_t> comp_buf;
  std::vector<uint8_t> raw_buf;

  for (uint32_t i = 0; i < file_count; i++) {
    if (g_cancel.load(std::memory_order_acquire)) {
      err_out = "Cancelled";
      return false;
    }
    uint16_t name_len = 0;
    uint64_t raw_size = 0;
    if (!read_u16(ifs, name_len) || name_len == 0 || name_len > 1024) {
      err_out = "Corrupt archive entry name";
      return false;
    }
    std::string rel(name_len, '\0');
    if (!ifs.read(rel.data(), name_len) || !read_u64(ifs, raw_size)) {
      err_out = "Corrupt archive entry metadata";
      return false;
    }
    if (rel.find("..") != std::string::npos || rel.front() == '/') {
      err_out = "Unsafe path inside archive";
      return false;
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_st.current_file = rel;
    }
    std::string out_path = dest_dir + "/" + rel;
    ensure_parent_dirs(out_path);
    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      err_out = "Cannot create " + out_path;
      return false;
    }
    uint64_t rem = raw_size;
    while (rem > 0) {
      uint32_t chunk_raw = 0, chunk_comp = 0;
      if (!read_u32(ifs, chunk_raw) || !read_u32(ifs, chunk_comp) ||
          chunk_comp > 64 * 1024 * 1024) {
        err_out = "Corrupt chunk header";
        return false;
      }
      comp_buf.resize(chunk_comp);
      if (chunk_comp > 0 &&
          !ifs.read(reinterpret_cast<char *>(comp_buf.data()), chunk_comp)) {
        err_out = "Truncated chunk data";
        return false;
      }
      if (!decompress_chunk(codec, comp_buf.data(), chunk_comp, chunk_raw,
                            raw_buf)) {
        err_out = "Decompression failed for " + rel;
        return false;
      }
      ofs.write(reinterpret_cast<const char *>(raw_buf.data()),
                static_cast<std::streamsize>(raw_buf.size()));
      rem -= chunk_raw;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        g_st.bytes_done += chunk_comp;
        g_st.bytes_out += chunk_raw;
      }
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_st.files_done++;
    }
  }
  return true;
}

std::vector<CompressScanItem> scan_targets(const std::string &root_dir) {
  std::vector<CompressScanItem> out;
  DIR *d = ::opendir(root_dir.c_str());
  if (!d) return out;
  struct dirent *ent = nullptr;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string nm(ent->d_name);
    if (nm == "." || nm == "..") continue;
    std::string full = root_dir + "/" + nm;
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      out.push_back({nm, full, 0, false});
    } else if (S_ISREG(st.st_mode) && nm.size() > 5 &&
               nm.substr(nm.size() - 5) == ".maxz") {
      out.push_back({nm, full, static_cast<uint64_t>(st.st_size), true});
    }
  }
  ::closedir(d);
  return out;
}

bool start_compress(const std::string &src_dir, const std::string &dest_file,
                    int level, std::string &err_out) {
  pthread_t old{};
  bool join_old = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_st.active) {
      err_out = "Compressor job already running";
      return false;
    }
    if (g_joinable) {
      old = g_th;
      g_joinable = false;
      join_old = true;
    }
  }
  if (join_old) ::pthread_join(old, nullptr);

  g_cancel.store(false, std::memory_order_release);
  auto *ja = new JobArgs{true, src_dir, dest_file, level};
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st = {};
    g_st.active = true;
    g_st.mode = "compress";
    g_st.source_path = src_dir;
    g_st.dest_path = dest_file;
    if (max::daemon::pthread_create_with_stack(&g_th, job_worker, ja) != 0) {
      g_st.active = false;
      g_st.mode = "idle";
      delete ja;
      err_out = "Failed to spawn compressor thread";
      return false;
    }
    g_joinable = true;
  }
  return true;
}

bool start_decompress(const std::string &src_file, const std::string &dest_dir,
                      std::string &err_out) {
  pthread_t old{};
  bool join_old = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_st.active) {
      err_out = "Compressor job already running";
      return false;
    }
    if (g_joinable) {
      old = g_th;
      g_joinable = false;
      join_old = true;
    }
  }
  if (join_old) ::pthread_join(old, nullptr);

  g_cancel.store(false, std::memory_order_release);
  auto *ja = new JobArgs{false, src_file, dest_dir, 3};
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st = {};
    g_st.active = true;
    g_st.mode = "decompress";
    g_st.source_path = src_file;
    g_st.dest_path = dest_dir;
    if (max::daemon::pthread_create_with_stack(&g_th, job_worker, ja) != 0) {
      g_st.active = false;
      g_st.mode = "idle";
      delete ja;
      err_out = "Failed to spawn decompressor thread";
      return false;
    }
    g_joinable = true;
  }
  return true;
}

void cancel() { g_cancel.store(true, std::memory_order_release); }

CompressorStatus status() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_st;
}

} // namespace max::daemon::compressor
