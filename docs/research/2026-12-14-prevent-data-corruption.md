# Preventing Data Corruption in MaxHEN (PS5/PS4 FreeBSD Daemon)

**Date:** 2026-12-14  
**Scope:** Primary-source audit of MaxHEN (`third_party/MaxHEN`) persistence, save vault/restore, Web Studio file manager, userspace NTFS write driver, and PFS unmount deadlock / emergency shutdown paths against POSIX.1-2017/2024 and FreeBSD UFS2/PFS/NTFS durability semantics.

---

## 1. Executive Summary

MaxHEN runs as a privileged FreeBSD/Prospero/Orbis userland daemon that manages high-value mutable state: PS5/PS4 game saves (`/user/home/<uid>/savedata*`), local and USB Save Vault mirrors (`/data/MaxHEN/save_vault`, `/mnt/usb0/MaxHEN/save_vault`), Google Drive TAR archives, configuration/OAuth/playtime files (`/data/MaxHEN/*.ini|json|cfg`), arbitrary filesystem operations via Web Studio (`:9080`), and direct raw-block-device NTFS writes (`/dev/da*`).

Because jailbroken PS5/PS4 consoles experience elevated rates of kernel panics, PFS unmount deadlocks, and unclean power-offs, **every non-atomic write or un-synced metadata transition is a high-probability data corruption vector**.

Our primary-source audit found that while `libmax_settings` (`settings.cpp:1099-1127`) and parts of `third_party/ntfs` (`ntfs_write.c:2256-2264, 2584-2646`) implement thoughtful durability guards, **most save, restore, file-manager, config, and shutdown paths perform direct in-place `O_TRUNC` overwrites, omit `fsync(2)` on files and parent directories, destroy destinations before verifying replacement, or invoke raw `SYS_reboot` after an asynchronous `sync(2)`**.

### Risk Matrix (Ranked by Severity)

| ID | Severity | Subsystem | Primary Hazard | Source Citation |
|---|---|---|---|---|
| **R1** | **Critical** | Save Vault & GDrive Restore | Direct in-place `O_TRUNC` TAR extraction and recursive copy onto live saves & vault backups; no staging/atomic swap, no `fsync`, silent read-error/EOF truncation, uncoupled `savedata` + `savedata_meta` copies | `save_data_store.cpp:306-351, 450-472, 561-637`; `daemon_gdrive.cpp:963-975` |
| **R2** | **Critical** | Web Studio File Manager (`move`) | `remove_recursive(to)` executes **before** `rename()` or cross-device `copy_recursive()`, permanently destroying the destination if move/copy fails or is cancelled | `remote_pkg_http.cpp:784-798, 4567-4572` |
| **R3** | **Critical** | Emergency Power-Off / PFS Deadlock | `perform_clean_poweroff()` relies on asynchronous `::sync()` and falls through to raw `SYS_reboot(RB_POWEROFF \| RB_HALT)`, bypassing `SceSysCore` DB/PFS teardown; emergency backup overwrites vault in-place during freeze | `main.cpp:169-196, 352-362`; `remote_pkg_http.cpp:5425-5455` |
| **R4** | **High** | NTFS Write Driver & Manager | `$LogFile` wiped (`0xFF`) without setting `VOLUME_IS_DIRTY` during active writes; ignored `bdev_flush()`/`ntfs_sync()` return values; zero automatic unmount on daemon shutdown, emergency poweroff, or Rest Mode; partial files left on failed copy | `ntfs_write.c:2543-2557, 2669-2697`; `daemon_ntfs.cpp:150-177, 258-281, 319, 553`; `daemon_fs.cpp:311-360` |
| **R5** | **High** | Config, Playtime & Profile Persistence | Direct `fopen(..., "w")` / `O_TRUNC` without temp+`fsync`+`rename` on `playtime.cfg`, `profiles/<TID>.cfg`, and `/api/config/raw` (`config.ini`) | `game_profiles.cpp:89-101, 419-428`; `remote_pkg_http.cpp:4925-4938` |
| **R6** | **High** | Web Studio Uploads & Copy | `upload_chunk` writes live `dest` in-place (no `.part`, no truncate on `offset==0`, no `fsync`); `copy_file_buf` omits `fsync` for small files and unlinks pre-existing `dst` on error; `/api/fs/upload` & `/api/fs/write` lack `statvfs` guards | `remote_pkg_http.cpp:532-656, 2191-2227, 3136-3219, 4390-4404`; `file_copy_utils.cpp:45-77` |
| **R7** | **High** | Concurrency Races on Saves & Temp TARs | Detached `on_game_exited` thread runs `sync_save_vault_tid_impl` without `g_mu`; Google Drive uses fixed `kTmpTarUpload`/`kTmpTarRestore` paths without serialization | `game_profiles.cpp:298-313`; `daemon_gdrive.cpp:53-54, 240-247, 875-881, 953-970` |
| **R8** | **Medium** | OAuth JSON, `now_playing`, `libmax_settings` | `daemon_gdrive.cpp` & `now_playing` do temp+`rename` **without `fsync(fd)`**; `libmax_settings` does temp+`fsync(fd)`+`rename` **without parent-dir `fsync()`** | `daemon_gdrive.cpp:152-166`; `remote_pkg_http.cpp:2467-2476`; `settings.cpp:1099-1127` |
| **R9** | **Medium** | Rest Mode (`SuspendOnGoing`) | `daemon_resume.cpp` monitors `SceSystemStateMgrInfo` power transitions but does not pause/flush FS tasks, NTFS mounts, or dirty state before standby | `daemon_power_state.cpp:19-21, 78-87`; `daemon_resume.cpp:74-91` |

