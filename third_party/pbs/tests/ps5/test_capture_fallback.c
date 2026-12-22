// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps5/capture_fallback.h"
#include <assert.h>
#include <stdio.h>

/* Mirror of main.c's automatic startup decision: preflight mode (0 when the
 * query fails), conservative firmwares, then the admitted session's mode read
 * right before OpenVideo. Returns the height that reaches OpenVideo. */
static int automatic_open_height(uint32_t fw, uint32_t preflight, uint32_t admitted) {
  int height = 1440;
  if (preflight && pbs_ps5_prefer_1080_before_open(fw, preflight)) height = 1080;
  if (height == 1440 && pbs_ps5_prefer_1080_without_mode(fw)) height = 1080;
  if (pbs_ps5_can_downgrade_before_open(1, height == 1440 ? 2560 : 1920, height, fw, admitted))
    height = 1080; /* released before OpenVideo, retried once at 1080p */
  return height;
}

int main(void) {
  /* Every hardware report on file: firmware, preflight, admitted mode, and the
   * height that is known to open on that console. */
  static const struct { uint32_t fw, preflight, admitted; int opens; const char *source; } reports[] = {
    {0x13600007u, 0u, 0x10u, 1080, "#15 13.60 1080p monitor (1440p 0x81950008)"},
    {0x13600007u, 0u, 0u, 1080, "#30 13.60 1080p monitor/capture card, mode 0 (1440p 0x81950008)"},
    {0x13600007u, 0u, 0x138u, 1440, "#15 13.60 4K TV"},
    {0x13200006u, 0u, 0x13cu, 1440, "#16 13.20 4K TV"},
    {0x12000043u, 0x138u, 0x138u, 1440, "#9 12.00 after #3"},
    {0x11000043u, 0u, 0x14u, 1080, "#20 11.00 1080p display (1440p 0x81950008)"},
    {0x11600005u, 0u, 0x44u, 1080, "11.60 in game, mode 0x44 (1440p 0x81950008)"},
    {0x11600005u, 0x44u, 0x44u, 1080, "11.60 in game, preflight read 0x44"},
    {0x12400009u, 0x140u, 0x140u, 1080, "12.40 report, mode 0x140"},
    {0x12700001u, 0x144u, 0x144u, 1080, "12.70 report, mode 0x144"},
    {0x11600005u, 0x144u, 0x144u, 1080, "11.60 tester, mode 0x144 (1440p 0x81950008)"},
    {0x10010000u, 0u, 0u, 1080, "10.01 report, first open rejected"},
    {0x13420000u, 0u, 0u, 1080, "13.42 report, no mode"},
  };
  for (unsigned i = 0; i < sizeof reports / sizeof reports[0]; ++i) {
    int got = automatic_open_height(reports[i].fw, reports[i].preflight, reports[i].admitted);
    if (got != reports[i].opens) {
      fprintf(stderr, "FAIL %s: opens %dp, expected %dp\n", reports[i].source, got, reports[i].opens);
      return 1;
    }
  }

  /* Bypass a known-rejected 1440p configuration before touching the encoder.
   * The 0x40 reject-1440p bit is cross-firmware: 0x140/0x144 downgrade on any
   * firmware, including the 11.60 tester console (0x144) and firmwares with no
   * direct report (9.40 0x140), while 4K modes without it keep 1440p. */
  assert(pbs_ps5_prefer_1080_before_open(0x12700001u, 0x144u));
  assert(pbs_ps5_prefer_1080_before_open(0x12400009u, 0x140u));
  assert(pbs_ps5_prefer_1080_before_open(0x11600005u, 0x144u));
  assert(!pbs_ps5_prefer_1080_before_open(0x12400009u, 0x138u));
  assert(pbs_ps5_prefer_1080_before_open(0x12400009u, 0x144u));
  assert(pbs_ps5_prefer_1080_before_open(0x09400008u, 0x140u));
  assert(pbs_ps5_prefer_1080_before_open(0x13600007u, 0x144u));
  /* The reject-1440p bit alone: set in 0x40/0x44/0x140/0x144, clear in the 4K
   * modes that accept 1440p (0x138, 0x13c) and the plain 1080p modes. */
  assert(pbs_ps5_output_rejects_1440(0x40u));
  assert(pbs_ps5_output_rejects_1440(0x44u));
  assert(pbs_ps5_output_rejects_1440(0x140u));
  assert(pbs_ps5_output_rejects_1440(0x144u));
  assert(!pbs_ps5_output_rejects_1440(0x138u));
  assert(!pbs_ps5_output_rejects_1440(0x13cu));
  assert(!pbs_ps5_output_rejects_1440(0x10u));
  assert(!pbs_ps5_output_rejects_1440(0x14u));
  assert(!pbs_ps5_output_rejects_1440(0u));
  /* 1080p-class outputs (no 4K bit) prefer 1080p on every firmware: 13.60
   * monitor 0x10 (#15), 11.00 display 0x14 (#20), 11.60 in game 0x44. */
  assert(pbs_ps5_output_is_1080_class(0x10u));
  assert(pbs_ps5_output_is_1080_class(0x14u));
  assert(pbs_ps5_output_is_1080_class(0x4u));
  assert(pbs_ps5_output_is_1080_class(0u)); /* #30: a successful read of 0 */
  assert(pbs_ps5_output_is_1080_class(0x44u));
  assert(pbs_ps5_output_is_1080_class(0x40u));
  assert(pbs_ps5_output_is_1080_class(0x1u));
  assert(!pbs_ps5_output_is_1080_class(0x100u));
  assert(!pbs_ps5_output_is_1080_class(0x138u));
  assert(pbs_ps5_prefer_1080_before_open(0x13600007u, 0x10u));
  assert(pbs_ps5_prefer_1080_before_open(0x13600007u, 0x14u));
  assert(pbs_ps5_prefer_1080_before_open(0x11000043u, 0x14u));
  assert(pbs_ps5_prefer_1080_before_open(0x12700001u, 0x14u));
  assert(pbs_ps5_prefer_1080_before_open(0x13400001u, 0x10u));
  /* 4K outputs keep 1440p: 13.60 TV 0x138, 13.20 TV 0x13c, 12.00 0x138. */
  assert(!pbs_ps5_prefer_1080_before_open(0x13600007u, 0x138u));
  assert(!pbs_ps5_prefer_1080_before_open(0x13200006u, 0x13cu));
  assert(!pbs_ps5_prefer_1080_before_open(0x12000043u, 0x138u));
  assert(!pbs_ps5_prefer_1080_before_open(0x11000043u, 0x138u));
  /* A mode read as 0 has no 4K bit: 1080p (issue #30). An unavailable
   * preflight is not 0 here: it never reaches these checks, and the admitted
   * session's mode decides before OpenVideo. */
  assert(pbs_ps5_prefer_1080_before_open(0x13600007u, 0u));
  assert(pbs_ps5_prefer_1080_before_open(0x11000043u, 0u));
  assert(pbs_ps5_can_downgrade_before_open(1, 2560, 1440, 0x13600007u, 0u));
  /* Firmwares reported without a mode stay conservative for any value. */
  assert(pbs_ps5_prefer_1080_without_mode(0x10010000u));
  assert(pbs_ps5_prefer_1080_without_mode(0x13420000u));
  assert(!pbs_ps5_prefer_1080_without_mode(0x13600007u));
  assert(pbs_ps5_prefer_1080_before_open(0x13420000u, 0u));
  assert(pbs_ps5_prefer_1080_before_open(0x13420000u, 0x144u));
  assert(pbs_ps5_prefer_1080_before_open(0x10010000u, 0x138u));
  /* Late downgrade: only the automatic 1440p startup, never explicit modes. */
  assert(pbs_ps5_can_downgrade_before_open(1, 2560, 1440, 0x13600007u, 0x10u));
  assert(!pbs_ps5_can_downgrade_before_open(0, 2560, 1440, 0x13600007u, 0x10u));
  assert(!pbs_ps5_can_downgrade_before_open(1, 1920, 1080, 0x13600007u, 0x10u));
  assert(!pbs_ps5_can_downgrade_before_open(1, 3840, 2160, 0x13600007u, 0x10u));
  assert(!pbs_ps5_can_downgrade_before_open(1, 2560, 1440, 0x13600007u, 0x138u));

  /* Firmwares whose constructor request is rejected with 0x81950001 use the
   * synthetic path (9.40/5.50 #12, 4.03 #42, 4.50 #41); other exact profiles
   * keep their constructor initializers. */
  assert(pbs_ps5_prefer_synthetic_request(0x09400008u));
  assert(pbs_ps5_prefer_synthetic_request(0x05500008u));
  assert(pbs_ps5_prefer_synthetic_request(0x04030000u));
  assert(pbs_ps5_prefer_synthetic_request(0x04500005u));
  assert(!pbs_ps5_prefer_synthetic_request(0x04510001u));
  assert(!pbs_ps5_prefer_synthetic_request(0x11600005u));
  assert(!pbs_ps5_prefer_synthetic_request(0x13600007u));

  assert(pbs_ps5_can_reopen_capture(1, 0, 1, 1));
  assert(!pbs_ps5_can_reopen_capture(1, 0, 0, 1));
  assert(!pbs_ps5_can_reopen_capture(1, 1, 1, 1));
  assert(!pbs_ps5_can_reopen_capture(0, 0, 1, 1));
  assert(!pbs_ps5_can_reopen_capture(1, 0, 1, 0));
  puts("PASS: proactive 1080p startup and rejected OpenVideo quarantine");
  return 0;
}
