/* Host unit tests for libmax_settings schema (no PS5 SDK). */
#include "test_harness.h"
#include "browser_fullscreen.hpp"

#include <max/settings.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>

static std::string temp_ini_path() {
  char tmpl[] = "/tmp/max-settings-XXXXXX.ini";
  /* mkstemps needs suffix length 4 for ".ini" */
  int fd = mkstemps(tmpl, 4);
  if (fd < 0) {
    return {};
  }
  close(fd);
  unlink(tmpl); /* write fresh via settings_save_file */
  return std::string(tmpl);
}

/*
 * The serialized default names kLogLevelDefault, whose value follows the build
 * type: trace in a debug build (so a log-collection payload is verbose out of
 * the box) and info in release.
 */
static const char *default_level_name() {
  switch (max::kLogLevelDefault) {
  case max::kLogLevelOff:
    return "off";
  case max::kLogLevelError:
    return "error";
  case max::kLogLevelWarn:
    return "warn";
  case max::kLogLevelDebug:
    return "debug";
  case max::kLogLevelTrace:
    return "trace";
  default:
    return "info";
  }
}

static int test_defaults_and_serialize_keys(void) {
  max::Settings s{};
  std::string text = max::settings_serialize(s);

  TEST_ASSERT_TRUE(text.find("[meta]") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("schema_version=1") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("[toolbox]") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("language=system") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("[startup]") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("open_after_load=none") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("show_thanks=true") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("[logging]") != std::string::npos);
  TEST_ASSERT_TRUE(text.find(std::string("level=") + default_level_name()) !=
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("max_bytes=786432") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("temperature_threshold_celsius=77") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("resume_reinject_delay_seconds=10") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("[rest_mode]") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("stop_utility_daemon_on_entry") ==
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("close_running_game_on_entry") ==
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("[app_jailbreak]\n") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("[app_jailbreak]\n# enabled controls the App "
                                 "lifecycle and sandbox event listeners. "
                                 "When false,\n"
                                 "# MaxHEN does not register either listener.\n"
                                 "# Available values: true, false\n"
                                 "enabled=true\n") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("edge=top") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("align=center") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("font_size=medium") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("order=fps,cpu,gpu,memory,ip,fan") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(text.find("background=true") != std::string::npos);
  TEST_ASSERT_TRUE(
      text.find("exact_title_ids=ITEM00001,NPXS39041,PKGI13337,PKGI12345,"
                "TOOL00001") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("title_id_prefixes=LAPY") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("mirror=auto") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("memory_backend") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("[kstuff]\n") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("autoload=") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("[display]\n") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("unlock_hfr_vrr=false") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("force_120hz=false") != std::string::npos);
  return 0;
}

static int test_roundtrip_file(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  max::Settings in{};
  in.fan_threshold = 55;
  in.cheats_shortcut_opt = 2;
  in.startup_open_after_load = max::kStartupOpenHomeMenu;
  in.ui_lang = max::kUiLanguageEn;
  in.log_level = max::kLogLevelDebug;
  in.log_max_bytes = 2 * 1024 * 1024;

  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), in));

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));

  TEST_ASSERT_EQ_INT(55, out.fan_threshold);
  TEST_ASSERT_EQ_INT(2, out.cheats_shortcut_opt);
  TEST_ASSERT_EQ_INT(max::kStartupOpenHomeMenu,
                     out.startup_open_after_load);
  TEST_ASSERT_EQ_INT(max::kUiLanguageEn, out.ui_lang);
  TEST_ASSERT_EQ_INT(max::kLogLevelDebug, out.log_level);
  TEST_ASSERT_EQ_INT(2 * 1024 * 1024, out.log_max_bytes);
  TEST_ASSERT_EQ_INT(max::kSettingsSchemaVersion, out.schema_version);

  unlink(path.c_str());
  return 0;
}

static int test_missing_file_defaults(void) {
  max::Settings out{};
  out.fan_threshold = 1;
  TEST_ASSERT_TRUE(
      !max::settings_load_file("/tmp/max-settings-does-not-exist-xyz.ini",
                                 &out));
  /* load_file resets to defaults even on failure */
  TEST_ASSERT_EQ_INT(77, out.fan_threshold);
  return 0;
}

