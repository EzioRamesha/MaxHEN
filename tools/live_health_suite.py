#!/usr/bin/env python3
"""MaxHEN Live End-to-End Function & Log-Verification Suite.

Tests every non-destructive HTTP/FTP subsystem on a running PS5/PS4 MaxHEN
instance and diffs MaxHEN.log, MaxHEN_util_daemon.log, MaxHEN_crash.log, and
/api/klog/tail before vs after to catch any hidden errors or crashes.

Usage:
  python3 tools/live_health_suite.py 192.168.100.13
"""

import ftplib
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request


class Suite:
    def __init__(self, host: str, port: int = 9080, ftp_port: int = 2121):
        self.base = f"http://{host}:{port}"
        self.host = host
        self.ftp_port = ftp_port
        self.results = []

    def req(self, method: str, path: str, body=None, timeout: float = 8.0):
        url = self.base + path
        data = None
        headers = {}
        if body is not None:
            if isinstance(body, (dict, list)):
                data = json.dumps(body).encode("utf-8")
                headers["Content-Type"] = "application/json"
            elif isinstance(body, str):
                data = body.encode("utf-8")
            else:
                data = body
        r = urllib.request.Request(url, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(r, timeout=timeout) as resp:
                raw = resp.read()
                return resp.status, raw
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def get_json(self, path: str, timeout: float = 8.0):
        code, raw = self.req("GET", path, timeout=timeout)
        txt = raw.decode("utf-8", "replace")
        try:
            return code, json.loads(txt)
        except Exception:
            return code, {"_raw": txt[:200]}

    def check(self, group: str, name: str, fn):
        t0 = time.monotonic()
        try:
            ok, detail = fn()
            status = "PASS" if ok else "FAIL"
        except Exception as e:
            status = "FAIL"
            detail = f"exception: {e}"
        dt_ms = int((time.monotonic() - t0) * 1000)
        self.results.append((group, name, status, dt_ms, detail))
        mark = "✓" if status == "PASS" else "✗"
        print(f"  [{mark}] {group:<14} {name:<34} {dt_ms:>4}ms  {detail}")

    def tail_log(self, path: str, nbytes: int = 16384) -> str:
        code, d = self.get_json(
            "/api/logs/tail?path=" + urllib.parse.quote(path) + f"&bytes={nbytes}"
        )
        if code != 200 or not isinstance(d, dict):
            return ""
        return d.get("text") or d.get("content") or ""

    def run(self) -> int:
        print(f"=== MaxHEN Live Health Suite -> {self.base} ===")
        code, info = self.get_json("/api/info", timeout=5.0)
        if code != 200:
            print(f"ERROR: PS5 not reachable at {self.base} (HTTP {code})")
            return 2

        ver = info.get("version", "?")
        fw = info.get("fw", info.get("firmware", "?"))
        print(f"Target: version={ver} fw={fw}\n")

        # Snapshot logs before running checks
        pre_max = self.tail_log("/data/MaxHEN/MaxHEN.log", 16384)
        pre_util = self.tail_log("/data/MaxHEN/MaxHEN_util_daemon.log", 8192)
        pre_crash = self.tail_log("/data/MaxHEN/MaxHEN_crash.log", 8192)
        _, pre_klog_d = self.get_json("/api/klog/tail")
        pre_klog = pre_klog_d.get("text", "") if isinstance(pre_klog_d, dict) else ""

        # 1. Core / WebUI / Metrics / System
        for path, name in [
            ("/", "WebUI index.html"),
            ("/manifest.json", "PWA manifest.json"),
            ("/icon.png", "WebUI icon.png"),
            ("/api/info", "GET /api/info"),
            ("/api/stats.json", "GET /api/stats.json"),
            ("/metrics", "Prometheus /metrics"),
            ("/api/qr.png", "QR code /api/qr.png"),
            ("/api/hero-theme", "Hero theme GET"),
            ("/api/system/mounts", "System mounts"),
            ("/api/storage/analyze", "Storage analyzer"),
            ("/api/system/auto_update_config", "Auto-update config"),
            ("/api/system/check_update", "GitHub check_update"),
            ("/api/system/browser_fullscreen", "Browser fullscreen status"),
        ]:
            def _chk(p=path):
                c, raw = self.req("GET", p, timeout=10.0)
                return c == 200 and len(raw) > 0, f"HTTP {c} ({len(raw)}B)"
            self.check("Core/System", name, _chk)

        # 2. Settings & Raw Config Round-Trip (catches HTTP 500 batch rejections!)
        def _chk_settings_roundtrip():
            c, st = self.get_json("/api/stats.json")
            if c != 200 or not isinstance(st, dict):
                return False, f"stats HTTP {c}"
            payload = {
                "browser_fullscreen": bool(st.get("browser_fullscreen", False)),
                "svc_pbs": bool(st.get("svc_pbs", False)),
                "ntp_auto_sync": bool(st.get("ntp_auto_sync", True)),
            }
            pc, raw = self.req("POST", "/api/config", payload)
            return pc == 200, f"POST /api/config -> HTTP {pc} {raw.decode('utf-8','replace')[:80]}"
        self.check("Settings", "POST /api/config round-trip", _chk_settings_roundtrip)

        def _chk_raw_cfg():
            c, raw = self.req("GET", "/api/config/raw")
            return c == 200 and b"[meta]" in raw, f"HTTP {c} ({len(raw)}B)"
        self.check("Settings", "GET /api/config/raw", _chk_raw_cfg)

        # 3. Klog, Logs & Diagnostics Bundle
        for path, name in [
            ("/api/klog/tail", "klog tail"),
            ("/api/klog/crashes", "klog crashes list"),
            ("/api/logs/list", "daemon logs list"),
            ("/api/logs/bundle", "logs ZIP bundle"),
            ("/api/system/diag_zip", "diagnostics ZIP"),
        ]:
            def _chk(p=path):
                c, raw = self.req("GET", p, timeout=12.0)
                return c == 200 and len(raw) > 0, f"HTTP {c} ({len(raw)}B)"
            self.check("Logs/Diag", name, _chk)

        # 4. File Manager & zftpd FTP (:2121)
        def _chk_fs_ops():
            c1, d1 = self.get_json("/api/fs/list?path=/data/MaxHEN")
            if c1 != 200:
                return False, f"fs/list HTTP {c1}"
            c2, _ = self.get_json("/api/fs/info?path=/data/MaxHEN/config.ini")
            c3, _ = self.get_json("/api/fs/read?path=/data/MaxHEN/config.ini&offset=0&length=64")
            c4, _ = self.get_json("/api/fs/hex?path=/data/MaxHEN/config.ini&offset=0&length=32")
            c5, _ = self.get_json("/api/fs/task")
            ok = (c2 == 200 and c3 == 200 and c4 == 200 and c5 == 200)
            return ok, f"list={c1} info={c2} read={c3} hex={c4} task={c5}"
        self.check("FileManager", "FS list/info/read/hex/task", _chk_fs_ops)

        def _chk_ftp():
            ftp = ftplib.FTP(timeout=5.0)
            ftp.connect(self.host, self.ftp_port)
            ftp.login("anonymous", "suite@maxhen")
            pwd = ftp.pwd()
            items = ftp.nlst("/data/MaxHEN")
            ftp.quit()
            return len(items) > 0, f"pwd={pwd} entries={len(items)}"
        self.check("FTP", f"zftpd :{self.ftp_port} login+LIST", _chk_ftp)

        # 5. PKG / Games / PS4Mount / Saves / Trophies / GDrive
        for path, name in [
            ("/api/pkgs/status", "PKG installer status"),
            ("/api/dlqueue/list", "Download queue list"),
            ("/api/games/list", "Games list"),
            ("/api/ps4mount/games", "PS4Mount games"),
            ("/api/playtime", "Playtime tracker"),
            ("/api/profiles", "Game profiles"),
            ("/api/saves/profiles", "Saves profiles"),
            ("/api/saves/live", "Live saves"),
            ("/api/saves/backups", "Save backups"),
            ("/api/saves/vault", "Save vault"),
            ("/api/trophies/list", "Trophies list"),
            ("/api/gdrive/status", "GDrive OAuth status"),
        ]:
            def _chk(p=path):
                c, raw = self.req("GET", p, timeout=10.0)
                return c == 200, f"HTTP {c} ({len(raw)}B)"
            self.check("Games/Saves", name, _chk)

        # 6. Cheats / Patches / MemDBG / Tools / Audio / Media / Bridge / Screen
        for path, name in [
            ("/api/cheats/list", "Cheats list"),
            ("/api/cheats/sync/status", "Cheats sync status"),
            ("/api/cheats/import/status", "Cheats import status"),
            ("/api/patches/official?tid=PPSA38500", "Official patches"),
            ("/api/mem/status", "MemDBG status"),
            ("/api/tools/status", "Tools/Payloads/Plugins/SPRX"),
            ("/api/audio/status", "Remote Audio status"),
            ("/api/media/list", "Media list"),
            ("/api/bridge/list", "PC Bridge list"),
            ("/api/screen/latest", "Screen capture latest"),
        ]:
            def _chk(p=path):
                c, raw = self.req("GET", p, timeout=10.0)
                if p == "/api/bridge/list":
                    return c in (200, 400), f"HTTP {c} ({len(raw)}B)"
                if p == "/api/screen/latest":
                    return c in (200, 404), f"HTTP {c} ({len(raw)}B)"
                return c == 200, f"HTTP {c} ({len(raw)}B)"
            self.check("Tools/Media", name, _chk)

        # 7. Log Diff Verification
        post_max = self.tail_log("/data/MaxHEN/MaxHEN.log", 16384)
        post_util = self.tail_log("/data/MaxHEN/MaxHEN_util_daemon.log", 8192)
        post_crash = self.tail_log("/data/MaxHEN/MaxHEN_crash.log", 8192)
        _, post_klog_d = self.get_json("/api/klog/tail")
        post_klog = post_klog_d.get("text", "") if isinstance(post_klog_d, dict) else ""

        def diff_lines(old: str, new: str):
            old_set = set(old.splitlines())
            return [l for l in new.splitlines() if l not in old_set]

        new_max = diff_lines(pre_max, post_max)
        new_util = diff_lines(pre_util, post_util)
        new_crash = diff_lines(pre_crash, post_crash)
        new_klog = diff_lines(pre_klog, post_klog)

        bad_max = [l for l in new_max if any(k in l for k in ("error:", "SIGSEGV", "SIGABRT", "ShellUI disconnected", "Rejected invalid"))]
        bad_klog = [l for l in new_klog if any(k in l for k in ("SIGSEGV", "SIGABRT", "Fatal", "panic"))]

        self.check(
            "LogAudit",
            "No new errors/crashes in logs",
            lambda: (len(bad_max) == 0 and len(new_crash) == 0 and len(bad_klog) == 0,
                     f"max_err={len(bad_max)} util_new={len(new_util)} crash_new={len(new_crash)} klog_bad={len(bad_klog)}"),
        )

        if bad_max or new_crash or bad_klog:
            print("\n--- New Log Anomalies ---")
            for l in bad_max + new_crash + bad_klog:
                print(" ", l)

        fails = [r for r in self.results if r[2] == "FAIL"]
        print(f"\nSummary: {len(self.results) - len(fails)}/{len(self.results)} passed, {len(fails)} failed.")
        return 1 if fails else 0


if __name__ == "__main__":
    host = sys.argv[1] if len(sys.argv) > 1 else "192.168.100.13"
    sys.exit(Suite(host).run())