---

## 2. Primary Durability Semantics (POSIX & FreeBSD)

Before detailing each subsystem, the following primary-source guarantees govern all file I/O on PS5/PS4 (FreeBSD-derived kernel with UFS2/Soft Updates + PFS):

1. **`open(2)` with `O_TRUNC` (POSIX.1-2017 / FreeBSD `open(2)`):** Truncates an existing regular file to 0 bytes immediately upon open. If the process crashes, is killed, or the console panics/loses power before new data is written and synced, the previous file contents are irreversibly lost.
2. **`fsync(2)` (POSIX.1-2017 / FreeBSD `fsync(2)`):** Transfers all modified data and file attributes of a file descriptor to permanent storage. Crucially, FreeBSD `fsync(2)` and POSIX `rename(2)` do **not** guarantee that a newly created or renamed directory entry is durable until `fsync(2)` is also called on an open descriptor (`O_RDONLY | O_DIRECTORY`) to the **parent directory**.
3. **`rename(2)` (POSIX.1-2017 / FreeBSD `rename(2)`):** Atomic replacement within the same filesystem (`old` and `new` on the same mount). However, under FreeBSD UFS2 Soft Updates, renaming a newly written temporary file *without* first calling `fsync(tmp_fd)` can result in the directory entry surviving a power loss while the file's data blocks were not yet flushed—producing a **zero-length or NUL-filled file** after reboot.
4. **`sync(2)` (POSIX.1-2017 / FreeBSD `sync(2)`):** *"The `sync()` function schedules all information in memory that should be on disk to be written out. The writing, although scheduled, is not necessarily complete upon return from `sync()`."* Calling `sync()` immediately before `reboot(2)` does not guarantee I/O completion.
5. **FreeBSD `reboot(2)` (`SYS_reboot`, syscall 55):** Directly halts/reboots the kernel from userland, bypassing `init`/`SceSysCore` graceful service teardown, open SQLite WAL/journal checkpoints, and clean PFS unmount sequences.

---

## 3. Primary-Source Findings

### 3.1 SaveDataStore, Save Vault & Google Drive Restore

#### A. In-place `O_TRUNC` TAR Extraction & Missing Integrity Checks
- **Direct live overwrite (`save_data_store.cpp:561-637`):** `SaveDataStore::extract_tar()` opens each extracted regular file directly in `dst_dir` via:
  ```cpp
  const int out_fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666); // save_data_store.cpp:599
  ```
  There is no staging directory, no `fsync(out_fd)` before `::close(out_fd)` (`save_data_store.cpp:613`), and no cleanup of stale files that existed in `dst_dir` prior to restore.
