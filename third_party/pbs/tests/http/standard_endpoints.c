// SPDX-License-Identifier: GPL-3.0-or-later
/* /video.h264 and /audio.wav (issue #31): the live ring in formats standard
 * tools read directly. Video is plain Annex B with SPS/PPS before every IDR;
 * audio is float PCM after a streaming WAV header. */
#define _GNU_SOURCE /* memmem */
#include "common/http/server.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define PORT 18097

static int request(const char *path) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  struct timeval timeout = {.tv_sec = 3};
  assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(PORT),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  assert(!connect(fd, (struct sockaddr *)&addr, sizeof addr));
  char line[128];
  int n = snprintf(line, sizeof line, "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);
  assert(send(fd, line, (size_t)n, 0) == n);
  return fd;
}

/* Read until `want` body bytes arrived after the header, or the peer closed. */
static size_t read_body(int fd, char *head, size_t head_size, unsigned char *body, size_t want) {
  static unsigned char buffer[8192];
  size_t used = 0, body_at = 0;
  for (;;) {
    ssize_t n = recv(fd, buffer + used, sizeof buffer - used, 0);
    if (n <= 0) break;
    used += (size_t)n;
    if (!body_at) {
      unsigned char *end = memmem(buffer, used, "\r\n\r\n", 4);
      if (end) body_at = (size_t)(end - buffer) + 4;
    }
    if (body_at && used - body_at >= want) break;
  }
  size_t header_len = body_at ? body_at : used;
  if (header_len >= head_size) header_len = head_size - 1;
  memcpy(head, buffer, header_len);
  head[header_len] = 0;
  size_t got = body_at && used > body_at ? used - body_at : 0;
  if (got > want) got = want;
  if (got) memcpy(body, buffer + body_at, got);
  return got;
}

static uint32_t le32(const unsigned char *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(void) {
  const unsigned char sps[] = {0x67, 0x4d, 0x40, 0x28}, pps[] = {0x68, 0xee, 0x3c};
  assert(!pbs_h264_server_start(PORT, 1280, 720, sps, sizeof sps, pps, sizeof pps));
  char head[1024];
  unsigned char body[512];

  /* No float PCM configured yet: /audio.wav is not offered. */
  int fd = request("/audio.wav");
  assert(read_body(fd, head, sizeof head, body, 0) == 0);
  assert(strstr(head, "404 Not Found"));
  close(fd);

  /* Video: the stream waits for an IDR, then SPS/PPS precede every IDR and
   * P frames carry no length/pts prefix. */
  fd = request("/video.h264");
  usleep(300000);
  const unsigned char p_frame[] = {0, 0, 0, 1, 0x41, 0x9a, 0x01};
  const unsigned char idr[] = {0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21};
  assert(!pbs_h264_publish(p_frame, sizeof p_frame, 100)); /* before sync: skipped */
  assert(!pbs_h264_publish(idr, sizeof idr, 200));
  assert(!pbs_h264_publish(p_frame, sizeof p_frame, 300));
  assert(!pbs_h264_publish(idr, sizeof idr, 400));
  unsigned char expected[128];
  size_t at = 0;
  const unsigned char start[4] = {0, 0, 0, 1};
  for (int key = 0; key < 2; ++key) {
    memcpy(expected + at, start, 4); at += 4;
    memcpy(expected + at, sps, sizeof sps); at += sizeof sps;
    memcpy(expected + at, start, 4); at += 4;
    memcpy(expected + at, pps, sizeof pps); at += sizeof pps;
    memcpy(expected + at, idr, sizeof idr); at += sizeof idr;
    if (!key) { memcpy(expected + at, p_frame, sizeof p_frame); at += sizeof p_frame; }
  }
  size_t got = read_body(fd, head, sizeof head, body, at);
  close(fd);
  assert(strstr(head, "200 OK") && strstr(head, "Content-Type: video/h264"));
  assert(got == at && !memcmp(body, expected, at));

  /* Audio: WAV header for 2 ch / 48 kHz float, then the raw PCM block. */
  pbs_audio_configure("pcm_f32le", 2, 48000);
  fd = request("/audio.wav");
  usleep(300000);
  const float samples[4] = {0.25f, -0.5f, 0.75f, -1.0f};
  assert(!pbs_audio_publish(samples, sizeof samples, 7));
  got = read_body(fd, head, sizeof head, body, 44 + sizeof samples);
  close(fd);
  assert(strstr(head, "200 OK") && strstr(head, "Content-Type: audio/wav"));
  assert(got == 44 + sizeof samples);
  assert(!memcmp(body, "RIFF", 4) && le32(body + 4) == 0xffffffffu && !memcmp(body + 8, "WAVEfmt ", 8));
  assert(le32(body + 16) == 16 && body[20] == 3 && body[22] == 2);
  assert(le32(body + 24) == 48000 && le32(body + 28) == 48000u * 2 * 4);
  assert(body[32] == 8 && body[34] == 32 && !memcmp(body + 36, "data", 4) && le32(body + 40) == 0xffffffffu);
  assert(!memcmp(body + 44, samples, sizeof samples));

  pbs_h264_server_stop();
  pbs_h264_server_wait();
  puts("HTTP standard endpoints: /video.h264 Annex B with SPS/PPS before every IDR, /audio.wav float WAV, 404 without float PCM");
  return 0;
}
