/* Copyright (C) 2026 MaxHEN
 *
 * Multi-format archive extraction & compression (ZIP, 7Z, RAR, TAR, TAR.GZ)
 * with multi-part volume support, password-protected RAR, and split output.
 */
#include "archive_manager.hpp"

#include "miniz.h"

extern "C" {
#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
}

#ifndef MAX_HOST_TEST
#define _UNIX 1
#include "dll.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::http {
namespace {

static bool arch_write_all_fd(int fd, const void *buf, size_t len) {
  const uint8_t *p = static_cast<const uint8_t *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::write(fd, p + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (w == 0)
      return false;
    off += static_cast<size_t>(w);
  }
  return true;
}

static void arch_mkdirs_for_parent(const std::string &file_path) {
  for (size_t i = 1; i < file_path.size(); ++i) {
    if (file_path[i] == '/')
      (void)::mkdir(file_path.substr(0, i).c_str(), 0777);
  }
}

static void arch_scan_size_recursive(const std::string &root, uint64_t &bytes,
                                     uint64_t &files) {
  struct stat st {};
  if (::lstat(root.c_str(), &st) != 0)
    return;
  if (S_ISREG(st.st_mode)) {
    bytes += static_cast<uint64_t>(st.st_size);
    ++files;
    return;
  }
  if (!S_ISDIR(st.st_mode))
    return;
  DIR *d = ::opendir(root.c_str());
  if (!d)
    return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    arch_scan_size_recursive(
        (root == "/" ? "/" : root + "/") + de->d_name, bytes, files);
  }
  ::closedir(d);
}

struct ArchiveProgAdapter {
  const ArchiveProgress *cb = nullptr;
  explicit operator bool() const { return cb != nullptr; }
  void set_totals(uint64_t tb, uint64_t ti) const {
    if (cb && cb->set_totals) cb->set_totals(tb, ti);
  }
  void add_progress(uint64_t db, uint64_t di) const {
    if (cb && cb->add_progress) cb->add_progress(db, di);
  }
  void set_current_file(const std::string &f) const {
    if (cb && cb->set_current_file) cb->set_current_file(f);
  }
  bool is_cancelled() const {
    return cb && cb->is_cancelled && cb->is_cancelled();
  }
};