static int test_full_schema_roundtrip(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  max::Settings in{};
  in.startup_open_after_load = max::kStartupOpenHomeMenu;
  in.show_boot_thanks = false;
  in.cheats_mirror = max::kCheatsMirrorCnb;
  in.app_jailbreak_enabled = false;
  in.debug_app_jb_msg = true;
  in.display_tids = true;
  in.maxhen_game_opts = false;
  in.unlock_hfr_vrr = true;
  in.force_120hz = true;
  in.rest_mode_delay_seconds = 15;
  in.enable_fan_speed = true;
  in.fan_threshold = 90;
  in.overlay_enabled = false;
  in.overlay_background = false;
  in.overlay_ram = false;
  in.overlay_cpu = false;
  in.overlay_gpu = false;
  in.overlay_fps = false;
  in.overlay_ip = true;
  in.overlay_fan = true;
  in.all_cpu_usage = true;
  in.overlay_pos = 2;
  in.overlay_align = max::kOverlayAlignRight;
  in.overlay_font_size = max::kOverlayFontLarge;
  in.overlay_order = {max::kOverlayMetricFan, max::kOverlayMetricFps,
                      max::kOverlayMetricCpu, max::kOverlayMetricGpu,
                      max::kOverlayMetricMemory, max::kOverlayMetricIp};
  in.cheats_shortcut_opt = 4;
  in.toolbox_shortcut_opt = 2;
  in.ui_lang = max::kUiLanguageZhHans;
  in.app_jailbreak_allowlist.exact_title_ids = {};
  in.app_jailbreak_allowlist.exact_title_ids[0] = "ITEM00001";
  in.app_jailbreak_allowlist.exact_title_ids[1] = "CUSA12345";
  in.app_jailbreak_allowlist.exact_title_id_count = 2;
  in.app_jailbreak_allowlist.title_id_prefixes = {};
  in.app_jailbreak_allowlist.title_id_prefixes[0] = "TEST";
  in.app_jailbreak_allowlist.title_id_prefix_count = 1;

  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), in));
  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));

  TEST_ASSERT_EQ_INT(in.startup_open_after_load, out.startup_open_after_load);
  TEST_ASSERT_TRUE(out.show_boot_thanks == in.show_boot_thanks);
  TEST_ASSERT_TRUE(out.app_jailbreak_enabled == in.app_jailbreak_enabled);
  TEST_ASSERT_TRUE(out.debug_app_jb_msg == in.debug_app_jb_msg);
  TEST_ASSERT_TRUE(out.display_tids == in.display_tids);
  TEST_ASSERT_TRUE(out.maxhen_game_opts == in.maxhen_game_opts);
  TEST_ASSERT_TRUE(out.unlock_hfr_vrr == in.unlock_hfr_vrr);
  TEST_ASSERT_TRUE(out.force_120hz == in.force_120hz);
  TEST_ASSERT_EQ_U64(in.rest_mode_delay_seconds, out.rest_mode_delay_seconds);
  TEST_ASSERT_TRUE(out.enable_fan_speed == in.enable_fan_speed);
  TEST_ASSERT_EQ_INT(in.fan_threshold, out.fan_threshold);
  TEST_ASSERT_TRUE(out.overlay_enabled == in.overlay_enabled);
  TEST_ASSERT_TRUE(out.overlay_background == in.overlay_background);
  TEST_ASSERT_TRUE(out.overlay_ram == in.overlay_ram);
  TEST_ASSERT_TRUE(out.overlay_cpu == in.overlay_cpu);
  TEST_ASSERT_TRUE(out.overlay_gpu == in.overlay_gpu);
  TEST_ASSERT_TRUE(out.overlay_fps == in.overlay_fps);
  TEST_ASSERT_TRUE(out.overlay_ip == in.overlay_ip);
  TEST_ASSERT_TRUE(out.overlay_fan == in.overlay_fan);
  TEST_ASSERT_TRUE(out.all_cpu_usage == in.all_cpu_usage);
  TEST_ASSERT_EQ_INT(in.overlay_pos, out.overlay_pos);
  TEST_ASSERT_EQ_INT(in.overlay_align, out.overlay_align);
  TEST_ASSERT_EQ_INT(in.overlay_font_size, out.overlay_font_size);
  TEST_ASSERT_EQ_INT(in.overlay_order[0], out.overlay_order[0]);
  TEST_ASSERT_EQ_INT(in.overlay_order[1], out.overlay_order[1]);
  TEST_ASSERT_EQ_INT(in.overlay_order[5], out.overlay_order[5]);
  TEST_ASSERT_EQ_INT(in.cheats_shortcut_opt, out.cheats_shortcut_opt);
  TEST_ASSERT_EQ_INT(in.toolbox_shortcut_opt, out.toolbox_shortcut_opt);
  TEST_ASSERT_EQ_INT(in.ui_lang, out.ui_lang);
  TEST_ASSERT_EQ_INT(in.cheats_mirror, out.cheats_mirror);
  TEST_ASSERT_EQ_U64(
      in.app_jailbreak_allowlist.exact_title_id_count,
      out.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_STREQ(
      "ITEM00001", out.app_jailbreak_allowlist.exact_title_ids[0].c_str());
  TEST_ASSERT_STREQ(
      "CUSA12345", out.app_jailbreak_allowlist.exact_title_ids[1].c_str());
  TEST_ASSERT_EQ_U64(
      1, out.app_jailbreak_allowlist.title_id_prefix_count);
  TEST_ASSERT_STREQ(
      "TEST", out.app_jailbreak_allowlist.title_id_prefixes[0].c_str());

  unlink(path.c_str());
  return 0;
}

