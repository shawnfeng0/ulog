#include "ulog/ulog.h"

#include <cstdio>
#include <cstring>
#include <ctime>

static int put_bytes(void *user_data, const void *data, size_t len) {
  (void)user_data;
#if defined(_WIN32) || defined(__unix__) || defined(__APPLE__)
  return static_cast<int>(std::fwrite(data, 1u, len, stdout));
#else
  (void)data;
  (void)len;
  return 0;
#endif
}

int main() {
  ulog::Logger local_logger;
  local_logger.set_output_callback(put_bytes);
  ulog::get_default_logger().set_output_callback(put_bytes);

  const double pi = 3.14159265;

  ulog::trace("PI = {:.3f}", pi);
  local_logger.trace("PI = {:.3f}", pi);

  ulog::debug("PI = {:.3f}", pi);
  local_logger.debug("PI = {:.3f}", pi);

  ulog::info("PI = {:.3f}", pi);
  local_logger.info("PI = {:.3f}", pi);

  ulog::warn("PI = {:.3f}", pi);
  ulog::error("PI = {:.3f}", pi);
  ulog::fatal("PI = {:.3f}", pi);
  ulog::raw(ulog::level::info, "PI = {:.3f}\r\n", pi);

  ulog::token("pi", pi);
  ulog::token("deg", 50.0 * pi / 180.0);
  ulog::token("&pi", &pi);

  const char *text = "Ulog is a micro log library.";
  ulog::token("text", text);
  ulog::hex_dump(text, std::strlen(text), 16, "text");

  const std::time_t now = 1577259816;
  std::tm lt{};
  ulog::platform::localtime_safe(now, &lt);
  ulog::tokens(ulog::nv("year", lt.tm_year + 1900),
               ulog::nv("mon", lt.tm_mon + 1),
               ulog::nv("mday", lt.tm_mday));

  ulog::time_code("busy_loop", []() {
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 1000u * 1000u; ++i) {
      sum += i;
    }
    volatile uint32_t sink = sum;
    (void)sink;
  });

  return 0;
}