std::string to_lower_str(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool file_exists_reg(const std::string &p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool is_safe_rel_entry(std::string &rel) {
  for (char &c : rel) {
    if (c == '\\')
      c = '/';
  }
  while (!rel.empty() && rel.front() == '/')
    rel.erase(rel.begin());
  if (rel.empty() || rel.find("..") != std::string::npos)
    return false;
  return true;
}

#ifndef MAX_HOST_TEST
uint64_t total_volumes_bytes(const std::vector<std::string> &vols) {
  uint64_t tot = 0;
  for (const auto &v : vols) {
    struct stat st {};
    if (::stat(v.c_str(), &st) == 0)
      tot += static_cast<uint64_t>(st.st_size);
  }
  return tot;
}
#endif

// ---- Multi-volume stream adapter for 7zip_sdk/C ----
struct MultiVolumeFile {
  FILE *fp = nullptr;
  uint64_t size = 0;
  uint64_t start_off = 0;
};

struct MultiVolumeLookStream {
  ILookInStream vt;
  std::vector<MultiVolumeFile> vols;
  uint64_t total_size = 0;
  uint64_t pos = 0;
  uint8_t buf[64 * 1024]{};
  size_t buf_pos = 0;
  size_t buf_len = 0;
};

SRes mv_look(ILookInStreamPtr pp, const void **buf, size_t *size) {
  auto *p = reinterpret_cast<MultiVolumeLookStream *>(
      const_cast<ILookInStream_ *>(pp));
  if (p->buf_pos < p->buf_len) {
    const size_t avail = p->buf_len - p->buf_pos;
    if (*size > avail)
      *size = avail;
    *buf = p->buf + p->buf_pos;
    return SZ_OK;
  }
  if (p->pos >= p->total_size) {
    *size = 0;
    *buf = p->buf;
    return SZ_OK;
  }
  size_t want = std::min(*size, sizeof(p->buf));
  if (want == 0)
    want = sizeof(p->buf);
  size_t got = 0;
  uint64_t cur = p->pos;
  for (auto &v : p->vols) {
    if (cur < v.start_off + v.size && cur >= v.start_off) {
      const uint64_t local_off = cur - v.start_off;
      const size_t can = static_cast<size_t>(
          std::min<uint64_t>(want - got, v.size - local_off));
      if (::fseeko(v.fp, static_cast<off_t>(local_off), SEEK_SET) != 0)
        return SZ_ERROR_READ;
      const size_t n = std::fread(p->buf + got, 1, can, v.fp);
      got += n;
      cur += n;
      if (got == want || n < can)
        break;
    }
  }
  p->buf_pos = 0;
  p->buf_len = got;
  *size = got;
  *buf = p->buf;
  return SZ_OK;
}

SRes mv_skip(ILookInStreamPtr pp, size_t offset) {
  auto *p = reinterpret_cast<MultiVolumeLookStream *>(
      const_cast<ILookInStream_ *>(pp));
  if (p->buf_pos + offset <= p->buf_len) {
    p->buf_pos += offset;
  } else {
    p->buf_pos = 0;
    p->buf_len = 0;
  }
  p->pos = std::min(p->total_size, p->pos + offset);
  return SZ_OK;
}

SRes mv_read(ILookInStreamPtr pp, void *buf, size_t *size) {
  const void *in = nullptr;
  SRes res = mv_look(pp, &in, size);
  if (res != SZ_OK)
    return res;
  if (*size > 0) {
    std::memcpy(buf, in, *size);
    res = mv_skip(pp, *size);
  }
  return res;
}

SRes mv_seek(ILookInStreamPtr pp, Int64 *pos, ESzSeek origin) {
  auto *p = reinterpret_cast<MultiVolumeLookStream *>(
      const_cast<ILookInStream_ *>(pp));
  Int64 target = *pos;
  if (origin == SZ_SEEK_CUR)
    target += static_cast<Int64>(p->pos);
  else if (origin == SZ_SEEK_END)
    target += static_cast<Int64>(p->total_size);
  if (target < 0)
    return SZ_ERROR_PARAM;
  p->pos = static_cast<uint64_t>(target);
  p->buf_pos = 0;
  p->buf_len = 0;
  *pos = target;
  return SZ_OK;
}

bool open_mv_stream(const std::vector<std::string> &vols,
                    MultiVolumeLookStream &out) {
  out.vt.Look = mv_look;
  out.vt.Skip = mv_skip;
  out.vt.Read = mv_read;
  out.vt.Seek = mv_seek;
  uint64_t off = 0;
  for (const auto &vp : vols) {
    struct stat st {};
    if (::stat(vp.c_str(), &st) != 0)
      return false;
    FILE *fp = std::fopen(vp.c_str(), "rb");
    if (!fp)
      return false;
    const uint64_t sz = static_cast<uint64_t>(st.st_size);
    out.vols.push_back({fp, sz, off});
    off += sz;
  }
  out.total_size = off;
  return !out.vols.empty();
}

void close_mv_stream(MultiVolumeLookStream &s) {
  for (auto &v : s.vols) {
    if (v.fp)
      std::fclose(v.fp);
  }
  s.vols.clear();
}

// ---- UTF-16LE -> UTF-8 helper for 7z filenames ----
std::string utf16_to_utf8(const UInt16 *src, size_t len) {
  std::string out;
  out.reserve(len);
  for (size_t i = 0; i < len && src[i] != 0; ++i) {
    uint32_t cp = src[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len &&
        src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
      cp = 0x10000 + (((cp - 0xD800) << 10) | (src[++i] - 0xDC00));
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

bool extract_7z(const ArchiveExtractRequest &req, int &out_files,
                std::string &err, ArchiveProgAdapter tq) {
  out_files = 0;
  const auto vols = collect_archive_volumes(req.archive_path);
  MultiVolumeLookStream mv{};
  if (!open_mv_stream(vols, mv)) {
    close_mv_stream(mv);
    err = "Cannot open 7z archive";
    return false;
  }

  CrcGenerateTable();
  ISzAlloc alloc_imp = {SzAlloc, SzFree};
  ISzAlloc alloc_tmp = {SzAllocTemp, SzFreeTemp};
  CSzArEx db;
  SzArEx_Init(&db);

  SRes res = SzArEx_Open(&db, &mv.vt, &alloc_imp, &alloc_tmp);
  if (res != SZ_OK) {
    SzArEx_Free(&db, &alloc_imp);
    close_mv_stream(mv);
    err = (res == SZ_ERROR_UNSUPPORTED)
              ? "Unsupported or encrypted 7z archive"
              : "Invalid 7z archive";
    return false;
  }

  (void)::mkdir(req.dest_dir.c_str(), 0777);
  if (tq) {
    uint64_t tot_b = 0;
    for (UInt32 i = 0; i < db.NumFiles; ++i) {
      if (!SzArEx_IsDir(&db, i))
        tot_b += SzArEx_GetFileSize(&db, i);
    }
    tq.set_totals(tot_b, db.NumFiles);
  }

  UInt32 block_index = 0xFFFFFFFFu;
  Byte *out_buf = nullptr;
  size_t out_buf_size = 0;
  std::vector<UInt16> name_u16;
  bool ok = true;

  for (UInt32 i = 0; i < db.NumFiles; ++i) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    const size_t nlen = SzArEx_GetFileNameUtf16(&db, i, nullptr);
    if (nlen > name_u16.size())
      name_u16.resize(nlen);
    SzArEx_GetFileNameUtf16(&db, i, name_u16.data());
    std::string rel = utf16_to_utf8(name_u16.data(), nlen);
    if (!is_safe_rel_entry(rel))
      continue;
    const std::string full =
        (req.dest_dir == "/" ? "/" : req.dest_dir + "/") + rel;

    if (SzArEx_IsDir(&db, i)) {
      arch_mkdirs_for_parent(full + "/x");
      (void)::mkdir(full.c_str(), 0777);
      if (tq)
        tq.add_progress(0, 1);
      continue;
    }

    if (tq)
      tq.set_current_file(rel);
    constexpr UInt64 kMax7zSolidBlockBytes = 256ULL * 1024ULL * 1024ULL;
    const UInt32 folder_idx = db.FileToFolder ? db.FileToFolder[i] : static_cast<UInt32>(-1);
    if (folder_idx != static_cast<UInt32>(-1) && folder_idx != block_index &&
        db.FolderToFile && db.UnpackPositions &&
        folder_idx < db.db.NumFolders) {
      const UInt64 folder_unpack_size =
          db.UnpackPositions[db.FolderToFile[static_cast<size_t>(folder_idx) + 1]] -
          db.UnpackPositions[db.FolderToFile[folder_idx]];
      if (folder_unpack_size > kMax7zSolidBlockBytes) {
        err = "7z solid block exceeds 256 MiB RAM limit: " + rel;
        ok = false;
        break;
      }
    }
    size_t offset = 0;
    size_t out_size_proc = 0;
    res = SzArEx_Extract(&db, &mv.vt, i, &block_index, &out_buf,
                         &out_buf_size, &offset, &out_size_proc, &alloc_imp,
                         &alloc_tmp);
    if (res != SZ_OK) {
      err = "7z extract failed: " + rel;
      ok = false;
      break;
    }
    arch_mkdirs_for_parent(full);
    const int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
      err = "Cannot create output file: " + rel;
      ok = false;
      break;
    }
    const bool w_ok = arch_write_all_fd(fd, out_buf + offset, out_size_proc);
    ::close(fd);
    if (!w_ok) {
      err = "Write failed: " + rel;
      ok = false;
      break;
    }
    if (tq)
      tq.add_progress(out_size_proc, 1);
    ++out_files;
  }

  ISzAlloc_Free(&alloc_imp, out_buf);
  SzArEx_Free(&db, &alloc_imp);
  close_mv_stream(mv);
  return ok;
}

#ifndef MAX_HOST_TEST
struct RarCbCtx {
  ArchiveProgAdapter tq{};
  std::string password;
};

int CALLBACK rar_callback(UINT msg, LPARAM user_data, LPARAM p1, LPARAM p2) {
  auto *ctx = reinterpret_cast<RarCbCtx *>(user_data);
  if (!ctx)
    return 1;
  if (ctx->tq && ctx->tq.is_cancelled())
    return -1;
  switch (msg) {
  case UCM_PROCESSDATA:
    if (ctx->tq && p2 > 0)
      ctx->tq.add_progress(static_cast<uint64_t>(p2), 0);
    return 1;
  case UCM_NEEDPASSWORD:
    if (!ctx->password.empty() && p1 && p2 > 0) {
      char *dst = reinterpret_cast<char *>(p1);
      const size_t max_c = static_cast<size_t>(p2) - 1;
      const size_t n = std::min(ctx->password.size(), max_c);
      std::memcpy(dst, ctx->password.data(), n);
      dst[n] = '\0';
      return 1;
    }
    return -1;
  case UCM_NEEDPASSWORDW:
    if (!ctx->password.empty() && p1 && p2 > 0) {
      wchar_t *dst = reinterpret_cast<wchar_t *>(p1);
      const size_t max_c = static_cast<size_t>(p2) - 1;
      size_t n = 0;
      for (size_t i = 0; i < ctx->password.size() && n < max_c; ++i)
        dst[n++] = static_cast<wchar_t>(
            static_cast<unsigned char>(ctx->password[i]));
      dst[n] = L'\0';
      return 1;
    }
    return -1;
  case UCM_CHANGEVOLUME:
    return (p2 == RAR_VOL_ASK) ? -1 : 1;
  default:
    return 1;
  }
}

bool extract_rar(const ArchiveExtractRequest &req, int &out_files,
                 std::string &err, ArchiveProgAdapter tq) {
  out_files = 0;
  const auto vols = collect_archive_volumes(req.archive_path);
  const uint64_t approx_total = total_volumes_bytes(vols);
  if (tq)
    tq.set_totals(approx_total, 0);

  RarCbCtx ctx{tq, req.password};
  RAROpenArchiveDataEx oad{};
  std::string arc_mut = req.archive_path;
  oad.ArcName = arc_mut.data();
  oad.OpenMode = RAR_OM_EXTRACT;
  oad.Callback = rar_callback;
  oad.UserData = reinterpret_cast<LPARAM>(&ctx);

  HANDLE h = RAROpenArchiveEx(&oad);
  if (!h || oad.OpenResult != ERAR_SUCCESS) {
    if (h)
      RARCloseArchive(h);
    err = (oad.OpenResult == ERAR_MISSING_PASSWORD ||
           oad.OpenResult == ERAR_BAD_PASSWORD)
              ? "RAR password required or incorrect"
              : "Cannot open RAR archive";
    return false;
  }
  if (!req.password.empty()) {
    std::string pw = req.password;
    RARSetPassword(h, pw.data());
  }

  arch_mkdirs_for_parent(req.dest_dir + "/x");
  (void)::mkdir(req.dest_dir.c_str(), 0777);
  std::string dest_mut = req.dest_dir;
  auto hdr = std::make_unique<RARHeaderDataEx>();
  int rc = ERAR_SUCCESS;
  bool ok = true;

  while ((rc = RARReadHeaderEx(h, hdr.get())) == ERAR_SUCCESS) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    std::string rel(hdr->FileName);
    if (!is_safe_rel_entry(rel)) {
      rc = RARProcessFile(h, RAR_SKIP, nullptr, nullptr);
      if (rc != ERAR_SUCCESS)
        break;
      continue;
    }
    if ((hdr->Flags & RHDF_DIRECTORY) == 0 && tq)
      tq.set_current_file(rel);
    rc = RARProcessFile(h, RAR_EXTRACT, dest_mut.data(), nullptr);
    if (rc != ERAR_SUCCESS) {
      if (rc == ERAR_MISSING_PASSWORD || rc == ERAR_BAD_PASSWORD)
        err = "RAR password required or incorrect";
      else if (tq && tq.is_cancelled())
        err = "Cancelled";
      else
        err = "RAR extract failed (" + std::to_string(rc) + "): " + rel;
      ok = false;
      break;
    }
    if ((hdr->Flags & RHDF_DIRECTORY) == 0) {
      ++out_files;
      if (tq)
        tq.add_progress(0, 1);
    }
  }

  if (ok && rc != ERAR_END_ARCHIVE && rc != ERAR_SUCCESS) {
    err = (rc == ERAR_MISSING_PASSWORD || rc == ERAR_BAD_PASSWORD)
              ? "RAR password required or incorrect"
              : ("RAR read failed (" + std::to_string(rc) + ")");
    ok = false;
  }
  RARCloseArchive(h);
  return ok;
}
#endif

// ---- TAR helpers ----
bool parse_tar_octal(const uint8_t *p, size_t n, uint64_t &out) {
  out = 0;
  size_t i = 0;
  while (i < n && (p[i] == ' ' || p[i] == '\0'))
    ++i;
  for (; i < n && p[i] != ' ' && p[i] != '\0'; ++i) {
    if (p[i] < '0' || p[i] > '7')
      return false;
    out = (out << 3) | static_cast<uint64_t>(p[i] - '0');
  }
  return true;
}

bool extract_tar_file(const std::string &tar_path, const std::string &dest_dir,
                      int &out_files, std::string &err, ArchiveProgAdapter tq) {
  out_files = 0;
  struct stat st {};
  if (::stat(tar_path.c_str(), &st) != 0) {
    err = "Cannot open TAR archive";
    return false;
  }
  FILE *fp = std::fopen(tar_path.c_str(), "rb");
  if (!fp) {
    err = "Cannot open TAR archive";
    return false;
  }
  (void)::mkdir(dest_dir.c_str(), 0777);
  if (tq)
    tq.set_totals(static_cast<uint64_t>(st.st_size), 0);

  uint8_t hdr[512]{};
  uint8_t buf[64 * 1024]{};
  bool ok = true;
  while (std::fread(hdr, 1, 512, fp) == 512) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    bool all_zero = true;
    for (uint8_t b : hdr) {
      if (b != 0) {
        all_zero = false;
        break;
      }
    }
    if (all_zero)
      break;

    char name_raw[101]{};
    char prefix_raw[156]{};
    std::memcpy(name_raw, hdr, 100);
    std::memcpy(prefix_raw, hdr + 345, 155);
    std::string rel = prefix_raw[0]
                          ? (std::string(prefix_raw) + "/" + name_raw)
                          : std::string(name_raw);
    uint64_t fsize = 0;
    (void)parse_tar_octal(hdr + 124, 12, fsize);
    const char typeflag = static_cast<char>(hdr[156]);
    const uint64_t pad = (512 - (fsize % 512)) % 512;

    if (!is_safe_rel_entry(rel) ||
        (typeflag != '0' && typeflag != '\0' && typeflag != '5')) {
      (void)::fseeko(fp, static_cast<off_t>(fsize + pad), SEEK_CUR);
      continue;
    }

    const std::string full =
        (dest_dir == "/" ? "/" : dest_dir + "/") + rel;
    if (typeflag == '5') {
      arch_mkdirs_for_parent(full + "/x");
      (void)::mkdir(full.c_str(), 0777);
      (void)::fseeko(fp, static_cast<off_t>(fsize + pad), SEEK_CUR);
      continue;
    }

    if (tq)
      tq.set_current_file(rel);
    arch_mkdirs_for_parent(full);
    const int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
      err = "Cannot create file: " + rel;
      ok = false;
      break;
    }
    uint64_t rem = fsize;
    while (rem > 0) {
      if (tq && tq.is_cancelled()) {
        err = "Cancelled";
        ok = false;
        break;
      }
      const size_t chunk =
          static_cast<size_t>(std::min<uint64_t>(rem, sizeof(buf)));
      const size_t got = std::fread(buf, 1, chunk, fp);
      if (got != chunk || !arch_write_all_fd(fd, buf, got)) {
        err = "TAR extract failed: " + rel;
        ok = false;
        break;
      }
      rem -= got;
      if (tq)
        tq.add_progress(got, 0);
    }
    ::close(fd);
    if (!ok)
      break;
    if (pad > 0)
      (void)::fseeko(fp, static_cast<off_t>(pad), SEEK_CUR);
    ++out_files;
    if (tq)
      tq.add_progress(0, 1);
  }
  std::fclose(fp);
  return ok;
}