- **Silent truncated-archive acceptance (`save_data_store.cpp:570-591, 636`):** The extraction loop `while (read_all(in_fd, hdr, sizeof(hdr)))` exits normally with `ok = true` if the TAR file hits premature EOF between entries (without seeing the two 512-byte zero trailer blocks written by `archive_tar()` at `save_data_store.cpp:552-553`). Additionally, although `write_tar_header()` computes and stores the USTAR header checksum (`save_data_store.cpp:140-144`), `extract_tar()` **never verifies the header checksum** on read.
- **Unchecked pre-restore backup (`daemon_gdrive.cpp:963-972`):** `restore_backup()` runs `(void)create_tar_from_dir(dest_dir, "/data/MaxHEN/tmp/gd_pre_restore.tar");` ignoring failure, then extracts directly into live `dest_dir`. If extraction fails midway, `dest_dir` is left half-overwritten and the user must manually recover (if the ignored backup even succeeded).
- **4 MiB upload cap & 99-char path limit:** `daemon_gdrive.cpp:137` (`read_file_str`) rejects files `> 4 * 1024 * 1024` bytes, causing `backup_dir()` (`daemon_gdrive.cpp:880`) to fail on large PS5/PS4 saves. `write_tar_header()` (`save_data_store.cpp:126`) rejects relative paths `>= 100` bytes because USTAR `prefix` (offset 345) is not populated.

#### B. Non-Atomic `copy_dir_recursive` & Split `savedata` / `savedata_meta`
- **In-place overwrite + ignored `read()` errors (`save_data_store.cpp:306-351`):**
  - Opens destination with `O_WRONLY | O_CREAT | O_TRUNC` (`save_data_store.cpp:332`).
  - The copy loop (`save_data_store.cpp:339-344`):
    ```cpp
    while ((n = ::read(rfd, buf, sizeof(buf))) > 0) { ... }
    ```
    **never checks `if (n < 0)`** after the loop! An `EIO` or interrupted read terminates the loop silently with `ok == true`, leaving a truncated file in the Save Vault or live save directory.
  - Never calls `fsync(wfd)` or checks `::close(wfd) != 0` (`save_data_store.cpp:345`).
- **Uncoupled data + metadata (`save_data_store.cpp:450-472, 496-502`):** `sync_title_to_vault()` and `sync_all_to_vault()` copy `savedata` (`live_sd`) and `savedata_meta` (`live_md`) in separate passes and discard the metadata copy's return value (`(void)copy_dir_recursive(...)` at lines `455`, `461`, `468`, `500`). On PS4/PS5, mismatched `savedata` and `savedata_meta` cause the system to reject the save as corrupted.
- **Web UI save restore/copy (`remote_pkg_http.cpp:3495-3508, 4985-5016`):** Both `/api/saves/copy_profile` and `/api/saves/restore` ignore the return value of their `.pre_copy`/`.pre_restore` snapshot and overwrite `/user/home/<uid>/savedata/<tid>` in-place via `start_fs_task("copy", true, ...)`.

#### C. Concurrency Races
- **Unsynchronized background vault sync (`game_profiles.cpp:298-313`):** `on_game_exited()` spawns a detached pthread that invokes `sync_save_vault_tid_impl(*t, false)` **without acquiring `g_mu`**, racing with `on_game_started()`, `sync_all_save_vault()`, and `mirror_vault_to_usb()`.
- **Shared temp TAR files (`daemon_gdrive.cpp:53-54, 240-247, 875-881, 953-970`):** `kTmpTarUpload` (`/data/MaxHEN/tmp/gd_upload.tar`) and `kTmpTarRestore` (`/data/MaxHEN/tmp/gd_restore.tar`) are fixed paths with no mutex guarding `backup_dir()` or `restore_backup()`. A concurrent `run_auto_sync_pass()` and manual Web UI backup will clobber `gd_upload.tar` mid-write.

---

### 3.2 Settings, Config, OAuth Tokens & Playtime Persistence