static int test_partial_ini_keeps_defaults(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());
  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[rest_mode]\n"
        "stop_utility_daemon_on_entry=true\n"
        "close_running_game_on_entry=true\n",
        f);
  fclose(f);

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  /* Removed keys are ignored; unspecified keys stay at defaults. */
  TEST_ASSERT_EQ_INT(max::kStartupOpenNone, out.startup_open_after_load);
  TEST_ASSERT_TRUE(out.show_boot_thanks);
  TEST_ASSERT_EQ_INT(77, out.fan_threshold);
  TEST_ASSERT_TRUE(out.overlay_enabled);
  TEST_ASSERT_TRUE(out.overlay_background);
  TEST_ASSERT_TRUE(out.app_jailbreak_enabled);
  TEST_ASSERT_TRUE(!out.unlock_hfr_vrr);
  TEST_ASSERT_TRUE(!out.force_120hz);
  TEST_ASSERT_EQ_U64(10, out.rest_mode_delay_seconds);
  TEST_ASSERT_EQ_INT(max::kCheatsMirrorAuto, out.cheats_mirror);
  TEST_ASSERT_EQ_U64(5, out.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_STREQ("ITEM00001",
                    out.app_jailbreak_allowlist.exact_title_ids[0].c_str());
  TEST_ASSERT_EQ_U64(1, out.app_jailbreak_allowlist.title_id_prefix_count);
  TEST_ASSERT_STREQ("LAPY",
                    out.app_jailbreak_allowlist.title_id_prefixes[0].c_str());

  unlink(path.c_str());
  return 0;
}

static int test_startup_open_after_load_parse_policy(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[startup]\n"
        "open_after_load=home_menu\n",
        f);
  fclose(f);

  max::Settings configured{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &configured));
  TEST_ASSERT_EQ_INT(max::kStartupOpenHomeMenu,
                     configured.startup_open_after_load);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[startup]\n"
        "open_after_load=settings\n",
        f);
  fclose(f);

  max::Settings invalid{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &invalid));
  TEST_ASSERT_EQ_INT(max::kStartupOpenNone, invalid.startup_open_after_load);

  unlink(path.c_str());
  return 0;
}

static int test_rest_mode_delay_parse_policy(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[rest_mode]\n"
        "resume_reinject_delay_seconds=0\n",
        f);
  fclose(f);
  max::Settings zero{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &zero));
  TEST_ASSERT_EQ_U64(0, zero.rest_mode_delay_seconds);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[rest_mode]\n"
        "resume_reinject_delay_seconds=255\n",
        f);
  fclose(f);
  max::Settings max{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &max));
  TEST_ASSERT_EQ_U64(255, max.rest_mode_delay_seconds);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[rest_mode]\n"
        "resume_reinject_delay_seconds=256\n",
        f);
  fclose(f);
  max::Settings invalid{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &invalid));
  TEST_ASSERT_EQ_U64(10, invalid.rest_mode_delay_seconds);

  unlink(path.c_str());
  return 0;
}

static int test_serialize_contains_overlay_keys(void) {
  max::Settings s{};
  s.overlay_enabled = false;
  s.overlay_background = false;
  s.overlay_ip = true;
  s.all_cpu_usage = true;
  s.overlay_pos = 2;
  std::string text = max::settings_serialize(s);
  TEST_ASSERT_TRUE(text.find("overlay_fps=") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("show_fps=") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("enabled=false") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("background=false") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("show_ip_address=true") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("cpu_usage_mode=per_core") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("edge=bottom") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("font_size=medium") != std::string::npos);
  TEST_ASSERT_TRUE(text.find("order=fps,cpu,gpu,memory,ip,fan") !=
                   std::string::npos);
  return 0;
}

static int test_empty_file_loads_defaults(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());
  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fclose(f);

  max::Settings out{};
  /* empty file: load may succeed or fall back — either way defaults applied */
  (void)max::settings_load_file(path.c_str(), &out);
  TEST_ASSERT_EQ_INT(77, out.fan_threshold);
  unlink(path.c_str());
  return 0;
}

static int test_app_jailbreak_allowlist_parse_policy(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[app_jailbreak]\n"
        "enabled=false\n"
        "exact_title_ids=CUSA12345, CUSA12345, TEST00001\n"
        "title_id_prefixes=ABCD,TEST\n",
        f);
  fclose(f);

  max::Settings configured{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &configured));
  TEST_ASSERT_TRUE(!configured.app_jailbreak_enabled);
  TEST_ASSERT_EQ_U64(
      2, configured.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_STREQ(
      "CUSA12345",
      configured.app_jailbreak_allowlist.exact_title_ids[0].c_str());
  TEST_ASSERT_STREQ(
      "TEST00001",
      configured.app_jailbreak_allowlist.exact_title_ids[1].c_str());
  TEST_ASSERT_EQ_U64(
      2, configured.app_jailbreak_allowlist.title_id_prefix_count);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[app_jailbreak]\n"
        "exact_title_ids=none\n"
        "title_id_prefixes=none\n",
        f);
  fclose(f);

  max::Settings disabled{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &disabled));
  TEST_ASSERT_EQ_U64(0,
                     disabled.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_EQ_U64(0,
                     disabled.app_jailbreak_allowlist.title_id_prefix_count);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[app_jailbreak]\n"
        "exact_title_ids=ITEM00001,*\n"
        "title_id_prefixes=*\n",
        f);
  fclose(f);

  max::Settings invalid{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &invalid));
  /* Invalid replacement values retain the compiled safe defaults. */
  TEST_ASSERT_EQ_U64(5,
                     invalid.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_STREQ(
      "ITEM00001", invalid.app_jailbreak_allowlist.exact_title_ids[0].c_str());
  TEST_ASSERT_EQ_U64(1,
                     invalid.app_jailbreak_allowlist.title_id_prefix_count);
  TEST_ASSERT_STREQ(
      "LAPY", invalid.app_jailbreak_allowlist.title_id_prefixes[0].c_str());

  unlink(path.c_str());
  return 0;
}