bool gunzip_to_file(const std::string &gz_path, const std::string &out_path,
                    std::string &err, ArchiveProgAdapter tq) {
  FILE *in = std::fopen(gz_path.c_str(), "rb");
  if (!in) {
    err = "Cannot open .gz file";
    return false;
  }
  uint8_t hdr[10]{};
  if (std::fread(hdr, 1, 10, in) != 10 || hdr[0] != 0x1f || hdr[1] != 0x8b ||
      hdr[2] != 8) {
    std::fclose(in);
    err = "Invalid gzip header";
    return false;
  }
  const uint8_t flg = hdr[3];
  if (flg & 0x04) {
    uint8_t xl[2]{};
    if (std::fread(xl, 1, 2, in) == 2)
      (void)::fseeko(in, xl[0] | (xl[1] << 8), SEEK_CUR);
  }
  if (flg & 0x08) {
    int c;
    while ((c = std::fgetc(in)) != EOF && c != 0) {}
  }
  if (flg & 0x10) {
    int c;
    while ((c = std::fgetc(in)) != EOF && c != 0) {}
  }
  if (flg & 0x02) {
    (void)::fseeko(in, 2, SEEK_CUR);
  }

  const int out_fd =
      ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    std::fclose(in);
    err = "Cannot create temp file";
    return false;
  }

  mz_stream zs{};
  if (mz_inflateInit2(&zs, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
    ::close(out_fd);
    std::fclose(in);
    err = "inflateInit failed";
    return false;
  }

  std::vector<uint8_t> inbuf(64 * 1024);
  std::vector<uint8_t> outbuf(64 * 1024);
  bool ok = true;
  int rc = MZ_OK;
  while (rc != MZ_STREAM_END) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    if (zs.avail_in == 0) {
      const size_t n = std::fread(inbuf.data(), 1, inbuf.size(), in);
      if (n == 0)
        break;
      zs.next_in = inbuf.data();
      zs.avail_in = static_cast<unsigned int>(n);
    }
    zs.next_out = outbuf.data();
    zs.avail_out = static_cast<unsigned int>(outbuf.size());
    rc = mz_inflate(&zs, MZ_NO_FLUSH);
    const size_t have = outbuf.size() - zs.avail_out;
    if (have > 0 && !arch_write_all_fd(out_fd, outbuf.data(), have)) {
      err = "Write failed during gunzip";
      ok = false;
      break;
    }
    if (rc != MZ_OK && rc != MZ_STREAM_END) {
      err = "Corrupt gzip stream";
      ok = false;
      break;
    }
  }
  mz_inflateEnd(&zs);
  ::close(out_fd);
  std::fclose(in);
  return ok;
}

