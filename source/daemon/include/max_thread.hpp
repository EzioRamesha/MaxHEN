/* Copyright (C) 2026 MaxHEN */
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <pthread.h>
#include <utility>

namespace max::daemon {

inline constexpr size_t kDefaultWorkerStackBytes = 2u * 1024u * 1024u;

inline int pthread_create_with_stack(pthread_t *thread, void *(*start_routine)(void *),
                                     void *arg,
                                     size_t stack_bytes = kDefaultWorkerStackBytes,
                                     bool detached = false) noexcept {
  pthread_attr_t attr{};
  if (pthread_attr_init(&attr) != 0)
    return -1;
  (void)pthread_attr_setstacksize(&attr, stack_bytes);
  if (detached)
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  const int rc = pthread_create(thread, &attr, start_routine, arg);
  pthread_attr_destroy(&attr);
  return rc;
}

template <typename Fn>
inline bool spawn_detached_with_stack(Fn &&fn,
                                      size_t stack_bytes = kDefaultWorkerStackBytes) {
  auto task = std::make_unique<std::function<void()>>(std::forward<Fn>(fn));
  auto trampoline = [](void *raw) -> void * {
    std::unique_ptr<std::function<void()>> owned(
        static_cast<std::function<void()> *>(raw));
    if (owned && *owned)
      (*owned)();
    return nullptr;
  };
  pthread_t th{};
  if (pthread_create_with_stack(&th, trampoline, task.get(), stack_bytes,
                                true) != 0) {
    return false;
  }
  task.release();
  return true;
}

} // namespace max::daemon
