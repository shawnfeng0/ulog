#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

#ifndef ULOG_CUSTOM_PLATFORM
#  define ULOG_CUSTOM_PLATFORM 1
#endif
#include "ulog/ulog.h"

namespace {

std::atomic<uint64_t> g_real_us{1735787045ULL * 1000000ULL + 678000ULL};
std::atomic<uint64_t> g_mono_us{1000000ULL};
std::atomic<uint64_t> g_mono_step{425ULL};
std::atomic<int32_t> g_pid{4321};
std::atomic<int64_t> g_tid{8765};

}  // namespace

extern "C" {

uint64_t ulog_platform_real_time_us(void) { return g_real_us.load(std::memory_order_relaxed); }

uint64_t ulog_platform_monotonic_time_us(void) {
  return g_mono_us.fetch_add(g_mono_step.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

int32_t ulog_platform_pid(void) { return g_pid.load(std::memory_order_relaxed); }

int64_t ulog_platform_tid(void) { return g_tid.load(std::memory_order_relaxed); }

bool ulog_platform_localtime(std::time_t /*sec*/, std::tm* out) {
  if (!out) return false;
  *out = std::tm{};
  out->tm_year = 125;  // 2025
  out->tm_mon  = 0;    // Jan
  out->tm_mday = 2;
  out->tm_hour = 3;
  out->tm_min  = 4;
  out->tm_sec  = 5;
  return true;
}

}  // extern "C"

int main() {
  std::string out;
  ulog::Logger logger;
  logger.set_format(ulog::kFormatTime | ulog::kFormatPid | ulog::kFormatLevel);
  logger.set_output_callback(
      [](void* ud, const void* data, size_t len) -> int {
        static_cast<std::string*>(ud)->append(static_cast<const char*>(data), len);
        return static_cast<int>(len);
      },
      &out);

  logger.info("custom platform hook {}", 7);
  if (out.find("2025-01-02 03:04:05.678 4321-8765 I custom platform hook 7\n") == std::string::npos) {
    std::fprintf(stderr, "custom platform log mismatch: %s\n", out.c_str());
    return 1;
  }

  out.clear();
  const uint64_t elapsed = logger.time_code("op", []() {});
  if (elapsed != 425u || out.find("time { op } => 425us") == std::string::npos) {
    std::fprintf(stderr, "custom platform monotonic mismatch: elapsed=%llu out=%s\n",
                 static_cast<unsigned long long>(elapsed), out.c_str());
    return 2;
  }

  if (ulog::platform::localtime_safe(0, nullptr)) {
    std::fprintf(stderr, "localtime_safe(0, nullptr) should return false\n");
    return 3;
  }

  return 0;
}
