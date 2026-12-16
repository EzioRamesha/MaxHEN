/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Generic recursive copy / size helpers for daemon IPC (BREW_COPY_*).
 */

#include <max/platform.h>
#include <atomic>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

uint64_t calculate_total_size(const char *path) {
  long total = 0;
  DIR *dir = opendir(path);
  if (dir == NULL) {
    max_notify(false, "notify.fs.size_failed", path);
    return 0;
  }

  struct dirent *entry;
  char fullPath[1024];
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
      continue;

    snprintf(fullPath, sizeof(fullPath), "%s/%s", path, entry->d_name);
    struct stat st;
    if (stat(fullPath, &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode))
      total += static_cast<long>(calculate_total_size(fullPath));
    else if (S_ISREG(st.st_mode))
      total += st.st_size;
  }

  closedir(dir);
  return static_cast<uint64_t>(total);
}

bool copy_file(const char *source, const char *destination) {
  FILE *src = fopen(source, "rb");
  if (src == NULL) {
    max_notify(false, "notify.fs.copy_file", source);
    LOG_ERROR("copy_file failed for %s", source);
    return false;
  }

  static std::atomic<uint32_t> s_seq{0};
  const std::string tmp_path =
      std::string(destination) + ".maxtmp." +
      std::to_string(static_cast<long>(getpid())) + "." +
      std::to_string(s_seq.fetch_add(1, std::memory_order_relaxed));
  FILE *dest = fopen(tmp_path.c_str(), "wb");
  if (dest == NULL) {
    max_notify(false, "notify.fs.copy_file", destination);
    LOG_ERROR("copy_file failed for %s", destination);
    fclose(src);
    return false;
  }

  std::vector<char> buffer(65536);
  size_t bytes = 0;
  bool io_ok = true;
  while ((bytes = fread(buffer.data(), 1, buffer.size(), src)) > 0) {
    if (fwrite(buffer.data(), 1, bytes, dest) != bytes) {
      io_ok = false;
      break;
    }
  }
  if (ferror(src))
    io_ok = false;

  fclose(src);
  if (io_ok && (fflush(dest) != 0 || fsync(fileno(dest)) != 0))
    io_ok = false;
  if (fclose(dest) != 0)
    io_ok = false;
  if (io_ok && rename(tmp_path.c_str(), destination) != 0)
    io_ok = false;
  if (!io_ok)
    (void)unlink(tmp_path.c_str());
  return io_ok;
}

bool copy_recursive(const char *source, const char *destination) {
  DIR *dir = opendir(source);
  if (dir == NULL) {
    max_notify(false, "notify.fs.copy_recursive", source);
    return false;
  }

  mkdir(destination, 0777);

  struct dirent *entry;
  char srcPath[1024];
  char destPath[1024];
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
      continue;

    snprintf(srcPath, sizeof(srcPath), "%s/%s", source, entry->d_name);
    snprintf(destPath, sizeof(destPath), "%s/%s", destination, entry->d_name);

    struct stat st;
    if (stat(srcPath, &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      if (!copy_recursive(srcPath, destPath)) {
        closedir(dir);
        return false;
      }
    } else if (S_ISREG(st.st_mode)) {
      if (!copy_file(srcPath, destPath)) {
        max_notify(false, "notify.fs.copy_recursive", srcPath);
        closedir(dir);
        return false;
      }
    }
  }

  closedir(dir);
  return true;
}