| File | Writer Location | Temp File? | `fsync(fd)`? | Dir `fsync`? | Error Checked? |
|---|---|---|---|---|---|
| `/data/MaxHEN/config.ini` (via `libmax_settings`) | `settings.cpp:1099-1127` | Yes (`.tmp.<pid>.<seq>`) | **Yes** (`:1116`) | **No** | Yes (`write`, `fsync`, `close`, `rename`) |
| `/data/MaxHEN/config.ini` (via Web UI raw edit) | `remote_pkg_http.cpp:4925-4938` | **No (`O_TRUNC`)** | **No** | **No** | `write`, `close` |
| `/data/MaxHEN/gdrive_config.json` & `gdrive_token.json` | `daemon_gdrive.cpp:152-166` | Yes (fixed `.tmp`) | **No** | **No** | `fwrite`, `rename` (`fclose` unchecked) |
| `/data/MaxHEN/playtime.cfg` | `game_profiles.cpp:89-101` | **No (`fopen "w"`)** | **No** | **No** | **No** (`fprintf`/`fclose` unchecked) |
| `/data/MaxHEN/profiles/<TID>.cfg` | `game_profiles.cpp:419-428` | **No (`fopen "w"`)** | **No** | **No** | **No** (`fprintf`/`fclose` unchecked) |
| `/data/MaxHEN/now_playing.txt` | `remote_pkg_http.cpp:2467-2476` | Yes (fixed `.tmp`) | **No** | **No** | **No** |
| `/data/MaxHEN/crashes/crash_<ts>.log` | `daemon_klog.cpp:50-72` | **No (`O_TRUNC`)** | **No** | **No** | **No** |

**Key findings:**
- `settings.cpp:1099-1127` (`write_path`) is already close to gold-standard atomic persistence; it only lacks `fsync()` on the parent directory after `rename()`.
- `POST /api/config/raw` (`remote_pkg_http.cpp:4931`) completely bypasses `libmax_settings` and truncates `/data/MaxHEN/config.ini` in-place.
- `playtime.cfg` is truncated in-place on **every** game launch (`game_profiles.cpp:246`) and exit (`game_profiles.cpp:291`) — precisely the moments when PS5/PS4 jailbreak panics most frequently occur.

---

### 3.3 Web Studio File Manager & NTFS Write Driver

#### A. Web Studio File Manager & IPC Copy
- **Destructive `move` ordering (`remote_pkg_http.cpp:784-798, 4567-4572`):**
  ```cpp
  if (overwrite && path_exists(it.to) && it.from != it.to)
    (void)remove_recursive(it.to, false); // DESTROYS destination first!
  if (::rename(it.from.c_str(), it.to.c_str()) == 0) { ... }
  else if (errno == EXDEV) {
    if (!copy_recursive(it.from, it.to, overwrite, true) ||
        !remove_recursive(it.from, false)) { ... }
  }
  ```
  If `rename()` fails (e.g., `EACCES`, `EBUSY`) or cross-device `copy_recursive()` fails (`ENOSPC`, I/O error, user cancel), `it.to` is already gone.
- **In-place `O_TRUNC` + unlink-on-error (`remote_pkg_http.cpp:532, 651-652`):** `copy_file_buf()` truncates `dst` immediately and unlinks `dst` on error/cancel, destroying any prior file. Furthermore, files smaller than `kCopyBufBytes` (`remote_pkg_http.cpp:546-569`) skip the `fsync`/`fdatasync` call that only runs in the large-file `PipeRing` branch (`remote_pkg_http.cpp:639-646`).
- **Chunked upload corruption (`remote_pkg_http.cpp:3136-3202`):** `POST /api/fs/upload_chunk` opens the live `dest` with `O_RDWR | O_CREAT` (`:3167`) and seeks to `offset`. Two bugs:
  1. When overwriting an existing larger file starting at `offset == 0`, the file is **never truncated** (`ftruncate`), leaving stale trailing bytes from the old file at the end of the new file.
  2. Interrupted uploads leave a corrupt partial file at the live `dest` path; completed uploads never call `fsync()`.