bool concat_volumes_to_temp(const std::vector<std::string> &vols,
                            const std::string &tmp_path, std::string &err,
                            ArchiveProgAdapter tq) {
  const int out_fd =
      ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    err = "Cannot create temp volume merge file";
    return false;
  }
  uint8_t buf[64 * 1024]{};
  bool ok = true;
  for (const auto &vp : vols) {
    FILE *fp = std::fopen(vp.c_str(), "rb");
    if (!fp) {
      err = "Cannot open volume: " + vp;
      ok = false;
      break;
    }
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
      if (tq && tq.is_cancelled()) {
        err = "Cancelled";
        ok = false;
        break;
      }
      if (!arch_write_all_fd(out_fd, buf, n)) {
        err = "Write failed merging volumes";
        ok = false;
        break;
      }
    }
    std::fclose(fp);
    if (!ok)
      break;
  }
  ::close(out_fd);
  if (!ok)
    (void)::unlink(tmp_path.c_str());
  return ok;
}

bool extract_zip_single(const std::string &zip_path, const std::string &dest_dir,
                        int &out_files, std::string &err, ArchiveProgAdapter tq) {
  out_files = 0;
  mz_zip_archive za{};
  if (!mz_zip_reader_init_file(&za, zip_path.c_str(), 0)) {
    err = "Cannot open ZIP archive";
    return false;
  }
  (void)::mkdir(dest_dir.c_str(), 0777);
  const mz_uint num = mz_zip_reader_get_num_files(&za);
  if (tq) {
    uint64_t tot_b = 0;
    for (mz_uint i = 0; i < num; ++i) {
      mz_zip_archive_file_stat st{};
      if (mz_zip_reader_file_stat(&za, i, &st) &&
          !mz_zip_reader_is_file_a_directory(&za, i))
        tot_b += st.m_uncomp_size;
    }
    tq.set_totals(tot_b, num);
  }
  bool ok = true;
  for (mz_uint i = 0; i < num; ++i) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&za, i, &st))
      continue;
    std::string rel = st.m_filename;
    if (!is_safe_rel_entry(rel))
      continue;
    const std::string full =
        (dest_dir == "/" ? "/" : dest_dir + "/") + rel;
    if (mz_zip_reader_is_file_a_directory(&za, i)) {
      arch_mkdirs_for_parent(full + "/x");
      (void)::mkdir(full.c_str(), 0777);
      if (tq)
        tq.add_progress(0, 1);
      continue;
    }
    if (tq)
      tq.set_current_file(rel);
    arch_mkdirs_for_parent(full);
    struct ZipExtractCtx {
      int fd = -1;
      const ArchiveProgAdapter *tq = nullptr;
      bool write_err = false;
      bool cancelled = false;
    };
    ZipExtractCtx ctx{};
    ctx.fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    ctx.tq = &tq;
    if (ctx.fd < 0) {
      err = "Failed creating output file: " + rel;
      ok = false;
      break;
    }
    auto zip_cb = [](void *opaque, mz_uint64 /*file_ofs*/, const void *pBuf,
                     size_t n) -> size_t {
      auto *c = static_cast<ZipExtractCtx *>(opaque);
      if (c->tq && *c->tq && c->tq->is_cancelled()) {
        c->cancelled = true;
        return 0;
      }
      const uint8_t *ptr = static_cast<const uint8_t *>(pBuf);
      size_t left = n;
      while (left > 0) {
        const ssize_t w = ::write(c->fd, ptr, left);
        if (w <= 0) {
          if (w < 0 && errno == EINTR)
            continue;
          c->write_err = true;
          return 0;
        }
        ptr += static_cast<size_t>(w);
        left -= static_cast<size_t>(w);
      }
      if (c->tq && *c->tq && n > 0)
        c->tq->add_progress(static_cast<uint64_t>(n), 0);
      return n;
    };
    const mz_bool xok = mz_zip_reader_extract_to_callback(&za, i, +zip_cb, &ctx, 0);
    ::close(ctx.fd);
    if (!xok) {
      (void)::unlink(full.c_str());
      if (ctx.cancelled)
        err = "Cancelled";
      else if (ctx.write_err)
        err = "Write failed: " + rel;
      else
        err = "Extract failed (encrypted or corrupt): " + rel;
      ok = false;
      break;
    }
    if (tq)
      tq.add_progress(0, 1);
    ++out_files;
  }
  mz_zip_reader_end(&za);
  return ok;
}