static int test_settings_store_snapshot_update(void) {
  max::SettingsStore store;
  max::Settings a = store.snapshot();
  TEST_ASSERT_EQ_INT(77, a.fan_threshold);

  store.update([](max::Settings &s) {
    s.fan_threshold = 60;
    s.enable_fan_speed = true;
  });
  max::Settings b = store.snapshot();
  TEST_ASSERT_EQ_INT(60, b.fan_threshold);
  TEST_ASSERT_TRUE(b.enable_fan_speed);

  max::Settings c{};
  c.overlay_ip = true;
  store.store(c);
  max::Settings d = store.snapshot();
  TEST_ASSERT_TRUE(d.overlay_ip);
  TEST_ASSERT_TRUE(d.enable_fan_speed == false); /* full replace */
  return 0;
}

static int test_config_stamp_and_atomic_replace(void) {
  const std::string missing = "/tmp/max-settings-stamp-missing-xyz.ini";
  unlink(missing.c_str());
  TEST_ASSERT_TRUE(!max::settings_stat_stamp(missing.c_str()).exists());

  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  max::Settings s1{};
  s1.fan_threshold = 60;
  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), s1));
  const max::SettingsFileStamp stamp1 = max::settings_stat_stamp(path.c_str());
  TEST_ASSERT_TRUE(stamp1.exists());

  /* Atomic tmp+rename within the same second must still change inode/mtime_nsec! */
  max::Settings s2 = s1;
  s2.fan_threshold = 65;
  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), s2));
  const max::SettingsFileStamp stamp2 = max::settings_stat_stamp(path.c_str());
  TEST_ASSERT_TRUE(stamp2.exists());
  TEST_ASSERT_TRUE(!(stamp1 == stamp2));

  unlink(path.c_str());
  return 0;
}

static int test_diff_and_patch_preserves_external_edits(void) {
  /* ShellUI holds an older baseline without the user's FTP allowlist edit. */
  max::Settings ui_before{};
  max::Settings ui_after = ui_before;
  ui_after.unlock_hfr_vrr = true;
  ui_after.force_120hz = true;
  max::overlay_move_metric(ui_after.overlay_order, max::kOverlayMetricFan, 1);

  const auto diff = max::settings_diff_kv(ui_before, ui_after);
  TEST_ASSERT_EQ_U64(3, diff.size());

  /* Meanwhile on disk, the user edited exact_title_ids via FTP. */
  max::Settings disk_state{};
  disk_state.app_jailbreak_allowlist.exact_title_ids[0] = "CUSA77777";
  disk_state.app_jailbreak_allowlist.exact_title_id_count = 1;
  disk_state.fan_threshold = 63;

  TEST_ASSERT_TRUE(max::settings_apply_kv_pairs(&disk_state, diff));
  TEST_ASSERT_TRUE(disk_state.unlock_hfr_vrr);
  TEST_ASSERT_TRUE(disk_state.force_120hz);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFan, disk_state.overlay_order[0]);
  TEST_ASSERT_EQ_U64(1, disk_state.app_jailbreak_allowlist.exact_title_id_count);
  TEST_ASSERT_STREQ("CUSA77777",
                    disk_state.app_jailbreak_allowlist.exact_title_ids[0].c_str());
  TEST_ASSERT_EQ_INT(63, disk_state.fan_threshold);

  /* Unknown keys must be rejected cleanly without mutating target. */
  const std::vector<max::SettingsKeyValue> bad = {{"bogus.key", "1"}};
  TEST_ASSERT_TRUE(!max::settings_apply_kv_pairs(&disk_state, bad));
  return 0;
}