- **Missing free-space guards & `fsync`:** `POST /api/fs/upload` (`remote_pkg_http.cpp:3203-3219`) and `POST /api/fs/write` (`remote_pkg_http.cpp:4390-4404`) do not call `statvfs()` before writing (unlike `/api/upload` at `:3281` and `/api/fs/upload_chunk` at `:3152`). `stream_upload_to_file()` (`remote_pkg_http.cpp:2191-2227`) opens live `dest` with `O_TRUNC`, never calls `fsync()`, and unlinks `dest` on short read.
- **IPC copy (`file_copy_utils.cpp:45-77`):** `copy_file()` uses `fopen(destination, "wb")` with a 1 KiB buffer, no `fsync()`, and leaves partial destination files behind when `io_ok == false`.

#### B. Userspace NTFS Write Driver (`third_party/ntfs` & `daemon_ntfs.cpp`)
- **Existing safety strengths:**
  - `ntfs_can_write()` (`ntfs_write.c:2584-2646`) refuses writes if `$Volume` has `VOLUME_IS_DIRTY` (`0x0001`, `ntfs.c:852`), if `$LogFile` contains `CHKD` or an uncheckpointed `RSTR` restart area (`ntfs_write.c:2601-2625`), or if `hiberfil.sys` has active hibernation/Fast Startup signatures (`hibr`/`wake`, `ntfs_write.c:2626-2643`).
  - `ntfs_unlink()` (`ntfs_write.c:2256-2264`) removes directory index entries and calls `bdev_flush()` before freeing MFT records/clusters, ensuring crash consistency favors recoverable orphans over dangling references.
  - `ntfs_wclose()` (`ntfs_write.c:2551-2562`) flushes data blocks before updating the MFT `initialized_size` (`store_init`), preventing uninitialized-cluster disclosure/garbage.
- **Critical remaining corruption hazards:**
  1. **No `VOLUME_IS_DIRTY` bracketing after wiping `$LogFile` (`ntfs_write.c:2669-2697`):** `prepare_locked()` overwrites `$LogFile` with `0xFF` so Windows starts a fresh log. Because MaxHEN does not journal its own MFT/bitmap/B-tree index mutations, **any power loss, panic, or USB pull mid-operation leaves `$Volume` marked clean while on-disk structures may be inconsistent**, preventing Windows from automatically triggering `chkdsk`.
  2. **Ignored flush errors (`ntfs_write.c:2262, 2264, 2388, 2543, 2555, 2557, 2697`; `daemon_ntfs.cpp:278, 319, 553`):** `bdev_flush()` (`bdev.c:291-295`, calling `fsync(root->fd)`) returns `-1` on I/O failure, yet every internal call in `ntfs_write.c` and every `(void)ntfs_sync(v)` in `daemon_ntfs.cpp` discards the return value.
  3. **No unmount on shutdown, emergency poweroff, or Rest Mode:** `ntfs_mgr::eject_volume()` (`daemon_ntfs.cpp:590-603`) is only wired to the Web UI eject endpoint (`remote_pkg_http.cpp:6623`). Neither `cmd_shutdown_max_stack()` (`daemon_fs.cpp:311-360`), `perform_clean_poweroff()` (`main.cpp:352-362`), nor Rest Mode monitoring (`daemon_resume.cpp:74-91`) flushes or unmounts open `/dev/da*` handles.
  4. **Partial files left on NTFS write failure (`daemon_ntfs.cpp:258-281`):** `ntfs_create()` allocates clusters and links the directory entry immediately (`ntfs_write.c:2457, 2476`). If `ntfs_wwrite()` fails midway, `copy_local_to_ntfs_locked()` closes the handle without calling `ntfs_unlink()`, leaving a corrupted partial file on disk.
  5. **Stale free-space accounting (`daemon_ntfs.cpp:375, 382`):** `free_bytes` is queried once at mount time and never updated or checked before `copy_local_to_ntfs_locked()`.

---

### 3.4 PFS Unmount Deadlock & Emergency Power-Off / Rest Mode Safety

