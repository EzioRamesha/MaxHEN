/* Copyright (C) 2025 MaxHEN / LightningMods — OnPress misc (account, credits) */
#include "onpress.hpp"
#include "account_activator.h"
#include "progress_dialog.hpp"
#include "max_cjson.hpp"

#include <cstring>

static OnPressResult start_catalog_sync(OnPressContext &ctx,
                                        const char *catalog_id) {
  ctx.dirty = false;
  std::string reply;
  if (!IPC_Client::get_instance(true).download_cheats(catalog_id, nullptr,
                                                      reply)) {
    notify("notify.cheats.sync.error", "ipc");
    return OnPressResult::Consumed;
  }
  max_cjson::Root response(reply);
  const char *state = response && cJSON_IsObject(response.get())
                          ? max_cjson::string_item(response.get(), "state")
                          : nullptr;
  if (!state) {
    notify("notify.cheats.sync.error", "ipc_response");
    return OnPressResult::Consumed;
  }
  const int task_id = max_cjson::int_item(response.get(), "task_id", 0);
  if (std::strcmp(state, "already_running") == 0) {
    notify("notify.cheats.sync.busy");
  }
  /* Button confirmation has completed before this handler runs. */
  cheat_progress_show(task_id > 0 ? static_cast<uint32_t>(task_id) : 0);
  if (!cheat_progress_open_page()) {
    notify("notify.cheats.sync.error", "navigation");
  }
  return OnPressResult::Consumed;
}

static OnPressResult id_download_cheats(OnPressContext &ctx) {
  return start_catalog_sync(ctx, nullptr);
}

static OnPressResult id_download_patches(OnPressContext &ctx) {
  return start_catalog_sync(ctx, "ps-game-patch");
}

static OnPressResult id_activate_account(OnPressContext &ctx) {
  ctx.dirty = false;
  Activator activator(true);
  if (!activator.Valid()) {
    notify("notify.account.invalid");
    return OnPressResult::Consumed;
  }
  if (!activator.IsNotActivated()) {
    if (!activator.IsFakeSignedIn() && activator.FakeSignIn()) {
      notify("Already activated; NP Fake Sign-In applied (reboot recommended)");
    } else {
      notify("notify.account.already");
    }
    return OnPressResult::Consumed;
  }
  if (!activator.Activate()) {
    notify("notify.account.failed");
    return OnPressResult::Consumed;
  }
  if (activator.FakeSignIn()) {
    notify("Account activated + NP Fake Signed In (reboot recommended)");
  } else {
    notify("notify.account.activated");
  }
  return OnPressResult::Consumed;
}

static OnPressResult id_fake_signin(OnPressContext &ctx) {
  ctx.dirty = false;
  Activator activator(true);
  if (!activator.Valid() || activator.IsNotActivated()) {
    notify("notify.account.invalid");
    return OnPressResult::Consumed;
  }
  if (activator.IsFakeSignedIn()) {
    notify("NP Fake Sign-In is already active");
    return OnPressResult::Consumed;
  }
  if (!activator.FakeSignIn()) {
    notify("NP Fake Sign-In failed");
    return OnPressResult::Consumed;
  }
  notify("NP Fake Sign-In applied (reboot recommended)");
  return OnPressResult::Consumed;
}

static OnPressResult id_lm_test(OnPressContext &ctx) {
  (void)ctx;
  LOG_DEBUG("LM's Test Button Pressed");
  return OnPressResult::Handled;
}

static const OnPressExactEntry kRootExact[] = {
    {"id_download_cheats", id_download_cheats},
    {"id_download_patches", id_download_patches},
    {"id_lm_test", id_lm_test},
};

const OnPressExactEntry *onpress_misc_root_exact(size_t *count) {
  *count = sizeof(kRootExact) / sizeof(kRootExact[0]);
  return kRootExact;
}

static const OnPressExactEntry kAccountExact[] = {
    {"id_activate_account", id_activate_account},
    {"id_fake_signin", id_fake_signin},
};

const OnPressExactEntry *onpress_account_exact(size_t *count) {
  *count = sizeof(kAccountExact) / sizeof(kAccountExact[0]);
  return kAccountExact;
}
