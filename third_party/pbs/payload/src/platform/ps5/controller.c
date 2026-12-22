// SPDX-License-Identifier: GPL-3.0-or-later
/* Virtual controller backend: native libScePad virtual-device exports,
 * resolved in this process. No target-process injection, no firmware offsets
 * and no fixed ioctls; enabled only where the video selector has a profile. */
#include "platform/ps5/controller.h"
#if PBS_PS5_CONTROLLER
#include "common/input/controller.h"
#include "platform/ps5/offset/profile.h"
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>

int sceKernelLoadStartModule(const char *, size_t, const void *, uint32_t, void *, uint32_t *);
typedef struct {
  int (*init)(void);
  int (*privilege)(int);
  int (*add)(const void *, void *);
  int (*insert)(int, const void *);
  int (*remove)(int);
  uint32_t device;
  int ready, privileged, owned, uncertain, unhealthy;
} native_pad;
static native_pad pad;
#ifndef PBS_CONTROLLER_LOG
#define PBS_CONTROLLER_LOG "/data/pbs/controller.log"
#endif
/* Every line is fsynced before the step it announces runs: a registration
 * that takes the whole console down must still leave its last line. */
static void log_result(const char *operation, int rc) {
  FILE *f = fopen(PBS_CONTROLLER_LOG, "a");
  if (f) {
    fprintf(f, "fw=0x%08x %s rc=0x%08x device=0x%08x owned=%d\n", kernel_get_fw_version(),
            operation, (unsigned)rc, pad.device, pad.owned);
    fflush(f);
    (void)fsync(fileno(f));
    fclose(f);
  }
}
/* The marker's directory must be synced too, or a crash can lose the file
 * itself even though its contents were written. */
static void sync_marker_directory(void) {
  char directory[256];
  snprintf(directory, sizeof directory, "%s", PBS_CONTROLLER_PENDING);
  char *slash = strrchr(directory, '/');
  if (!slash || slash == directory) return;
  *slash = 0;
  int fd = open(directory, O_RDONLY);
  if (fd >= 0) {
    (void)fsync(fd);
    close(fd);
  }
}
static void registration_marker(int pending) {
  if (!pending) {
    if (!unlink(PBS_CONTROLLER_PENDING)) sync_marker_directory();
    return;
  }
  int fd = open(PBS_CONTROLLER_PENDING, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) return;
  char line[96];
  int n = snprintf(line, sizeof line, "registering fw=0x%08x pid=%d\n",
                   kernel_get_fw_version(), (int)getpid());
  if (n > 0 && write(fd, line, (size_t)n) == n) (void)fsync(fd);
  close(fd);
  sync_marker_directory();
}
int pbs_ps5_controller_registration_crashed(void) {
  return access(PBS_CONTROLLER_PENDING, F_OK) == 0;
}
void pbs_ps5_controller_clear_crash(void) {
  registration_marker(0);
}
static int prepare(void) {
  if (pad.ready) {
    return 0;
  }
  uint32_t module = 0;
  if (kernel_dynlib_handle(getpid(), "libScePad.sprx", &module)) {
    int rc = sceKernelLoadStartModule("/system/common/lib/libScePad.sprx", 0, NULL, 0, NULL, NULL);
    log_result("Load libScePad", rc);
    /* LoadStartModule returns the loaded module handle on success.  Do not
     * discard it and look the module up by name again: on newer firmwares
     * (observed on 10.60) the load succeeds with e.g. 0x2023 while the
     * immediate name lookup still fails, preventing all controller exports
     * from being resolved. */
    if (rc <= 0) {
      return -1;
    }
    module = (uint32_t)rc;
  }
  /* Breadcrumbs: a FW12.00 report (issue #9) loses the payload between the
   * load and the first scePadInit line. log_result() fsyncs each step before
   * it runs, so the last line plus the session report's Crash block (or, for
   * a console crash, the breaker marker) locate it. */
  log_result("Resolve virtual-pad exports module", (int)module);
  pad.init = (void *)kernel_dynlib_dlsym(getpid(), module, "scePadInit");
  pad.privilege = (void *)kernel_dynlib_dlsym(getpid(), module, "scePadSetProcessPrivilege");
  pad.add = (void *)kernel_dynlib_dlsym(getpid(), module, "scePadVirtualDeviceAddDevice");
  pad.insert = (void *)kernel_dynlib_dlsym(getpid(), module, "scePadVirtualDeviceInsertData");
  pad.remove = (void *)kernel_dynlib_dlsym(getpid(), module, "scePadVirtualDeviceDeleteDevice");
  if ((intptr_t)pad.init <= 0 || (intptr_t)pad.privilege <= 0 || (intptr_t)pad.add <= 0 ||
      (intptr_t)pad.insert <= 0 || (intptr_t)pad.remove <= 0) {
    log_result("Required virtual-pad exports unavailable", -1);
    return -1;
  }
  log_result("Calling scePadInit", 0);
  int rc = pad.init();
  log_result("scePadInit", rc);
  if (rc) {
    return rc;
  }
  pad.ready = 1;
  return 0;
}
/* libScePad initialization contends with the capture session. Run from the
 * viewer's connect, scePadInit executed while this payload held SceRemotePlay's
 * capture resources and took the payload down (FW 10.40: the last fsynced
 * breadcrumb was "Calling scePadInit", the capture had been streaming). Load
 * and initialize the library once at startup, before the payload attaches to
 * SceRemotePlay; a failure here disables the controller for this run instead
 * of retrying the initialization later, while the capture is active. */
