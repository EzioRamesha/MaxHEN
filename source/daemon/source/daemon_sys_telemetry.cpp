/* Copyright (C) 2026 MaxHEN */
#include "daemon_sys_telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace max::daemon::telemetry {
namespace {

std::mutex g_mu;
ClocksSnapshot g_clocks{};
VmStatsSnapshot g_vm{};
GameThermalPeak g_peak{};
bool g_awaiting_bapm_row = false;
char g_carry[512]{};
size_t g_carry_len = 0;

uint64_t mono_ms() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

std::string_view strip_klog_prefix(std::string_view line) noexcept {
  if (line.size() >= 3 && line[0] == '<') {
    const size_t gt = line.find('>');
    if (gt != std::string_view::npos && gt <= 5)
      line.remove_prefix(gt + 1);
  }
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
    line.remove_prefix(1);
  while (!line.empty() &&
         (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
    line.remove_suffix(1);
  }
  return line;
}

const char *skip_ws(const char *p) noexcept {
  while (*p == ' ' || *p == '\t')
    ++p;
  return p;
}

bool parse_bapm_row(const char *line, ClocksSnapshot &out) noexcept {
  // Expected: 8x cpu_mhz, hlt, genX, gfx, fclk, uclk, id_hex, fan, on/off
  uint16_t c[8]{};
  unsigned hlt = 0, gfx = 0, fclk = 0, uclk = 0, fan = 0;
  char gen[12]{};
  char id[20]{};
  char bapm[8]{};
  const int n = std::sscanf(
      line,
      "%hu %hu %hu %hu %hu %hu %hu %hu %u %11s %u %u %u %19s %u %7s",
      &c[0], &c[1], &c[2], &c[3], &c[4], &c[5], &c[6], &c[7], &hlt, gen, &gfx,
      &fclk, &uclk, id, &fan, bapm);
  if (n < 15)
    return false;
  out.valid = true;
  for (size_t i = 0; i < 8; ++i)
    out.cpu_mhz[i] = c[i];
  out.halt = static_cast<uint8_t>(hlt);
  std::snprintf(out.pcie_gen, sizeof(out.pcie_gen), "%s", gen);
  out.gfx_mhz = static_cast<uint16_t>(gfx);
  out.fclk_mhz = static_cast<uint16_t>(fclk);
  out.uclk_mhz = static_cast<uint16_t>(uclk);
  out.bapm_on = (std::strcmp(bapm, "on") == 0);
  out.seen_ms = mono_ms();
  return true;
}

void parse_vm_stats(const char *vm) noexcept {
  if (const char *q = std::strstr(vm, "RSS "))
    (void)std::sscanf(q + 4, "%lf", &g_vm.rss_mb);
  if (const char *q = std::strstr(vm, "kernel "))
    (void)std::sscanf(q + 7, "%lf", &g_vm.kernel_mb);
  if (const char *q = std::strstr(vm, "wire count "))
    (void)std::sscanf(q + 11, "%lf", &g_vm.wire_mb);
  if (const char *q = std::strstr(vm, "swap out "))
    (void)std::sscanf(q + 9, "%lf", &g_vm.swap_mb);
  if (const char *q = std::strstr(vm, "page table CPU ")) {
    (void)std::sscanf(q + 15, "%d/%d GPU %d/%d", &g_vm.pt_cpu_used,
                      &g_vm.pt_cpu_total, &g_vm.pt_gpu_used,
                      &g_vm.pt_gpu_total);
  }
  g_vm.valid = true;
  g_vm.seen_ms = mono_ms();
}

void process_line_locked(std::string_view raw) noexcept {
  const std::string_view line = strip_klog_prefix(raw);
  if (line.empty())
    return;

  char buf[512];
  const size_t n = std::min(line.size(), sizeof(buf) - 1);
  std::memcpy(buf, line.data(), n);
  buf[n] = '\0';

  if (g_awaiting_bapm_row) {
    g_awaiting_bapm_row = false;
    ClocksSnapshot parsed{};
    if (parse_bapm_row(skip_ws(buf), parsed)) {
      g_clocks = parsed;
      return;
    }
  }

  if (std::strstr(buf, "FAN BAPM") != nullptr &&
      std::strstr(buf, "GFX") != nullptr) {
    g_awaiting_bapm_row = true;
    return;
  }

  if (const char *vm = std::strstr(buf, "VM Stats: ")) {
    parse_vm_stats(vm + 10);
    return;
  }

  if (const char *pm = std::strstr(buf, "Power Mode Change: ")) {
    std::snprintf(g_vm.power_mode, sizeof(g_vm.power_mode), "%s", pm + 19);
    g_vm.valid = true;
    g_vm.seen_ms = mono_ms();
  }
}

void update_suggestion(GameThermalPeak &p) noexcept {
  const int hot = std::max(p.peak_cpu_c, p.peak_soc_c);
  if (hot >= 80) {
    p.suggested_threshold_c = 58;
    p.suggestion_label = "Performance";
  } else if (hot >= 72) {
    p.suggested_threshold_c = 65;
    p.suggestion_label = "Balanced";
  } else {
    p.suggested_threshold_c = 72;
    p.suggestion_label = "Silent";
  }
}

} // namespace

void ingest_klog_chunk(std::string_view chunk) noexcept {
  if (chunk.empty())
    return;
  std::lock_guard<std::mutex> lock(g_mu);
  size_t pos = 0;
  while (pos < chunk.size()) {
    const size_t nl = chunk.find('\n', pos);
    if (nl == std::string_view::npos) {
      const size_t rem = chunk.size() - pos;
      if (g_carry_len + rem < sizeof(g_carry)) {
        std::memcpy(g_carry + g_carry_len, chunk.data() + pos, rem);
        g_carry_len += rem;
      } else {
        g_carry_len = 0;
      }
      break;
    }
    const size_t seg_len = nl - pos;
    if (g_carry_len > 0) {
      const size_t take =
          std::min(seg_len, sizeof(g_carry) - 1 - g_carry_len);
      std::memcpy(g_carry + g_carry_len, chunk.data() + pos, take);
      process_line_locked(std::string_view(g_carry, g_carry_len + take));
      g_carry_len = 0;
    } else {
      process_line_locked(chunk.substr(pos, seg_len));
    }
    pos = nl + 1;
  }
}

void record_thermal_sample(std::string_view tid, int cpu_c,
                           int soc_c) noexcept {
  if (cpu_c <= 0 && soc_c <= 0)
    return;
  std::lock_guard<std::mutex> lock(g_mu);
  char next_tid[16]{};
  const size_t tn = std::min(tid.size(), sizeof(next_tid) - 1);
  if (tn > 0)
    std::memcpy(next_tid, tid.data(), tn);

  if (!g_peak.valid || std::strcmp(g_peak.tid, next_tid) != 0) {
    g_peak = {};
    g_peak.valid = true;
    std::snprintf(g_peak.tid, sizeof(g_peak.tid), "%s", next_tid);
  }
  if (cpu_c > g_peak.peak_cpu_c)
    g_peak.peak_cpu_c = cpu_c;
  if (soc_c > g_peak.peak_soc_c)
    g_peak.peak_soc_c = soc_c;
  update_suggestion(g_peak);
}

ClocksSnapshot clocks_snapshot() noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_clocks;
}