- **Deadlock detection (`klog_ring_analyzer.cpp:65-77, 105-126`):** `KlogRingAnalyzer` counts `ppr_pfs_unmount()`, `skip unmount.`, and `sceSblPfsClearKey(` in a 5-second sliding window (`>= 12` hits sets `unmount_deadlock_ = true` and triggers emergency backup; `>= 30` hits sets `severe_freeze = true`).
- **Why hard/raw power-off corrupts PS5/PS4 storage (`main.cpp:352-362`, `remote_pkg_http.cpp:5425-5455`):**
  ```cpp
  void perform_clean_poweroff() noexcept {
    ::sync();
    PowerOffFn fn = reinterpret_cast<PowerOffFn>(::dlsym(RTLD_DEFAULT, "sceKernelPowerOff"));
    if (fn) { (void)fn(); }
    (void)::syscall(55, 0x4008); // RB_POWEROFF | RB_HALT
  }
  ```
  1. `::sync()` is asynchronous (FreeBSD `sync(2)`).
  2. Calling `syscall(55, 0x4008)` (`SYS_reboot`) bypasses `SceSysCore`/`SceShellCore` graceful shutdown. Active SQLite databases (`/system_data/priv/mms/app.db`, `savedata.db`, `notification.db`), mounted PFS images, and UFS2 mount clean-flags are not torn down, forcing a storage repair / database rebuild on next boot and risking DB/save corruption.
  3. Even if `sceKernelPowerOff` is found and succeeds asynchronously, `perform_clean_poweroff()` immediately falls through to `syscall(55, 0x4008)` without waiting!
- **Emergency backup can corrupt the existing vault (`main.cpp:178-180`):** During a panic or PFS unmount deadlock, `sync_all_save_vault()` overwrites `/data/MaxHEN/save_vault` in-place via `O_TRUNC` (`save_data_store.cpp:332`). If the console panics mid-backup, the previously good vault copy is destroyed.
- **Rest Mode gap (`daemon_resume.cpp:74-91`, `daemon_power_state.cpp:19-21`):** `daemon_power_state_get()` detects `SuspendOnGoing` (`300`) and `MainOnStandby` (`500`), but `on_resume_timer()` takes no pre-suspend quiesce action (no NTFS sync/unmount, no FS task pause, no `fsync`).

---

## 4. Concrete Hardening Patterns

### 4.1 Shared Atomic File Write Helper (`max_atomic_write_file`)
Replace all direct `fopen(..., "w")`, `O_TRUNC`, and un-synced `.tmp` writes (`game_profiles.cpp`, `daemon_gdrive.cpp`, `remote_pkg_http.cpp:/api/config/raw`, `/api/fs/write`, `now_playing.txt`, `settings.cpp`) with one shared helper:

```cpp
bool fsync_parent_dir(const std::string &path) {
  const size_t sl = path.find_last_of('/');
  const std::string dir = (sl == std::string::npos) ? "." : (sl == 0 ? "/" : path.substr(0, sl));
  const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (dfd < 0) return false;
  const int rc = ::fsync(dfd);
  ::close(dfd);
  return rc == 0;
}

bool atomic_write_file(const std::string &path, const void *data, size_t len, mode_t mode = 0644) {
  static std::atomic<uint32_t> seq{0};
  const std::string tmp = path + ".tmp." + std::to_string(::getpid()) + "." +
                          std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
  if (fd < 0) return false;
  const bool ok = write_all_fd(fd, data, len) && (::fsync(fd) == 0);
  const bool closed = (::close(fd) == 0);
  if (!ok || !closed) {
    (void)::unlink(tmp.c_str());
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    (void)::unlink(tmp.c_str());
    return false;
  }
  (void)fsync_parent_dir(path); // Best-effort if FS doesn't support dir fsync
  return true;
}
```
*Note:* Add `fsync_parent_dir(path)` to `settings.cpp:1126` as well.

### 4.2 Staged Atomic Directory Swap & Rollback for Save Vault & TAR Restore
Never extract a TAR or copy a save directory directly into a live save or active vault directory.

1. **Pre-flight checks:**
   - Verify free space via `statvfs()` (`avail >= needed * 1.1 + 16 MiB` headroom) before starting.
   - In `SaveDataStore::extract_tar()`: validate the 512-byte USTAR header checksum on every entry, require an explicit zero-block EOF trailer (`saw_eof_trailer == true`), and return `false` on premature EOF.
   - In `SaveDataStore::copy_dir_recursive()`: check `if (n < 0)` on `::read()`, `fsync(wfd)` every file, and check `::close(wfd) == 0`.
