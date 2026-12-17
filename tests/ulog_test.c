#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "ulog/ulog.h"

#include <stdio.h>
#include <string.h>

static int put_str(void *user_data, const void *data, size_t len) {
  (void)user_data;
#if defined(_WIN32) || defined(__unix__) || defined(__APPLE__)
  return (int)fwrite(data, 1u, len, stdout);
#else
  (void)data;
  (void)len;
  return 0;
#endif
}

int main(void) {
  struct ulog_s *local_logger = logger_create();
  logger_set_output_callback(local_logger, put_str);
  logger_set_output_callback(ULOG_GLOBAL, put_str);

  double pi = 3.14159265;

  LOGGER_TRACE("PI = %.3f", pi);
  LOGGER_LOCAL_TRACE(local_logger, "PI = %.3f", pi);

  LOGGER_DEBUG("PI = %.3f", pi);
  LOGGER_LOCAL_DEBUG(local_logger, "PI = %.3f", pi);

  LOGGER_INFO("PI = %.3f", pi);
  LOGGER_LOCAL_INFO(local_logger, "PI = %.3f", pi);

  LOGGER_WARN("PI = %.3f", pi);
  LOGGER_ERROR("PI = %.3f", pi);
  LOGGER_FATAL("PI = %.3f", pi);
  LOGGER_RAW("PI = %.3f\r\n", pi);

  const char *text = "Ulog is a micro log library.";
  LOGGER_HEX_DUMP(text, strlen(text), 16);

  logger_destroy(&local_logger);
  return 0;
}
