#pragma once

#include <cstdint>
#include <cstring>
#include <ctime>

#if defined(ULOG_CUSTOM_PLATFORM)

extern "C" {
uint64_t ulog_platform_real_time_us(void);
uint64_t ulog_platform_monotonic_time_us(void);
int32_t ulog_platform_pid(void);
int64_t ulog_platform_tid(void);
bool ulog_platform_localtime(std::time_t sec, std::tm* out);
}

namespace ulog::platform {

inline uint64_t real_time_us() noexcept { return ::ulog_platform_real_time_us(); }

inline uint64_t monotonic_time_us() noexcept { return ::ulog_platform_monotonic_time_us(); }

inline int32_t get_pid() noexcept { return ::ulog_platform_pid(); }

inline int64_t get_tid() noexcept { return ::ulog_platform_tid(); }

inline bool localtime_safe(std::time_t sec, std::tm* out) noexcept {
  if (!out) {
    return false;
  }
  return ::ulog_platform_localtime(sec, out);
}

}  // namespace ulog::platform

#elif defined(__unix__) || defined(__APPLE__)

#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#else
#include <sys/syscall.h>
#endif

namespace ulog::platform {

inline uint64_t real_time_us() noexcept {
  struct timespec tp{};
  if (::clock_gettime(CLOCK_REALTIME, &tp) != 0) {
    return 0u;
  }
  return static_cast<uint64_t>(tp.tv_sec) * 1000000ULL + static_cast<uint64_t>(tp.tv_nsec) / 1000ULL;
}

inline uint64_t monotonic_time_us() noexcept {
  struct timespec tp{};
  if (::clock_gettime(CLOCK_MONOTONIC, &tp) != 0) {
    return 0u;
  }
  return static_cast<uint64_t>(tp.tv_sec) * 1000000ULL + static_cast<uint64_t>(tp.tv_nsec) / 1000ULL;
}

inline int32_t get_pid() noexcept { return static_cast<int32_t>(::getpid()); }

inline int64_t get_tid() noexcept {
#if defined(__APPLE__)
  return static_cast<int64_t>(::pthread_mach_thread_np(::pthread_self()));
#else
  return static_cast<int64_t>(::syscall(SYS_gettid));
#endif
}

inline bool localtime_safe(std::time_t sec, std::tm* out) noexcept {
  if (!out) {
    return false;
  }
  if (::localtime_r(&sec, out) != nullptr) {
    return true;
  }
  std::memset(out, 0, sizeof(*out));
  out->tm_year = 70;
  out->tm_mday = 1;
  return false;
}

}  // namespace ulog::platform

#else

#include <chrono>

namespace ulog::platform {

inline uint64_t real_time_us() noexcept {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
  return us > 0 ? static_cast<uint64_t>(us) : 0u;
}

inline uint64_t monotonic_time_us() noexcept {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  return us > 0 ? static_cast<uint64_t>(us) : 0u;
}

inline int32_t get_pid() noexcept { return 0; }

inline int64_t get_tid() noexcept { return 0; }

inline bool localtime_safe(std::time_t sec, std::tm* out) noexcept {
  if (!out) {
    return false;
  }
#if defined(_WIN32)
  if (::localtime_s(out, &sec) == 0) {
    return true;
  }
#else
  (void)sec;
#endif
  std::memset(out, 0, sizeof(*out));
  out->tm_year = 70;
  out->tm_mday = 1;
  return false;
}

}  // namespace ulog::platform

#endif