static int test_seqlock_shm_concurrent_publish_and_read(void) {
  char tmpl[] = "/tmp/max-settings-shm-XXXXXX";
  const int fd = mkstemp(tmpl);
  TEST_ASSERT_TRUE(fd >= 0);
  close(fd);
  unlink(tmpl);

  max::settings_shm_set_path_for_test(tmpl);

  max::Settings initial{};
  initial.fan_threshold = 50;
  initial.app_jailbreak_allowlist.exact_title_ids[0] = "CUSA00050";
  initial.app_jailbreak_allowlist.exact_title_id_count = 1;
  uint64_t gen0 = 0;
  TEST_ASSERT_TRUE(max::settings_shm_publish(initial, &gen0));
  TEST_ASSERT_EQ_U64(1, gen0);

  std::atomic<bool> done{false};
  std::atomic<int> tear_errors{0};

  auto reader_fn = [&]() {
    uint64_t last_seen = 0;
    while (!done.load(std::memory_order_acquire)) {
      max::Settings snap{};
      uint64_t gen = 0;
      if (!max::settings_shm_read(&snap, &gen)) {
        tear_errors.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      if (gen < last_seen) {
        tear_errors.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      last_seen = gen;
      char expected_tid[16]{};
      std::snprintf(expected_tid, sizeof(expected_tid), "CUSA%05d",
                    snap.fan_threshold);
      if (snap.app_jailbreak_allowlist.exact_title_ids[0] !=
          std::string_view(expected_tid)) {
        tear_errors.fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
  };

  std::thread r1(reader_fn);
  std::thread r2(reader_fn);

  for (int i = 1; i <= 300; ++i) {
    max::Settings next{};
    next.fan_threshold = 10 + (i % 80);
    char tid[16]{};
    std::snprintf(tid, sizeof(tid), "CUSA%05d", next.fan_threshold);
    next.app_jailbreak_allowlist.exact_title_ids[0] = tid;
    next.app_jailbreak_allowlist.exact_title_id_count = 1;
    uint64_t out_gen = 0;
    if (!max::settings_shm_publish(next, &out_gen)) {
      tear_errors.fetch_add(1, std::memory_order_relaxed);
      break;
    }
  }

  done.store(true, std::memory_order_release);
  r1.join();
  r2.join();

  uint64_t final_gen = 0;
  const max::Settings final_snap = max::settings_current(&final_gen);
  max::settings_shm_set_path_for_test(nullptr);
  unlink(tmpl);

  TEST_ASSERT_EQ_INT(0, tear_errors.load());
  TEST_ASSERT_EQ_U64(301, final_gen);
  TEST_ASSERT_EQ_INT(10 + (300 % 80), final_snap.fan_threshold);
  return 0;
}

/* An unrecognised level must fall back to the default, not to off. */
static int test_log_level_invalid_falls_back(void) {
  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[logging]\nlevel=verbose\n", f);
  fclose(f);

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kLogLevelDefault, out.log_level);

  unlink(path.c_str());
  return 0;
}

/* max_bytes takes raw bytes or a k/m suffix, and is clamped rather than
 * rejected: a hand-edited config must never yield a 0-byte cap (which the
 * logger would read as "disable rotation") or an absurd one. */
static int test_log_max_bytes_parse_policy(void) {
  struct Case {
    const char *text;
    int want;
  };
  const Case cases[] = {
      {"262144", 262144},
      {"786432", max::kLogMaxBytesDefault},
      {"512k", 512 * 1024},
      {"2m", 2 * 1024 * 1024},
      {"1", max::kLogMaxBytesMin},          /* below floor -> floor */
      {"65535", max::kLogMaxBytesMin},
      {"0", max::kLogMaxBytesDefault},      /* 0 means "default" */
      {"-5", max::kLogMaxBytesDefault},
      {"999999999", max::kLogMaxBytesMax},  /* above ceiling -> ceiling */
      {"512m", max::kLogMaxBytesMax},
      {"verbose", max::kLogMaxBytesDefault}, /* unparseable */
      {"12x", max::kLogMaxBytesDefault},     /* junk suffix */
  };

  for (const Case &c : cases) {
    const std::string path = temp_ini_path();
    TEST_ASSERT_TRUE(!path.empty());

    FILE *f = fopen(path.c_str(), "w");
    TEST_ASSERT_TRUE(f != nullptr);
    fprintf(f, "[meta]\nschema_version=1\n\n[logging]\nmax_bytes=%s\n", c.text);
    fclose(f);

    max::Settings out{};
    TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
    TEST_ASSERT_EQ_INT(c.want, out.log_max_bytes);

    unlink(path.c_str());
  }
  return 0;
}

/* A config that predates the key must keep the default rather than land on 0. */
static int test_log_max_bytes_absent_keeps_default(void) {
  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[logging]\nlevel=debug\n", f);
  fclose(f);

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kLogLevelDebug, out.log_level);
  TEST_ASSERT_EQ_INT(max::kLogMaxBytesDefault, out.log_max_bytes);

  unlink(path.c_str());
  return 0;
}

static int test_language_ar_roundtrip(void) {
  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  max::Settings in{};
  in.ui_lang = max::kUiLanguageAr;
  TEST_ASSERT_TRUE(max::settings_serialize(in).find("language=ar") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), in));

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kUiLanguageAr, out.ui_lang);

  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[toolbox]\nlanguage=ar-SA\n", f);
  fclose(f);
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kUiLanguageAr, out.ui_lang);

  unlink(path.c_str());
  return 0;
}