// ---- Compress helpers ----
void write_tar_header(uint8_t hdr[512], const std::string &rel, uint64_t size,
                      bool is_dir) {
  std::memset(hdr, 0, 512);
  const size_t nlen = std::min<size_t>(rel.size(), 99);
  std::memcpy(hdr, rel.data(), nlen);
  std::snprintf(reinterpret_cast<char *>(hdr + 100), 8, "%07o",
                is_dir ? 0755u : 0644u);
  std::snprintf(reinterpret_cast<char *>(hdr + 108), 8, "%07o", 0u);
  std::snprintf(reinterpret_cast<char *>(hdr + 116), 8, "%07o", 0u);
  std::snprintf(reinterpret_cast<char *>(hdr + 124), 12, "%011llo",
                static_cast<unsigned long long>(is_dir ? 0ULL : size));
  std::snprintf(reinterpret_cast<char *>(hdr + 136), 12, "%011llo", 0ULL);
  std::memset(hdr + 148, ' ', 8);
  hdr[156] = is_dir ? '5' : '0';
  std::memcpy(hdr + 257, "ustar", 6);
  std::memcpy(hdr + 263, "00", 2);
  unsigned sum = 0;
  for (int i = 0; i < 512; ++i)
    sum += hdr[i];
  std::snprintf(reinterpret_cast<char *>(hdr + 148), 7, "%06o", sum);
  hdr[155] = ' ';
}