2. **Staged extraction / copy:**
   - Extract/copy into a sibling staging directory on the **same filesystem**: `<dst>.staging.<pid>.<seq>`.
   - `fsync()` every extracted file and each created subdirectory inside the staging tree.
3. **Atomic swap with rollback:**
   - If `<dst>` exists: `rename(<dst>, <dst>.old.<seq>)`
   - `rename(<dst>.staging.<pid>.<seq>, <dst>)`
   - If the second `rename` fails: restore via `rename(<dst>.old.<seq>, <dst>)`.
   - `fsync_parent_dir(<dst>)`, then remove `<dst>.old.<seq>`.
   - On startup, sweep any leftover `*.staging.*` directories; if `<dst>` is missing and `<dst>.old.*` exists, auto-recover it.
4. **Coupled `savedata` + `savedata_meta`:** Stage both `savedata` and `savedata_meta` before swapping either, and treat metadata copy failure as fatal for the transaction.
5. **Serialization:** Guard all vault syncs (`on_game_exited` detached thread included) with a dedicated `g_vault_mu` (not holding `g_mu` across slow I/O, or using per-`(uid, tid)` locks) and generate unique temp TAR paths (`gd_upload.<pid>.<seq>.tar`) in `daemon_gdrive.cpp`.

### 4.3 Safe File Manager Operations (`move`, `copy`, `upload_chunk`)
- **`move` (`remote_pkg_http.cpp:778-803, 4560-4574`):**
  - Never delete `to` before verifying replacement.
  - On same-filesystem overwrite of a file, `rename(from, to)` atomically replaces `to` without pre-deleting it.
  - When overwriting a directory or moving across filesystems (`EXDEV`), stage to `to.tmp.<seq>` (copy + `fsync`), swap `to -> to.old.<seq>` and `to.tmp.<seq> -> to`, `fsync` parent dir, and only then delete `to.old.<seq>` and `from`.
- **`copy_file_buf` (`remote_pkg_http.cpp:521-657`):** Write to `dst + ".tmp.<seq>"`, `fsync`/`fdatasync` for **all** file sizes (not just `>= kCopyBufBytes`), then `rename()` into place. On cancel/error, unlink only the `.tmp` file so an existing `dst` remains intact.
- **`upload_chunk` (`remote_pkg_http.cpp:3136-3202`):** Write chunks to `dest + ".part"`. On `offset == 0`, open with `O_TRUNC` (or `ftruncate(fd, 0)`). When `offset + got == total`, `fsync(ufd)`, `close(ufd)`, `rename(part, dest)`, and `fsync_parent_dir(dest)`.
- **Free-space guards:** Add `statvfs()` checks (with a safety margin, e.g., 64 MiB reserve on `/data` and `/user`) to `/api/fs/upload`, `/api/fs/write`, and `start_fs_task("copy"|"move"|"unzip")`.

### 4.4 NTFS Flush, Dirty-Flag & Lifecycle Discipline
1. **Bracket writes with `VOLUME_IS_DIRTY`:** In `prepare_locked()` (`ntfs_write.c:2652`), set bit `0x0001` in `$Volume`'s `$VOLUME_INFORMATION` attribute and flush (`bdev_flush`) *before* mutating MFT/bitmap/indexes; clear bit `0x0001` and flush in `ntfs_umount()` / `ntfs_disable_write()` after all pending writes are synced. This guarantees Windows runs `chkdsk` if the console crashes or USB is pulled mid-write.
2. **Propagate `bdev_flush()` errors:** Check the return value of every `bdev_flush()` in `ntfs_write.c` and `ntfs_sync()` in `daemon_ntfs.cpp`; transition `v->rw = 0` and record `v->write_err` on flush failure so subsequent writes do not corrupt a disconnected/failing USB drive.
3. **Clean up partial NTFS writes:** In `copy_local_to_ntfs_locked()` (`daemon_ntfs.cpp:279`), if `!ok`, call `ntfs_unlink(v, parent_ino, nm.c_str())` and `ntfs_sync(v)` to remove the incomplete file.
4. **Hook lifecycle events:** Add `ntfs_mgr::unmount_all()` and invoke it from:
   - `cmd_shutdown_max_stack()` (`daemon_fs.cpp:325`)
   - `perform_clean_poweroff()` (`main.cpp:352`) and `/api/system/emergency_reboot` (`remote_pkg_http.cpp:5449`)
   - `daemon_resume.cpp` upon entering `SuspendOnGoing` / `MainOnStandby` (sync & unmount or disable writes before Rest Mode).