int pbs_ps5_controller_prepare(void) {
  if (pad.ready) {
    return 0;
  }
  if (pad.uncertain || pad.unhealthy) {
    return -1;
  }
  registration_marker(1);
  int rc = prepare();
  registration_marker(0);
  if (rc) {
    pad.unhealthy = 1;
  }
  return rc;
}
static int connect_steps(void);
static int connect_pad(void *unused) {
  (void)unused;
  if (pad.uncertain || pad.unhealthy) {
    return -1;
  }
  /* A device already registered by this payload is reused: no libScePad
   * call that could crash, so no marker. */
  if (pad.owned) {
    return 0;
  }
  registration_marker(1);
  int rc = connect_steps();
  /* Returning at all, success or failure, means registration did not take
   * the payload or the console down. */
  registration_marker(0);
  return rc;
}
static int connect_steps(void) {
  /* Never initialize libScePad here: connect runs while the capture holds
   * SceRemotePlay's resources (see pbs_ps5_controller_prepare). */
  if (!pad.ready) {
    log_result("libScePad not initialized at startup; no init during capture", -1);
    return -1;
  }
  int rc;
  if (!pad.privileged) {
    rc = pad.privilege(1);
    log_result("SetProcessPrivilege(1)", rc);
    if (rc) {
      return rc;
    }
    pad.privileged = 1;
  }
  /* The virtual device belongs to the payload, not to a viewer session.
   * Reuse it for later sessions instead of creating and deleting one device
   * per connect: repeated Add/Delete exhausts libScePad's device pool. */
  if (pad.owned) {
    return 0;
  }
  /* AddDevice reads the caller's u32 parameter and profile byte at +4.
   * The library selects its firmware-native kernel representation itself. */
  unsigned char request[0x40] = {0}, output[16] = {0};
  request[4] = 1;
  memset(output, 0xff, 4);
  rc = pad.add(request, output);
  if (!rc) {
    memcpy(&pad.device, output, 4);
    if (pad.device == UINT32_MAX) {
      pad.uncertain = 1;
      rc = -1;
    } else {
      pad.owned = 1;
    }
  }
  log_result("VirtualDeviceAddDevice(profile=1)", rc);
  return rc;
}
static int write_pad(void *unused, const pbs_input_state *state) {
  (void)unused;
  if (!pad.owned) {
    return -1;
  }
  /* Stable exported InsertData input: buttons u32, sticks u8[4], triggers
   * u8[2], followed by zeroed motion/touch fields. Native wrapper owns the
   * larger driver packet, including its connection flag. */
  unsigned char data[0x80] = {0};
  memcpy(data, &state->buttons, 4);
  data[4] = state->lx;
  data[5] = state->ly;
  data[6] = state->rx;
  data[7] = state->ry;
  data[8] = state->l2;
  data[9] = state->r2;
  float orientation_w = 1.0f;
  memcpy(data + 0x18, &orientation_w, 4);
  int rc = pad.insert((int)pad.device, data);
  if (rc) {
    /* The ID is known, so final teardown remains safe, but do not reuse this
     * device for a new viewer session after its data path failed. */
    pad.unhealthy = 1;
    log_result("VirtualDeviceInsertData", rc);
  }
  return rc;
}
static int disconnect_pad(void *unused) {
  (void)unused;
  if (pad.uncertain) {
    log_result("Unknown device ID; no blind delete or reconnect", -1);
    return -1;
  }
  if (pad.unhealthy) {
    log_result("Virtual device quarantined; reconnect disabled until teardown", -1);
    return -1;
  }
  /* Session release only: keep the device and process privilege registered
   * until destroy_pad(), so a reconnect never calls AddDevice again. */
  return 0;
}
static int destroy_pad(void *unused) {
  (void)unused;
  if (pad.uncertain) {
    log_result("Unknown device ID; no blind delete or reconnect", -1);
    return -1;
  }
  if (pad.owned) {
    int rc = pad.remove((int)pad.device);
    log_result("VirtualDeviceDeleteDevice", rc);
    if (rc) {
      return rc;
    }
    pad.owned = 0;
    pad.device = 0;
  }
  if (pad.privileged) {
    int rc = pad.privilege(0);
    log_result("SetProcessPrivilege(0)", rc);
    if (rc) {
      return rc;
    }
    pad.privileged = 0;
  }
  pad.ready = 0;
  pad.unhealthy = 0;
  return 0;
}
void pbs_ps5_controller_configure(void) {
  static const pbs_input_backend backend = {connect_pad, write_pad, disconnect_pad, destroy_pad};
  /* Follow the same exact/family selector as video; no copied firmware list. */
  if (pbs_ps5_find_offsets(kernel_get_fw_version())) {
    pbs_input_configure(&backend, NULL);
  }
}
#endif