bool tar_add_recursive(int out_fd, const std::string &src,
                       const std::string &rel_base, ArchiveProgAdapter tq) {
  if (tq && tq.is_cancelled())
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    uint8_t hdr[512]{};
    write_tar_header(hdr, rel_base + "/", 0, true);
    if (!arch_write_all_fd(out_fd, hdr, 512))
      return false;
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      if (!tar_add_recursive(out_fd, src + "/" + de->d_name,
                             rel_base + "/" + de->d_name, tq)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  if (!S_ISREG(st.st_mode))
    return true;
  if (tq)
    tq.set_current_file(rel_base);
  const uint64_t fsize = static_cast<uint64_t>(st.st_size);
  uint8_t hdr[512]{};
  write_tar_header(hdr, rel_base, fsize, false);
  if (!arch_write_all_fd(out_fd, hdr, 512))
    return false;
  FILE *fp = std::fopen(src.c_str(), "rb");
  if (!fp)
    return false;
  std::vector<uint8_t> buf(64 * 1024);
  size_t n = 0;
  bool ok = true;
  while ((n = std::fread(buf.data(), 1, buf.size(), fp)) > 0) {
    if (tq && tq.is_cancelled()) {
      ok = false;
      break;
    }
    if (!arch_write_all_fd(out_fd, buf.data(), n)) {
      ok = false;
      break;
    }
    if (tq)
      tq.add_progress(n, 0);
  }
  std::fclose(fp);
  if (!ok)
    return false;
  const uint64_t pad = (512 - (fsize % 512)) % 512;
  if (pad > 0) {
    uint8_t zeros[512]{};
    if (!arch_write_all_fd(out_fd, zeros, static_cast<size_t>(pad)))
      return false;
  }
  if (tq)
    tq.add_progress(0, 1);
  return true;
}

bool gzip_file(const std::string &in_path, const std::string &gz_path,
               std::string &err, ArchiveProgAdapter tq) {
  FILE *in = std::fopen(in_path.c_str(), "rb");
  if (!in) {
    err = "Cannot open TAR for gzip";
    return false;
  }
  const int out_fd = ::open(gz_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    std::fclose(in);
    err = "Cannot create .tar.gz";
    return false;
  }
  const uint8_t gz_hdr[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
  if (!arch_write_all_fd(out_fd, gz_hdr, 10)) {
    ::close(out_fd);
    std::fclose(in);
    err = "Write failed";
    return false;
  }
  mz_stream zs{};
  if (mz_deflateInit2(&zs, MZ_DEFAULT_COMPRESSION, MZ_DEFLATED,
                      -MZ_DEFAULT_WINDOW_BITS, 8, MZ_DEFAULT_STRATEGY) != MZ_OK) {
    ::close(out_fd);
    std::fclose(in);
    err = "deflateInit failed";
    return false;
  }
  std::vector<uint8_t> inbuf(64 * 1024);
  std::vector<uint8_t> outbuf(64 * 1024);
  mz_ulong crc = MZ_CRC32_INIT;
  uint32_t isize = 0;
  bool ok = true;
  int flush = MZ_NO_FLUSH;
  while (flush != MZ_FINISH) {
    if (tq && tq.is_cancelled()) {
      err = "Cancelled";
      ok = false;
      break;
    }
    const size_t n = std::fread(inbuf.data(), 1, inbuf.size(), in);
    flush = (n == 0) ? MZ_FINISH : MZ_NO_FLUSH;
    if (n > 0) {
      crc = mz_crc32(crc, inbuf.data(), n);
      isize += static_cast<uint32_t>(n);
    }
    zs.next_in = inbuf.data();
    zs.avail_in = static_cast<unsigned int>(n);
    do {
      zs.next_out = outbuf.data();
      zs.avail_out = static_cast<unsigned int>(outbuf.size());
      const int rc = mz_deflate(&zs, flush);
      if (rc == MZ_STREAM_ERROR) {
        err = "gzip deflate error";
        ok = false;
        break;
      }
      const size_t have = outbuf.size() - zs.avail_out;
      if (have > 0 && !arch_write_all_fd(out_fd, outbuf.data(), have)) {
        err = "Write failed";
        ok = false;
        break;
      }
    } while (zs.avail_out == 0);
    if (!ok)
      break;
  }
  mz_deflateEnd(&zs);
  if (ok) {
    uint8_t trailer[8]{};
    trailer[0] = static_cast<uint8_t>(crc & 0xff);
    trailer[1] = static_cast<uint8_t>((crc >> 8) & 0xff);
    trailer[2] = static_cast<uint8_t>((crc >> 16) & 0xff);
    trailer[3] = static_cast<uint8_t>((crc >> 24) & 0xff);
    trailer[4] = static_cast<uint8_t>(isize & 0xff);
    trailer[5] = static_cast<uint8_t>((isize >> 8) & 0xff);
    trailer[6] = static_cast<uint8_t>((isize >> 16) & 0xff);
    trailer[7] = static_cast<uint8_t>((isize >> 24) & 0xff);
    if (!arch_write_all_fd(out_fd, trailer, 8)) {
      err = "Write failed";
      ok = false;
    }
  }
  ::close(out_fd);
  std::fclose(in);
  return ok;
}

bool zip_add_recursive_ex(mz_zip_archive &za, const std::string &src,
                          const std::string &rel_base, ArchiveProgAdapter tq) {
  if (tq && tq.is_cancelled())
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      if (!zip_add_recursive_ex(za, src + "/" + de->d_name,
                                rel_base + "/" + de->d_name, tq)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  if (!S_ISREG(st.st_mode))
    return true;
  if (tq)
    tq.set_current_file(rel_base);
  if (!mz_zip_writer_add_file(&za, rel_base.c_str(), src.c_str(), nullptr, 0,
                              MZ_DEFAULT_COMPRESSION))
    return false;
  if (tq)
    tq.add_progress(static_cast<uint64_t>(st.st_size), 1);
  return true;
}

bool split_output_file(const std::string &single_path, uint64_t split_bytes,
                       std::string &err) {
  if (split_bytes == 0)
    return true;
  struct stat st {};
  if (::stat(single_path.c_str(), &st) != 0) {
    err = "Cannot stat archive for splitting";
    return false;
  }
  if (static_cast<uint64_t>(st.st_size) <= split_bytes)
    return true;
  FILE *in = std::fopen(single_path.c_str(), "rb");
  if (!in) {
    err = "Cannot open archive for splitting";
    return false;
  }
  uint8_t buf[64 * 1024]{};
  int part = 1;
  bool ok = true;
  while (true) {
    char pbuf[16]{};
    std::snprintf(pbuf, sizeof(pbuf), ".%03d", part++);
    const std::string part_path = single_path + pbuf;
    const int fd =
        ::open(part_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
      err = "Cannot create split part";
      ok = false;
      break;
    }
    uint64_t rem = split_bytes;
    bool eof = false;
    while (rem > 0) {
      const size_t want =
          static_cast<size_t>(std::min<uint64_t>(rem, sizeof(buf)));
      const size_t n = std::fread(buf, 1, want, in);
      if (n == 0) {
        eof = true;
        break;
      }
      if (!arch_write_all_fd(fd, buf, n)) {
        err = "Split write failed";
        ok = false;
        break;
      }
      rem -= n;
    }
    ::close(fd);
    if (!ok || eof)
      break;
  }
  std::fclose(in);
  if (ok)
    (void)::unlink(single_path.c_str());
  return ok;
}

} // namespace

bool is_supported_archive_path(const std::string &path) {
  return ends_with_ci(path, ".zip") || ends_with_ci(path, ".7z") ||
         ends_with_ci(path, ".rar") || ends_with_ci(path, ".tar") ||
         ends_with_ci(path, ".tar.gz") || ends_with_ci(path, ".tgz") ||
         ends_with_ci(path, ".001");
}

std::vector<std::string> collect_archive_volumes(const std::string &path) {
  std::vector<std::string> out;
  const std::string low = to_lower_str(path);

  // Case 1: .part1.rar / .part01.rar / .part001.rar
  const size_t pr = low.rfind(".part");
  if (pr != std::string::npos && ends_with_ci(low, ".rar")) {
    const size_t num_start = pr + 5;
    const size_t dot_rar = low.size() - 4;
    if (dot_rar > num_start) {
      bool all_digits = true;
      for (size_t i = num_start; i < dot_rar; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(low[i]))) {
          all_digits = false;
          break;
        }
      }
      if (all_digits) {
        const size_t width = dot_rar - num_start;
        const std::string prefix = path.substr(0, num_start);
        const std::string suffix = path.substr(dot_rar);
        for (int idx = 1; idx < 1000; ++idx) {
          char nb[16]{};
          std::snprintf(nb, sizeof(nb), "%0*d", static_cast<int>(width), idx);
          const std::string cand = prefix + nb + suffix;
          if (!file_exists_reg(cand))
            break;
          out.push_back(cand);
        }
        if (!out.empty())
          return out;
      }
    }
  }

  // Case 2: .001, .002, ...
  if (ends_with_ci(low, ".001")) {
    const std::string prefix = path.substr(0, path.size() - 3);
    for (int idx = 1; idx < 1000; ++idx) {
      char nb[16]{};
      std::snprintf(nb, sizeof(nb), "%03d", idx);
      const std::string cand = prefix + nb;
      if (!file_exists_reg(cand))
        break;
      out.push_back(cand);
    }
    if (!out.empty())
      return out;
  }

  // Case 3: legacy .rar + .r00, .r01, ...
  if (ends_with_ci(low, ".rar")) {
    out.push_back(path);
    const std::string prefix = path.substr(0, path.size() - 4);
    for (int idx = 0; idx < 1000; ++idx) {
      char nb[16]{};
      std::snprintf(nb, sizeof(nb), ".r%02d", idx);
      std::string cand = prefix + nb;
      if (!file_exists_reg(cand)) {
        std::snprintf(nb, sizeof(nb), ".R%02d", idx);
        cand = prefix + nb;
        if (!file_exists_reg(cand))
          break;
      }
      out.push_back(cand);
    }
    return out;
  }

  out.push_back(path);
  return out;
}

