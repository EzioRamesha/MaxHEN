// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
/* One PBS payload per console.
 *
 * A second injection used to start a full capture beside the running one: it
 * moved to the next free HTTP port, attached to SceRemotePlay again, borrowed
 * the first instance's resource callback (0x819b0007) and, on cleanup, sent
 * ChangeState(STOP) for the feature the first instance was streaming with.
 *
 * The guard is a TCP socket bound to a fixed loopback port. The kernel
 * releases it when the process exits, crashes included, so no lock file can
 * outlive its owner and /data/pbs never needs to be cleared by hand. */
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Loopback only, right after the HTTP scan window (7520-7529). It must stay
 * below 10000: FreeBSD hands out ephemeral ports from 10000 up, and an
 * outgoing connection holding the guard port would read as "already
 * running". main.c checks that the guard never falls inside the window. */
#ifndef PBS_INSTANCE_GUARD_PORT
#define PBS_INSTANCE_GUARD_PORT 7530
#endif

typedef enum {
  PBS_INSTANCE_ACQUIRED = 0,
  PBS_INSTANCE_RUNNING = 1,     /* another PBS holds the guard */
  PBS_INSTANCE_UNAVAILABLE = 2  /* socket error: run unguarded, but say so */
} pbs_instance_state;

/* On ACQUIRED, *fd must stay open for the life of the process. */
static inline pbs_instance_state pbs_instance_acquire(int *fd, int port) {
  *fd = socket(AF_INET, SOCK_STREAM, 0);
  if (*fd < 0) return PBS_INSTANCE_UNAVAILABLE;
  struct sockaddr_in address;
  memset(&address, 0, sizeof address);
  address.sin_family = AF_INET;
  address.sin_port = htons((uint16_t)port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (!bind(*fd, (struct sockaddr *)&address, sizeof address) && !listen(*fd, 1))
    return PBS_INSTANCE_ACQUIRED;
  int error = errno;
  close(*fd);
  *fd = -1;
  return error == EADDRINUSE ? PBS_INSTANCE_RUNNING : PBS_INSTANCE_UNAVAILABLE;
}