VmStatsSnapshot vm_snapshot() noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_vm;
}

GameThermalPeak thermal_peak_snapshot() noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_peak;
}

std::string telemetry_json(int cpu_c, int soc_c, int fan_pct,
                           bool guard_active, bool night_active,
                           bool selftest_active) {
  ClocksSnapshot clk{};
  VmStatsSnapshot vm{};
  GameThermalPeak pk{};
  {
    std::lock_guard<std::mutex> lock(g_mu);
    clk = g_clocks;
    vm = g_vm;
    pk = g_peak;
  }
  const uint64_t now = mono_ms();
  const uint64_t clk_age = clk.valid && now >= clk.seen_ms ? (now - clk.seen_ms) : 0;

  char out[1536];
  std::snprintf(
      out, sizeof(out),
      "{\"ok\":true,\"cpu_c\":%d,\"soc_c\":%d,\"fan_pct\":%d,"
      "\"guard_active\":%s,\"night_active\":%s,\"selftest_active\":%s,"
      "\"clocks\":{\"valid\":%s,\"cpu_mhz\":[%u,%u,%u,%u,%u,%u,%u,%u],"
      "\"gfx_mhz\":%u,\"fclk_mhz\":%u,\"uclk_mhz\":%u,\"pcie_gen\":\"%s\","
      "\"bapm\":%s,\"age_ms\":%llu},"
      "\"vm\":{\"valid\":%s,\"rss_mb\":%.1f,\"kernel_mb\":%.1f,\"wire_mb\":%.1f,"
      "\"swap_mb\":%.1f,\"pt_cpu_used\":%d,\"pt_cpu_total\":%d,"
      "\"pt_gpu_used\":%d,\"pt_gpu_total\":%d,\"power_mode\":\"%s\"},"
      "\"thermal_peak\":{\"valid\":%s,\"tid\":\"%s\",\"peak_cpu_c\":%d,"
      "\"peak_soc_c\":%d,\"suggested_c\":%d,\"suggestion\":\"%s\"}}",
      cpu_c, soc_c, fan_pct, guard_active ? "true" : "false",
      night_active ? "true" : "false", selftest_active ? "true" : "false",
      clk.valid ? "true" : "false", clk.cpu_mhz[0], clk.cpu_mhz[1],
      clk.cpu_mhz[2], clk.cpu_mhz[3], clk.cpu_mhz[4], clk.cpu_mhz[5],
      clk.cpu_mhz[6], clk.cpu_mhz[7], clk.gfx_mhz, clk.fclk_mhz,
      clk.uclk_mhz, clk.pcie_gen, clk.bapm_on ? "true" : "false",
      static_cast<unsigned long long>(clk_age), vm.valid ? "true" : "false",
      vm.rss_mb, vm.kernel_mb, vm.wire_mb, vm.swap_mb, vm.pt_cpu_used,
      vm.pt_cpu_total, vm.pt_gpu_used, vm.pt_gpu_total, vm.power_mode,
      pk.valid ? "true" : "false", pk.tid, pk.peak_cpu_c, pk.peak_soc_c,
      pk.suggested_threshold_c, pk.suggestion_label);
  return std::string(out);
}

} // namespace max::daemon::telemetry