### 4.5 PFS Unmount Deadlock & Clean Shutdown Hardening
1. **Graceful shutdown before raw `SYS_reboot` (`main.cpp:352-362`):**
   - Quiesce MaxHEN's own writers first: cancel active FS tasks, flush playtime/settings, `ntfs_mgr::unmount_all()`, `fsync()` crash logs.
   - Call `::sync()`, wait briefly (e.g., `usleep(500 * 1000)` + second `::sync()`) because `sync(2)` is asynchronous.
   - Prefer `sceSystemServicePowerOff` / `sceKernelPowerOff` (or `SceSysCore` power event) and **wait** (e.g., 5–10s) for OS-managed teardown to complete; only fall back to `SYS_reboot` if the clean API is unavailable or times out.
2. **Never overwrite the vault in-place during an emergency:** Because emergency backups run under imminent panic (`main.cpp:178`), staged copy + atomic swap (Section 4.2) is essential so a mid-backup panic preserves the previous known-good vault snapshot.
3. **Crash blackbox durability (`daemon_klog.cpp:70`):** Call `::fsync(fd)` before `::close(fd)` in `write_crash_file()` so blackbox logs actually survive a panic/poweroff.

---

## 5. Primary References

- **MaxHEN Source Tree (`/Users/rameshvenketraman/ps4mount/third_party/MaxHEN`):**
  - `source/daemon/source/save_data_store.cpp` (`L124-201, L306-351, L432-508, L545-637`)
  - `source/daemon/source/daemon_gdrive.cpp` (`L44-57, L130-166, L225-248, L857-977`)
  - `source/daemon/source/game_profiles.cpp` (`L89-116, L214-251, L286-333, L411-429`)
  - `source/libmax_settings/source/settings.cpp` (`L1081-1127`)
  - `source/daemon/source/remote_pkg_http.cpp` (`L521-690, L744-804, L2191-2227, L2467-2476, L3136-3303, L3475-3515, L4390-4404, L4555-4605, L4925-4939, L4985-5018, L5425-5455`)
  - `source/daemon/source/file_copy_utils.cpp` (`L17-117`)
  - `source/daemon/source/daemon_ntfs.cpp` (`L111-178, L204-321, L325-388, L516-603`)
  - `third_party/ntfs/ntfs_write.c` (`L2172-2272, L2383-2390, L2429-2729`), `third_party/ntfs/ntfs.c` (`L852, L871-875`), `third_party/ntfs/bdev.c` (`L258-295`)
  - `source/daemon/source/daemon_klog.cpp` (`L50-72, L148-174`), `source/daemon/source/klog_ring_analyzer.cpp` (`L65-77, L95-141`)
  - `source/daemon/source/main.cpp` (`L169-196, L352-362`), `source/daemon/source/daemon_fs.cpp` (`L311-360`)
  - `source/daemon/source/daemon_power_state.cpp` (`L19-21, L78-88`), `source/daemon/source/daemon_resume.cpp` (`L66-92`)
- **OS / Standards Primary Specifications:**
  - IEEE Std 1003.1 (POSIX.1-2017 / POSIX.1-2024): `open(2)`, `fsync(2)`, `rename(2)`, `sync(2)`
  - FreeBSD System Calls Manual: `fsync(2)` (directory entry durability), `sync(2)` (asynchronous scheduling), `reboot(2)` (`RB_HALT`, `RB_POWEROFF`), UFS2 Soft Updates crash-recovery semantics
  - NTFS on-disk specification (`$Volume` `VOLUME_IS_DIRTY` flag `0x0001`, `$LogFile` `RSTR`/`CHKD` restart areas)
