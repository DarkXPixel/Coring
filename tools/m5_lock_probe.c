/* Diagnostic-only interposer for libcrypto's dynamically linked pthread calls.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define EVENT_LIMIT 500000U
static _Atomic unsigned events;
static _Atomic unsigned write_errors;
static _Thread_local bool tracing;
static _Thread_local bool control;
static _Thread_local pid_t tid;
static int (*real_rdlock)(pthread_rwlock_t *);
static int (*real_wrlock)(pthread_rwlock_t *);
static int (*real_once)(pthread_once_t *, void (*)(void));
static int (*real_mutex)(pthread_mutex_t *);

static void emit(const char *line, int size, size_t capacity) {
  if (size <= 0 || (size_t)size >= capacity ||
      write(STDERR_FILENO, line, (size_t)size) != size) {
    atomic_fetch_add_explicit(&write_errors, 1, memory_order_relaxed);
  }
}

static __attribute__((noinline)) void record(const char *operation,
                                             const void *object, void *caller) {
  if (tracing) {
    return;
  }
  const int saved = errno;
  tracing = true;
  Dl_info site;
  if (control || (dladdr(caller, &site) != 0 &&
                  strstr(site.dli_fname, "/libcrypto.so") != NULL)) {
    if (atomic_fetch_add_explicit(&events, 1, memory_order_relaxed) <
        EVENT_LIMIT) {
      if (tid == 0) {
        tid = gettid();
      }
      char line[2048];
      int length =
          snprintf(line, sizeof(line), "M5_LOCK %s %d %s %p",
                   control ? "control" : "crypto", tid, operation, object);
      void *frames[24] = {caller};
      // The high-frequency once calls get their direct site. Keep all stack
      // frames on lock acquisitions for backend call-path attribution.
      int first = 0;
      int depth = 1;
      if (strcmp(operation, "once") != 0) {
        depth = backtrace(frames, sizeof(frames) / sizeof(frames[0]));
        first = 2;
      }
      for (int i = first;
           i < depth && length > 0 && (size_t)length < sizeof(line); ++i) {
        Dl_info frame;
        if (dladdr(frames[i], &frame) == 0) {
          continue;
        }
        const char *module = strrchr(frame.dli_fname, '/');
        length += snprintf(
            line + length, sizeof(line) - (size_t)length, " %s+%lx",
            module != NULL ? module + 1 : frame.dli_fname,
            (unsigned long)((uintptr_t)frames[i] - (uintptr_t)frame.dli_fbase));
      }
      if (length > 0 && (size_t)length + 1 < sizeof(line)) {
        line[length++] = '\n';
        emit(line, length, sizeof(line));
      } else {
        atomic_fetch_add_explicit(&write_errors, 1, memory_order_relaxed);
      }
    }
  }
  tracing = false;
  errno = saved;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *lock) {
  if (real_rdlock == NULL) {
    return ((int (*)(pthread_rwlock_t *))dlsym(RTLD_NEXT,
                                               "pthread_rwlock_rdlock"))(lock);
  }
  record("read", lock, __builtin_return_address(0));
  return real_rdlock(lock);
}

int pthread_rwlock_wrlock(pthread_rwlock_t *lock) {
  if (real_wrlock == NULL) {
    return ((int (*)(pthread_rwlock_t *))dlsym(RTLD_NEXT,
                                               "pthread_rwlock_wrlock"))(lock);
  }
  record("write", lock, __builtin_return_address(0));
  return real_wrlock(lock);
}

int pthread_once(pthread_once_t *once, void (*callback)(void)) {
  if (real_once == NULL) {
    return ((int (*)(pthread_once_t *, void (*)(void)))dlsym(
        RTLD_NEXT, "pthread_once"))(once, callback);
  }
  record("once", once, __builtin_return_address(0));
  return real_once(once, callback);
}

int pthread_mutex_lock(pthread_mutex_t *lock) {
  if (real_mutex == NULL) {
    return ((int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_lock"))(
        lock);
  }
  record("mutex", lock, __builtin_return_address(0));
  return real_mutex(lock);
}

static void once_noop(void) {}

__attribute__((constructor)) static void init(void) {
  real_rdlock = dlsym(RTLD_NEXT, "pthread_rwlock_rdlock");
  real_wrlock = dlsym(RTLD_NEXT, "pthread_rwlock_wrlock");
  real_once = dlsym(RTLD_NEXT, "pthread_once");
  real_mutex = dlsym(RTLD_NEXT, "pthread_mutex_lock");
  pthread_rwlock_t rwlock = PTHREAD_RWLOCK_INITIALIZER;
  pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_once_t once = PTHREAD_ONCE_INIT;
  control = true;
  pthread_rwlock_rdlock(&rwlock);
  pthread_rwlock_unlock(&rwlock);
  pthread_rwlock_wrlock(&rwlock);
  pthread_rwlock_unlock(&rwlock);
  pthread_mutex_lock(&mutex);
  pthread_mutex_unlock(&mutex);
  pthread_once(&once, once_noop);
  control = false;
}

__attribute__((destructor)) static void finish(void) {
  char line[128];
  const int length =
      snprintf(line, sizeof(line), "M5_LOCK_END %u %u %u\n",
               atomic_load_explicit(&events, memory_order_relaxed), EVENT_LIMIT,
               atomic_load_explicit(&write_errors, memory_order_relaxed));
  emit(line, length, sizeof(line));
}