bool extract_archive_any(const ArchiveExtractRequest &req, int &out_files,
                         std::string &err, const ArchiveProgress &progress) {
  ArchiveProgAdapter tq{&progress};
  out_files = 0;
  const std::string low = to_lower_str(req.archive_path);
  bool ok = false;

  if (ends_with_ci(low, ".rar")) {
#ifndef MAX_HOST_TEST
    ok = extract_rar(req, out_files, err, tq);
#else
    err = "RAR extraction unavailable in host test build";
    ok = false;
#endif
  } else if (ends_with_ci(low, ".7z") || ends_with_ci(low, ".7z.001")) {
    ok = extract_7z(req, out_files, err, tq);
  } else if (ends_with_ci(low, ".zip.001")) {
    (void)::mkdir(req.dest_dir.c_str(), 0777);
    const auto vols = collect_archive_volumes(req.archive_path);
    const std::string tmp_zip = req.dest_dir + "/.maxhen_merge.tmp.zip";
    if (concat_volumes_to_temp(vols, tmp_zip, err, tq)) {
      ok = extract_zip_single(tmp_zip, req.dest_dir, out_files, err, tq);
      (void)::unlink(tmp_zip.c_str());
    }
  } else if (ends_with_ci(low, ".zip")) {
    ok = extract_zip_single(req.archive_path, req.dest_dir, out_files, err, tq);
  } else if (ends_with_ci(low, ".tar.gz") || ends_with_ci(low, ".tgz")) {
    (void)::mkdir(req.dest_dir.c_str(), 0777);
    const std::string tmp_tar = req.dest_dir + "/.maxhen_extract.tmp.tar";
    if (gunzip_to_file(req.archive_path, tmp_tar, err, tq)) {
      ok = extract_tar_file(tmp_tar, req.dest_dir, out_files, err, tq);
      (void)::unlink(tmp_tar.c_str());
    }
  } else if (ends_with_ci(low, ".tar")) {
    ok = extract_tar_file(req.archive_path, req.dest_dir, out_files, err, tq);
  } else {
    err = "Unsupported archive format";
    ok = false;
  }

  if (ok && req.delete_after) {
    const auto vols = collect_archive_volumes(req.archive_path);
    for (const auto &vp : vols)
      (void)::unlink(vp.c_str());
  }
  return ok;
}

bool compress_archive_any(const ArchiveCompressRequest &req, std::string &err,
                          const ArchiveProgress &progress) {
  ArchiveProgAdapter tq{&progress};
  const size_t sl = req.src_path.find_last_of('/');
  const std::string base =
      (sl == std::string::npos) ? "archive" : req.src_path.substr(sl + 1);
  if (tq) {
    uint64_t tot_b = 0, tot_f = 0;
    arch_scan_size_recursive(req.src_path, tot_b, tot_f);
    tq.set_totals(tot_b, tot_f);
  }

  const std::string low = to_lower_str(req.dest_path);
  bool ok = false;
  if (ends_with_ci(low, ".tar.gz") || ends_with_ci(low, ".tgz")) {
    const std::string tmp_tar = req.dest_path + ".tmp.tar";
    const int fd =
        ::open(tmp_tar.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
      err = "Cannot create temp TAR";
      return false;
    }
    ok = tar_add_recursive(fd, req.src_path, base, tq);
    if (ok) {
      uint8_t eof[1024]{};
      ok = arch_write_all_fd(fd, eof, sizeof(eof));
    }
    ::close(fd);
    if (ok) {
      ok = gzip_file(tmp_tar, req.dest_path, err, tq);
    } else if (err.empty()) {
      err = "TAR creation failed";
    }
    (void)::unlink(tmp_tar.c_str());
  } else if (ends_with_ci(low, ".tar")) {
    const int fd =
        ::open(req.dest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
      err = "Cannot create TAR";
      return false;
    }
    ok = tar_add_recursive(fd, req.src_path, base, tq);
    if (ok) {
      uint8_t eof[1024]{};
      ok = arch_write_all_fd(fd, eof, sizeof(eof));
    }
    ::close(fd);
    if (!ok && err.empty())
      err = "TAR creation failed";
  } else {
    mz_zip_archive za{};
    if (!mz_zip_writer_init_file(&za, req.dest_path.c_str(), 0)) {
      err = "Cannot create ZIP";
      return false;
    }
    ok = zip_add_recursive_ex(za, req.src_path, base, tq);
    if (!mz_zip_writer_finalize_archive(&za))
      ok = false;
    mz_zip_writer_end(&za);
    if (!ok) {
      (void)::unlink(req.dest_path.c_str());
      err = (tq && tq.is_cancelled()) ? "Cancelled" : "ZIP creation failed";
    }
  }

  if (ok && req.split_bytes > 0)
    ok = split_output_file(req.dest_path, req.split_bytes, err);
  return ok;
}

bool ends_with_ci(const std::string &s, const char *suffix) {
  const size_t n = std::strlen(suffix);
  if (s.size() < n)
    return false;
  const size_t off = s.size() - n;
  for (size_t i = 0; i < n; ++i) {
    if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
        std::tolower(static_cast<unsigned char>(suffix[i])))
      return false;
  }
  return true;
}