static int test_language_new_locales_roundtrip(void) {
  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  struct {
    int value;
    const char *canonical;
    const char *alias;
  } const cases[] = {
      {max::kUiLanguageZhHant, "zh-Hant", "zh-TW"},
      {max::kUiLanguageJa, "ja", "ja-JP"},
      {max::kUiLanguageFr, "fr", "fr-FR"},
      {max::kUiLanguageDe, "de", "deutsch"},
      {max::kUiLanguageKo, "ko", "ko-KR"},
      {max::kUiLanguageEs, "es", "es-MX"},
      {max::kUiLanguagePtBr, "pt-BR", "portuguese"},
      {max::kUiLanguageIt, "it", "italiano"},
      {max::kUiLanguageRu, "ru", "ru-RU"},
      {max::kUiLanguagePl, "pl", "polski"},
      {max::kUiLanguageTh, "th", "thai"},
      {max::kUiLanguageNl, "nl", "nederlands"},
      {max::kUiLanguageFi, "fi", "finnish"},
      {max::kUiLanguageSv, "sv", "swedish"},
      {max::kUiLanguageDa, "da", "danish"},
      {max::kUiLanguageNo, "no", "norsk"},
      {max::kUiLanguageTr, "tr", "turkish"},
      {max::kUiLanguageCs, "cs", "czech"},
      {max::kUiLanguageHu, "hu", "magyar"},
      {max::kUiLanguageEl, "el", "greek"},
      {max::kUiLanguageRo, "ro", "romanian"},
      {max::kUiLanguageVi, "vi", "vietnamese"},
      {max::kUiLanguageId, "id", "indonesia"},
      {max::kUiLanguageUk, "uk", "ukrainian"},
      {max::kUiLanguagePtPt, "pt-PT", "pt-pt"},
  };

  for (const auto &c : cases) {
    max::Settings in{};
    in.ui_lang = c.value;
    const std::string text = max::settings_serialize(in);
    TEST_ASSERT_TRUE(text.find(std::string("language=") + c.canonical) !=
                     std::string::npos);
    TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), in));

    max::Settings out{};
    TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
    TEST_ASSERT_EQ_INT(c.value, out.ui_lang);

    FILE *f = fopen(path.c_str(), "w");
    TEST_ASSERT_TRUE(f != nullptr);
    fprintf(f, "[meta]\nschema_version=1\n\n[toolbox]\nlanguage=%s\n",
            c.alias);
    fclose(f);
    TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
    TEST_ASSERT_EQ_INT(c.value, out.ui_lang);
  }

  unlink(path.c_str());
  return 0;
}

static int test_legacy_kstuff_section_is_ignored(void) {
  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());
  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\n"
        "schema_version=1\n"
        "\n[toolbox]\n"
        "language=zh-Hans\n"
        "\n[kstuff]\n"
        "autoload=true\n",
        f);
  fclose(f);

  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kUiLanguageZhHans, out.ui_lang);
  TEST_ASSERT_TRUE(max::settings_serialize(out).find("[kstuff]\n") ==
                   std::string::npos);

  unlink(path.c_str());
  return 0;
}

static int test_clamp_fan_threshold(void) {
  TEST_ASSERT_EQ_INT(max::kFanAutomaticThresholdCelsius,
                     max::Settings{}.fan_threshold);
  TEST_ASSERT_EQ_INT(max::kFanThresholdMinCelsius,
                     max::clamp_fan_threshold(-5));
  TEST_ASSERT_EQ_INT(max::kFanThresholdMinCelsius,
                     max::clamp_fan_threshold(max::kFanThresholdMinCelsius));
  TEST_ASSERT_EQ_INT(max::kFanAutomaticThresholdCelsius,
                     max::clamp_fan_threshold(
                         max::kFanAutomaticThresholdCelsius));
  TEST_ASSERT_EQ_INT(max::kFanThresholdMaxCelsius,
                     max::clamp_fan_threshold(max::kFanThresholdMaxCelsius));
  TEST_ASSERT_EQ_INT(max::kFanThresholdMaxCelsius,
                     max::clamp_fan_threshold(140));
  return 0;
}

static int test_overlay_edge_and_align(void) {
  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());

  struct {
    const char *edge;
    int expected_pos;
    const char *edge_canonical;
  } const edges[] = {
      {"top", 0, "top"},
      {"bottom", 2, "bottom"},
  };
  for (const auto &c : edges) {
    FILE *f = fopen(path.c_str(), "w");
    TEST_ASSERT_TRUE(f != nullptr);
    fprintf(f, "[meta]\nschema_version=1\n\n[overlay]\nedge=%s\n", c.edge);
    fclose(f);
    max::Settings out{};
    TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
    TEST_ASSERT_EQ_INT(c.expected_pos, out.overlay_pos);
    TEST_ASSERT_EQ_INT(max::kOverlayAlignCenter, out.overlay_align);
    TEST_ASSERT_TRUE(max::settings_serialize(out).find(
                         std::string("edge=") + c.edge_canonical) !=
                     std::string::npos);
  }

  struct {
    const char *align;
    int expected;
    const char *canonical;
  } const aligns[] = {
      {"left", max::kOverlayAlignLeft, "left"},
      {"center", max::kOverlayAlignCenter, "center"},
      {"right", max::kOverlayAlignRight, "right"},
  };
  for (const auto &c : aligns) {
    FILE *f = fopen(path.c_str(), "w");
    TEST_ASSERT_TRUE(f != nullptr);
    fprintf(f,
            "[meta]\nschema_version=1\n\n[overlay]\nedge=top\nalign=%s\n",
            c.align);
    fclose(f);
    max::Settings out{};
    TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
    TEST_ASSERT_EQ_INT(0, out.overlay_pos);
    TEST_ASSERT_EQ_INT(c.expected, out.overlay_align);
    TEST_ASSERT_TRUE(max::settings_serialize(out).find(
                         std::string("align=") + c.canonical) !=
                     std::string::npos);
  }

  unlink(path.c_str());
  return 0;
}

