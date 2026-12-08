/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Shared system notification toast.
 *
 * Use max_notify(show_wm, fmt, ...) everywhere for the watermark form.
 * ShellUI keeps a separate notify(const char*, ...) overload in shellui_notify.cpp
 * (string literals would be ambiguous with a bool-first overload).
 *
 * Pure C call sites may use:  #define notify(wm, ...) max_notify((wm), __VA_ARGS__)
 *
 * IMPORTANT (ShellUI injectees):
 *   Do NOT call sceKernelSendNotificationRequest by name from this library.
 *   Injected payloads resolve that symbol as a *function pointer* via dlsym;
 *   a direct CALL would execute the pointer's storage as code (SIGSEGV/SIGILL).
 *   Hosts must register the real sender with max_notify_set_send().
 */

#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <max/notify_i18n.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Notification service reads this user-visible path. Config/payload stay
 * under /data/MaxHEN. */
#define MAX_NOTIFY_ICON_PATH "/user/data/MaxHEN/maxhen.png"

/** Kernel/userland toast send — matches sceKernelSendNotificationRequest. */
typedef int32_t (*max_notify_send_fn)(int32_t device, void *req, size_t size,
                                        int32_t blocking);
typedef int32_t (*max_notify_rich_send_fn)(int32_t user_id, bool is_logged,
                                             const char *payload);

/**
 * Install the send implementation for this process.
 * - util/daemon/bootstrapper: pass the real linked sceKernelSendNotificationRequest
 * - shellui: pass a trampoline that calls through the dlsym'd pointer
 * Must be called before any max_notify / notify().
 */
void max_notify_set_send(max_notify_send_fn fn);
void max_notify_set_rich_send(max_notify_rich_send_fn fn);

void max_notify_v(int show_watermark, const char *fmt, va_list ap);
void max_notify(int show_watermark, const char *fmt, ...);
/**
 * Debug-style toast (SDK notify_debug): text only, no system icon.
 * Uses the same key + max_notify_tr i18n path as max_notify.
 * show_watermark non-zero prefixes "[MaxHEN] ", same as max_notify.
 * Pass stable notify.* keys from the i18n notifications catalog.
 */
void max_notify_debug_v(int show_watermark, const char *fmt, va_list ap);
void max_notify_debug(int show_watermark, const char *fmt, ...);
void max_notify_rich(const char *message, const char *sub_message,
                       const char *icon_url, const char *preview_icon,
                       const char *notification_id);
/** Send a prebuilt rich JSON toast. Empty payload or send failure falls back
 *  to max_notify(plain_key). Callers do not branch. */
void max_notify_try_rich(const char *payload, const char *plain_key);

/**
 * Async-signal-safe crash toast: formats a stable notify.* key onto the stack
 * without acquiring the logger mutex, logs via max_log_emergency, and sends
 * through the registered notification callback.
 */
void max_notify_emergency(int show_watermark, const char *key);

/**
 * Format a notification body: max_notify_tr(key) then vsnprintf.
 * show_watermark non-zero prefixes "[MaxHEN] ".
 */
void max_notify_format(char *out, size_t out_sz, int show_watermark,
                         const char *fmt, va_list ap);

#if !defined(__cplusplus) && !defined(MAX_NOTIFY_NO_LEGACY_MACRO)
/* Historical C name — not defined in C++ (avoids overload ambiguity). */
#define notify(show_wm, ...) max_notify((show_wm), __VA_ARGS__)
#endif

#ifdef __cplusplus
}
#endif
