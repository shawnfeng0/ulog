#pragma once

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Returns > 0 on success (e.g. bytes written), <= 0 on failure (stops multi-line hex dump). */
typedef int (*ulog_output_callback)(void *user_data, const void *data, size_t len);
typedef void (*ulog_flush_callback)(void *user_data);

enum ulog_level_e {
  ULOG_LEVEL_TRACE = 0,
  ULOG_LEVEL_DEBUG = 1,
  ULOG_LEVEL_INFO = 2,
  ULOG_LEVEL_WARN = 3,
  ULOG_LEVEL_ERROR = 4,
  ULOG_LEVEL_FATAL = 5,
  ULOG_LEVEL_OFF = 6,
  ULOG_LEVEL_NUMBER = 6,

  /* Raw output bypasses header formatting unless output is disabled or level is off. */
  ULOG_LEVEL_RAW = 7
};

#if defined(__GNUC__) || defined(__clang__)
#  define ULOG_C_FORMAT_ATTR(m, n) __attribute__((format(printf, m, n)))
#else
#  define ULOG_C_FORMAT_ATTR(m, n)
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct ulog_s;

/**
 * Return the process-wide default logger (shared with ulog::get_default_logger()).
 */
struct ulog_s *ulog_default_logger(void);
#define ULOG_GLOBAL (ulog_default_logger())

/**
 * Create a standalone logger instance (initially has no output callback set).
 */
struct ulog_s *logger_create(void);

/**
 * Destroy a logger created by logger_create() and set *logger_ptr to NULL.
 * Safely ignores ULOG_GLOBAL.
 */
void logger_destroy(struct ulog_s **logger_ptr);

void logger_set_user_data(struct ulog_s *logger, void *user_data);
void logger_set_output_callback(struct ulog_s *logger, ulog_output_callback output_callback);
void logger_set_flush_callback(struct ulog_s *logger, ulog_flush_callback flush_callback);

void logger_set_output_level(struct ulog_s *logger, enum ulog_level_e level);
void logger_enable_output(struct ulog_s *logger, bool enable);

#define ULOG_F_COLOR (1u << 0)
#define ULOG_F_NUMBER (1u << 1)
#define ULOG_F_TIME (1u << 2)
#define ULOG_F_PROCESS_ID (1u << 3)
#define ULOG_F_LEVEL (1u << 4)
#define ULOG_F_FILE_LINE (1u << 5)
#define ULOG_F_FUNCTION (1u << 6)

void logger_format_enable(struct ulog_s *logger, int32_t format);
void logger_format_disable(struct ulog_s *logger, int32_t format);
bool logger_check_format(struct ulog_s *logger, int32_t format);

ULOG_C_FORMAT_ATTR(6, 7)
void logger_log(struct ulog_s *logger, enum ulog_level_e level, const char *file,
                uint32_t line, const char *func, const char *fmt, ...);

ULOG_C_FORMAT_ATTR(3, 4)
void logger_raw(struct ulog_s *logger, enum ulog_level_e level, const char *fmt, ...);

uintptr_t logger_hex_dump(struct ulog_s *logger, const void *data, size_t length,
                          size_t width, uintptr_t base_address, bool tail_addr_out);

uintptr_t logger_hex_dump_with_header(struct ulog_s *logger, const char *file,
                                      uint32_t line, const char *func,
                                      const char *data_expr, const void *data,
                                      size_t length, size_t width);

#ifdef __cplusplus
}
#endif

#undef ULOG_C_FORMAT_ATTR

#define LOGGER_LOCAL_TRACE(logger, ...) \
  logger_log((logger), ULOG_LEVEL_TRACE, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_TRACE(...) LOGGER_LOCAL_TRACE(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_DEBUG(logger, ...) \
  logger_log((logger), ULOG_LEVEL_DEBUG, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_DEBUG(...) LOGGER_LOCAL_DEBUG(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_INFO(logger, ...) \
  logger_log((logger), ULOG_LEVEL_INFO, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_INFO(...) LOGGER_LOCAL_INFO(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_WARN(logger, ...) \
  logger_log((logger), ULOG_LEVEL_WARN, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_WARN(...) LOGGER_LOCAL_WARN(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_ERROR(logger, ...) \
  logger_log((logger), ULOG_LEVEL_ERROR, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_ERROR(...) LOGGER_LOCAL_ERROR(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_FATAL(logger, ...) \
  logger_log((logger), ULOG_LEVEL_FATAL, __FILE__, (uint32_t)__LINE__, __func__, __VA_ARGS__)
#define LOGGER_FATAL(...) LOGGER_LOCAL_FATAL(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_RAW(logger, ...) logger_raw((logger), ULOG_LEVEL_RAW, __VA_ARGS__)
#define LOGGER_RAW(...) LOGGER_LOCAL_RAW(ULOG_GLOBAL, __VA_ARGS__)

#define LOGGER_LOCAL_HEX_DUMP(logger, data, length, width) \
  logger_hex_dump_with_header((logger), __FILE__, (uint32_t)__LINE__, __func__, #data, (data), (length), (width))
#define LOGGER_HEX_DUMP(data, length, width) \
  LOGGER_LOCAL_HEX_DUMP(ULOG_GLOBAL, data, length, width)