static int test_overlay_font_and_order(void) {
  TEST_ASSERT_EQ_INT(max::kOverlayFontPtMedium,
                     max::overlay_font_pt(max::kOverlayFontMedium));
  TEST_ASSERT_EQ_INT(max::kOverlayFontPtSmall,
                     max::overlay_font_pt(max::kOverlayFontSmall));
  TEST_ASSERT_EQ_INT(max::kOverlayFontPtLarge,
                     max::overlay_font_pt(max::kOverlayFontLarge));
  TEST_ASSERT_STREQ("medium", max::overlay_font_size_name(
                                  max::kOverlayFontMedium));
  TEST_ASSERT_STREQ("fps", max::overlay_metric_name(max::kOverlayMetricFps));
  TEST_ASSERT_STREQ("memory",
                    max::overlay_metric_name(max::kOverlayMetricMemory));

  max::Settings s{};
  TEST_ASSERT_EQ_INT(1, max::overlay_metric_position(s.overlay_order,
                                                       max::kOverlayMetricFps));
  TEST_ASSERT_EQ_INT(6, max::overlay_metric_position(s.overlay_order,
                                                       max::kOverlayMetricFan));
  max::overlay_move_metric(s.overlay_order, max::kOverlayMetricFan, 1);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFan, s.overlay_order[0]);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFps, s.overlay_order[1]);
  TEST_ASSERT_EQ_INT(1, max::overlay_metric_position(s.overlay_order,
                                                       max::kOverlayMetricFan));
  max::overlay_move_metric(s.overlay_order, max::kOverlayMetricFps, 6);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFps, s.overlay_order[5]);

  std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());
  FILE *f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[overlay]\n"
        "font_size=large\norder=fan,ip,ram\n",
        f);
  fclose(f);
  max::Settings out{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &out));
  TEST_ASSERT_EQ_INT(max::kOverlayFontLarge, out.overlay_font_size);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFan, out.overlay_order[0]);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricIp, out.overlay_order[1]);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricMemory, out.overlay_order[2]);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFps, out.overlay_order[3]);
  TEST_ASSERT_TRUE(max::settings_serialize(out).find("font_size=large") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(max::settings_serialize(out).find(
                       "order=fan,ip,memory,fps,cpu,gpu") != std::string::npos);

  f = fopen(path.c_str(), "w");
  TEST_ASSERT_TRUE(f != nullptr);
  fputs("[meta]\nschema_version=1\n\n[overlay]\nfont_size=tiny\norder=\n", f);
  fclose(f);
  max::Settings invalid{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &invalid));
  TEST_ASSERT_EQ_INT(max::kOverlayFontMedium, invalid.overlay_font_size);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFps, invalid.overlay_order[0]);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricFan, invalid.overlay_order[5]);

  unlink(path.c_str());
  return 0;
}

static int test_overlay_time_and_ntp_sync(void) {
  max::Settings d;
  TEST_ASSERT_TRUE(d.overlay_time);
  TEST_ASSERT_TRUE(d.ntp_auto_sync);
  TEST_ASSERT_EQ_INT(7, max::kOverlayMetricCount);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricTime, d.overlay_order[6]);

  const std::string path = temp_ini_path();
  max::Settings s = d;
  s.overlay_time = false;
  s.ntp_auto_sync = false;
  s.overlay_order = {max::kOverlayMetricTime, max::kOverlayMetricFps,
                     max::kOverlayMetricCpu,  max::kOverlayMetricGpu,
                     max::kOverlayMetricMemory, max::kOverlayMetricIp,
                     max::kOverlayMetricFan};
  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), s));

  max::Settings loaded;
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &loaded));
  TEST_ASSERT_TRUE(!loaded.overlay_time);
  TEST_ASSERT_TRUE(!loaded.ntp_auto_sync);
  TEST_ASSERT_EQ_INT(max::kOverlayMetricTime, loaded.overlay_order[0]);

  const std::string ini = max::settings_serialize(loaded);
  TEST_ASSERT_TRUE(ini.find("show_time=false") != std::string::npos);
  TEST_ASSERT_TRUE(ini.find("ntp_auto_sync=false") != std::string::npos);
  TEST_ASSERT_TRUE(ini.find("order=time,fps,cpu,gpu,memory,ip,fan") !=
                   std::string::npos);

  const auto diff = max::settings_diff_kv(d, loaded);
  bool saw_show_time = false;
  bool saw_ntp = false;
  for (const auto &kv : diff) {
    if (kv.key == "overlay.show_time" && kv.value == "false")
      saw_show_time = true;
    if (kv.key == "general.ntp_auto_sync" && kv.value == "false")
      saw_ntp = true;
  }
  TEST_ASSERT_TRUE(saw_show_time);
  TEST_ASSERT_TRUE(saw_ntp);

  max::Settings patched = loaded;
  TEST_ASSERT_TRUE(max::settings_apply_kv_pairs(
      &patched,
      {{"overlay.show_time", "1"}, {"general.ntp_auto_sync", "1"}}));
  TEST_ASSERT_TRUE(patched.overlay_time);
  TEST_ASSERT_TRUE(patched.ntp_auto_sync);

  TEST_ASSERT_TRUE(!d.power_skip_rest);
  TEST_ASSERT_TRUE(!d.debug_no_rest);
  TEST_ASSERT_TRUE(max::settings_apply_kv_pairs(
      &patched, {{"power.skip_rest", "1"}, {"debug.no_rest", "1"}}));
  TEST_ASSERT_TRUE(patched.power_skip_rest);
  TEST_ASSERT_TRUE(patched.debug_no_rest);

  unlink(path.c_str());
  return 0;
}