bool extract_zip_flat_by_ext(
    const std::string &zip_path, const std::string &dest_dir,
    const std::vector<const char *> &exts, int &out_files, std::string &err,
    const std::function<void(int pct, int extracted)> &on_progress) {
  out_files = 0;
  mz_zip_archive za{};
  if (!mz_zip_reader_init_file(&za, zip_path.c_str(), 0)) {
    err = "Cannot open ZIP archive";
    return false;
  }
  arch_mkdirs_for_parent(dest_dir + "/x");
  (void)::mkdir(dest_dir.c_str(), 0777);
  const mz_uint num = mz_zip_reader_get_num_files(&za);
  for (mz_uint i = 0; i < num; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&za, i, &st) ||
        mz_zip_reader_is_file_a_directory(&za, i))
      continue;
    std::string rel(st.m_filename);
    const size_t sl = rel.find_last_of("/\\");
    const std::string base =
        (sl == std::string::npos) ? rel : rel.substr(sl + 1);
    if (base.empty() || base[0] == '.' || base.find("..") != std::string::npos ||
        base.find('/') != std::string::npos ||
        base.find('\\') != std::string::npos)
      continue;
    bool keep = false;
    for (const char *ext : exts) {
      if (ends_with_ci(base, ext)) {
        keep = true;
        break;
      }
    }
    if (!keep)
      continue;
    const std::string dst = dest_dir + "/" + base;
    if (mz_zip_reader_extract_to_file(&za, i, dst.c_str(), 0))
      ++out_files;
    if (on_progress && num > 0 && (i % 64 == 0 || i + 1 == num)) {
      const int pct =
          50 + static_cast<int>((static_cast<uint64_t>(i + 1) * 50u) / num);
      on_progress(pct, out_files);
    }
  }
  mz_zip_reader_end(&za);
  return true;
}


bool stream_tar_to_fd(const std::vector<std::string> &paths, int out_fd) {
  auto write_tar_hdr = [](int fd, const std::string &name, uint64_t sz,
                          char typeflag, mode_t mode) -> bool {
    uint8_t h[512]{};
    std::string short_name = name;
    if (short_name.size() > 99) {
      const std::string pax_kv = "path=" + name + "\n";
      const std::string rec =
          std::to_string(pax_kv.size() + 3 +
                         std::to_string(pax_kv.size()).size()) +
          " " + pax_kv;
      uint8_t ph[512]{};
      std::snprintf(
          reinterpret_cast<char *>(ph), 100, "PaxHeader/%s",
          short_name.substr(short_name.size() > 80 ? short_name.size() - 80 : 0)
              .c_str());
      std::snprintf(reinterpret_cast<char *>(ph + 100), 8, "%07o", 0644);
      std::snprintf(reinterpret_cast<char *>(ph + 108), 8, "%07o", 0);
      std::snprintf(reinterpret_cast<char *>(ph + 116), 8, "%07o", 0);
      std::snprintf(reinterpret_cast<char *>(ph + 124), 12, "%011llo",
                    static_cast<unsigned long long>(rec.size()));
      ph[156] = 'x';
      std::memcpy(ph + 257, "ustar", 6);
      ph[263] = '0';
      ph[264] = '0';
      std::memset(ph + 148, ' ', 8);
      unsigned psum = 0;
      for (uint8_t b : ph)
        psum += b;
      std::snprintf(reinterpret_cast<char *>(ph + 148), 8, "%06o ", psum);
      if (!arch_write_all_fd(fd, ph, 512) ||
          !arch_write_all_fd(fd, rec.data(), rec.size()))
        return false;
      const size_t ppad = (512 - (rec.size() % 512)) % 512;
      if (ppad > 0) {
        uint8_t pz[512]{};
        if (!arch_write_all_fd(fd, pz, ppad))
          return false;
      }
      short_name.resize(99);
    }
    std::memcpy(h, short_name.data(), std::min<size_t>(short_name.size(), 99));
    std::snprintf(reinterpret_cast<char *>(h + 100), 8, "%07o",
                  static_cast<unsigned>(mode & 07777));
    std::snprintf(reinterpret_cast<char *>(h + 108), 8, "%07o", 0);
    std::snprintf(reinterpret_cast<char *>(h + 116), 8, "%07o", 0);
    std::snprintf(reinterpret_cast<char *>(h + 124), 12, "%011llo",
                  static_cast<unsigned long long>(sz));
    h[156] = static_cast<uint8_t>(typeflag);
    std::memcpy(h + 257, "ustar", 6);
    h[263] = '0';
    h[264] = '0';
    std::memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (uint8_t b : h)
      sum += b;
    std::snprintf(reinterpret_cast<char *>(h + 148), 8, "%06o ", sum);
    return arch_write_all_fd(fd, h, 512);
  };

  std::vector<uint8_t> fbuf(64 * 1024);
  for (const auto &rp : paths) {
    const size_t sl = rp.find_last_of('/');
    const std::string base = (sl == std::string::npos) ? rp : rp.substr(sl + 1);
    if (base.empty())
      continue;
    std::vector<std::pair<std::string, std::string>> stack{{rp, base}};
    while (!stack.empty()) {
      auto [abs_p, rel_p] = std::move(stack.back());
      stack.pop_back();
      struct stat st {};
      if (::lstat(abs_p.c_str(), &st) != 0)
        continue;
      if (S_ISDIR(st.st_mode)) {
        if (!write_tar_hdr(out_fd, rel_p + "/", 0, '5', st.st_mode))
          return false;
        DIR *d = ::opendir(abs_p.c_str());
        if (!d)
          continue;
        struct dirent *de = nullptr;
        while ((de = ::readdir(d)) != nullptr) {
          if (std::strcmp(de->d_name, ".") == 0 ||
              std::strcmp(de->d_name, "..") == 0)
            continue;
          stack.push_back({(abs_p == "/" ? "/" : abs_p + "/") + de->d_name,
                           rel_p + "/" + de->d_name});
        }
        ::closedir(d);
      } else if (S_ISREG(st.st_mode)) {
        const int in_fd = ::open(abs_p.c_str(), O_RDONLY);
        if (in_fd < 0)
          continue;
        const uint64_t fsz = static_cast<uint64_t>(st.st_size);
        if (!write_tar_hdr(out_fd, rel_p, fsz, '0', st.st_mode)) {
          ::close(in_fd);
          return false;
        }
        uint64_t rem = fsz;
        while (rem > 0) {
          const ssize_t n = ::read(
              in_fd, fbuf.data(),
              std::min<size_t>(fbuf.size(), static_cast<size_t>(rem)));
          if (n <= 0 ||
              !arch_write_all_fd(out_fd, fbuf.data(), static_cast<size_t>(n))) {
            ::close(in_fd);
            return false;
          }
          rem -= static_cast<uint64_t>(n);
        }
        ::close(in_fd);
        const size_t pad = static_cast<size_t>((512 - (fsz % 512)) % 512);
        if (pad > 0) {
          uint8_t pz[512]{};
          if (!arch_write_all_fd(out_fd, pz, pad))
            return false;
        }
      }
    }
  }
  uint8_t eof[1024]{};
  return arch_write_all_fd(out_fd, eof, sizeof(eof));
}

} // namespace max::daemon::http