static int test_browser_fullscreen_setting_roundtrip(void) {
  max::Settings def{};
  TEST_ASSERT_TRUE(!def.browser_fullscreen);

  const std::string path = temp_ini_path();
  TEST_ASSERT_TRUE(!path.empty());
  def.browser_fullscreen = true;
  TEST_ASSERT_TRUE(max::settings_save_file(path.c_str(), def));

  max::Settings loaded{};
  TEST_ASSERT_TRUE(max::settings_load_file(path.c_str(), &loaded));
  TEST_ASSERT_TRUE(loaded.browser_fullscreen);

  max::Settings orig{};
  const std::vector<max::SettingsKeyValue> kvs =
      max::settings_diff_kv(orig, loaded);
  bool found = false;
  for (const auto &kv : kvs) {
    if (kv.key == "general.browser_fullscreen" && kv.value == "true")
      found = true;
  }
  TEST_ASSERT_TRUE(found);
  unlink(path.c_str());

  const auto st0 = max::daemon::get_browser_fullscreen_status();
  TEST_ASSERT_TRUE(!st0.supported);
  TEST_ASSERT_TRUE(!st0.in_progress);
  const auto st1 = max::daemon::apply_browser_fullscreen(false);
  TEST_ASSERT_TRUE(!st1.ok);
  TEST_ASSERT_TRUE(!st1.supported);
  TEST_ASSERT_TRUE(!st1.message.empty());
  const auto st2 = max::daemon::apply_browser_fullscreen(true);
  TEST_ASSERT_TRUE(!st2.ok);
  TEST_ASSERT_TRUE(!st2.supported);
  return 0;
}

extern "C" int test_settings_suite(void) {
  int failures = 0;
  failures += max_test_run("settings_defaults_serialize", test_defaults_and_serialize_keys);
  failures += max_test_run("settings_roundtrip_file", test_roundtrip_file);
  failures += max_test_run("settings_missing_file_defaults", test_missing_file_defaults);
  failures += max_test_run("settings_full_schema_roundtrip", test_full_schema_roundtrip);
  failures += max_test_run("settings_partial_ini_defaults", test_partial_ini_keeps_defaults);
  failures += max_test_run("settings_startup_open_after_load",
                             test_startup_open_after_load_parse_policy);
  failures += max_test_run("settings_rest_mode_delay",
                             test_rest_mode_delay_parse_policy);
  failures += max_test_run("settings_serialize_overlay_keys", test_serialize_contains_overlay_keys);
  failures += max_test_run("settings_overlay_edge_and_align",
                             test_overlay_edge_and_align);
  failures += max_test_run("settings_overlay_font_and_order",
                             test_overlay_font_and_order);
  failures += max_test_run("settings_empty_file_defaults", test_empty_file_loads_defaults);
  failures += max_test_run("settings_app_jailbreak_allowlist",
                             test_app_jailbreak_allowlist_parse_policy);
  failures += max_test_run("settings_store_snapshot_update",
                             test_settings_store_snapshot_update);
  failures += max_test_run("settings_config_stamp_atomic_replace",
                             test_config_stamp_and_atomic_replace);
  failures += max_test_run("settings_diff_and_patch_merge",
                             test_diff_and_patch_preserves_external_edits);
  failures += max_test_run("settings_seqlock_shm_concurrency",
                             test_seqlock_shm_concurrent_publish_and_read);
  failures += max_test_run("settings_log_level_invalid",
                             test_log_level_invalid_falls_back);
  failures += max_test_run("settings_log_max_bytes_policy",
                             test_log_max_bytes_parse_policy);
  failures += max_test_run("settings_log_max_bytes_absent",
                             test_log_max_bytes_absent_keeps_default);
  failures += max_test_run("settings_language_ar", test_language_ar_roundtrip);
  failures += max_test_run("settings_language_new_locales",
                             test_language_new_locales_roundtrip);
  failures += max_test_run("settings_legacy_kstuff_section_ignored",
                             test_legacy_kstuff_section_is_ignored);
  failures += max_test_run("settings_clamp_fan_threshold",
                             test_clamp_fan_threshold);
  failures += max_test_run("settings_overlay_time_and_ntp_sync",
                             test_overlay_time_and_ntp_sync);
  failures += max_test_run("settings_browser_fullscreen_roundtrip",
                             test_browser_fullscreen_setting_roundtrip);
  return failures;
}
