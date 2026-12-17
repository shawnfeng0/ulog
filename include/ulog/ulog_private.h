#pragma once

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ulog/ulog_c.h"
#define ULOG_STR_COLOR(color) "\x1b[" color "m"

#define ULOG_STR_RESET ULOG_STR_COLOR("0")
#define ULOG_STR_GRAY ULOG_STR_COLOR("38;5;8")

#define ULOG_STR_BLACK ULOG_STR_COLOR("30")
#define ULOG_STR_RED ULOG_STR_COLOR("31")
#define ULOG_STR_GREEN ULOG_STR_COLOR("32")
#define ULOG_STR_YELLOW ULOG_STR_COLOR("33")
#define ULOG_STR_BLUE ULOG_STR_COLOR("34")
#define ULOG_STR_PURPLE ULOG_STR_COLOR("35")
#define ULOG_STR_SKYBLUE ULOG_STR_COLOR("36")
#define ULOG_STR_WHITE ULOG_STR_COLOR("37")

// Helper to extract only filename from __FILE__ (handles mixed '/' and '\\' separators).
static inline const char *ulog_get_filename(const char *filepath) {
  const char *slash = strrchr(filepath, '/');
  const char *bslash = strrchr(filepath, '\\');
  const char *sep = (slash && bslash) ? (slash > bslash ? slash : bslash)
                                      : (slash ? slash : bslash);
  return sep ? sep + 1 : filepath;
}
#if defined(__FILENAME__)
#define ULOG_FILENAME __FILENAME__
#else
#define ULOG_FILENAME ulog_get_filename(__FILE__)
#endif

#if defined(__GNUC__) || defined(__clang__)
#define ULOG_ATTRIBUTE_CHECK_FORMAT(m, n) __attribute__((format(printf, m, n)))
#else
#define ULOG_ATTRIBUTE_CHECK_FORMAT(m, n)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ULOG_OUTBUF_LEN
#define ULOG_OUTBUF_LEN 1024 /* Size of buffer used for log printout */
#endif

#if ULOG_OUTBUF_LEN < 128
#pragma message("ULOG_OUTBUF_LEN is recommended to be at least 128")
#endif

struct ulog_buffer_s {
  char log_out_buf_[ULOG_OUTBUF_LEN];
  char *cur_buf_ptr_;
};

static inline void logger_buffer_init(struct ulog_buffer_s *log_buf) {
  log_buf->cur_buf_ptr_ = log_buf->log_out_buf_;
  log_buf->log_out_buf_[0] = '\0';
}

static inline int logger_vsnprintf(struct ulog_buffer_s *buffer,
                                   const char *fmt, va_list ap) {
  char *buffer_end = buffer->log_out_buf_ + sizeof(buffer->log_out_buf_);
  ptrdiff_t buffer_length = buffer_end - buffer->cur_buf_ptr_;
  if (buffer_length <= 0) {
    return 0;
  }

  int expected_length =
      vsnprintf((buffer)->cur_buf_ptr_, (size_t)buffer_length, fmt, ap);

  if (expected_length < 0) {
    // Encoding error: keep what is already in the buffer, NUL-terminated
    *buffer->cur_buf_ptr_ = '\0';
  } else if (expected_length < buffer_length) {
    buffer->cur_buf_ptr_ += expected_length;
  } else {
    // The buffer is filled, pointing to terminating null byte ('\0')
    buffer->cur_buf_ptr_ = buffer_end - 1;
  }
  return expected_length;
}

static inline int logger_snprintf(struct ulog_buffer_s *buffer, const char *fmt,
                                  ...) {
  va_list ap;
  va_start(ap, fmt);
  int expected_length = logger_vsnprintf(buffer, fmt, ap);
  va_end(ap);
  return expected_length;
}

/**
 * Display contents in hexadecimal and ascii.
 * Same format as "hexdump -C filename"
 * @param data The starting address of the data to be displayed
 * @param length Display length starting from "data"
 * @param width How many bytes of data are displayed in each line
 * @param base_address Base address, the displayed address starts from this
 * value
 * @param tail_addr_out Tail address output, whether to output the last
 * address after output
 * @return Last output address
 */
uintptr_t logger_hex_dump(struct ulog_s *logger, const void *data,
                          size_t length, size_t width, uintptr_t base_address,
                          bool tail_addr_out);

/**
 * Raw data output, similar to printf
 * @param level Output level
 * @param fmt Format of the format string
 * @param ... Parameters in the format
 */
ULOG_ATTRIBUTE_CHECK_FORMAT(3, 4)
void logger_raw(struct ulog_s *logger, enum ulog_level_e level, const char *fmt,
                ...);

/**
 * Print log
 * Internal functions should not be called directly from outside, macros
 * such as LOG_DEBUG / LOG_INFO should be used
 * @param level Output level
 * @param file File name
 * @param func Function name
 * @param line Line number of the file
 * @param newline Whether to output a new line at the end
 * @param flush Flush the log buffer
 * @param fmt Format string, consistent with printf series functions
 * @param ...
 */
ULOG_ATTRIBUTE_CHECK_FORMAT(8, 9)
void logger_log_with_header(struct ulog_s *logger, enum ulog_level_e level,
                            const char *file, const char *func, uint32_t line,
                            bool newline, bool flush, const char *fmt, ...);

/**
 * Get time of clock_id::CLOCK_MONOTONIC
 * @return Returns the system startup time, in microseconds.
 */
uint64_t logger_monotonic_time_us();

/**
 * Get time of clock_id::CLOCK_REALTIME
 * @return Returns the real time, in microseconds.
 */
uint64_t logger_real_time_us();

#ifdef __cplusplus
}
#endif

#define ULOG_OUT_LOG(logger, level, ...)                                \
  do {                                                                  \
    logger_log_with_header(logger, level, ULOG_FILENAME, __FUNCTION__,  \
                           __LINE__, true, true, __VA_ARGS__);          \
  } while (0)

#define ULOG_OUT_RAW(logger, level, ...)      \
  do {                                        \
    logger_raw(logger, level, __VA_ARGS__);   \
  } while (0)

#define ULOG_GEN_TOKEN_FORMAT(color, format)                           \
  color ? ULOG_STR_BLUE "%s " ULOG_STR_RED "=> " ULOG_STR_GREEN format \
        : "%s => " format

#define ULOG_GEN_STRING_TOKEN_FORMAT(color)                        \
  color ? ULOG_STR_BLUE "%s " ULOG_STR_RED "=> " ULOG_STR_RED      \
                        "\"" ULOG_STR_GREEN "%s" ULOG_STR_RED "\"" \
        : "%s => \"%s\""

#ifdef __cplusplus
namespace ulog {
namespace _token {

// void *
inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, const void *value) {
  logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%p"),
                  name ? name : "unnamed", value);
}

// const char *
inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, const char *value) {
  logger_snprintf(log_buffer, ULOG_GEN_STRING_TOKEN_FORMAT(color),
                  name ? name : "unnamed", value ? value : "");
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, const unsigned char *value) {
  print(log_buffer, color, name, reinterpret_cast<const char *>(value));
}

// double/float
inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, double value) {
  logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%f"),
                  name ? name : "unnamed", value);
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, float value) {
  print(log_buffer, color, name, static_cast<double>(value));
}

// signed integer
inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, long long value) {
  logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%" PRId64),
                  name ? name : "unnamed", (int64_t)value);
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, long value) {
  print(log_buffer, color, name, static_cast<long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, int value) {
  print(log_buffer, color, name, static_cast<long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, short value) {
  print(log_buffer, color, name, static_cast<long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, char value) {
  print(log_buffer, color, name, static_cast<long long>(value));
}

// unsigned integer
inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, unsigned long long value) {
  logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%" PRIu64),
                  name ? name : "unnamed", (uint64_t)value);
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, unsigned long value) {
  print(log_buffer, color, name, static_cast<unsigned long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, unsigned int value) {
  print(log_buffer, color, name, static_cast<unsigned long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, unsigned short value) {
  print(log_buffer, color, name, static_cast<unsigned long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, unsigned char value) {
  print(log_buffer, color, name, static_cast<unsigned long long>(value));
}

inline void print(struct ulog_buffer_s *log_buffer, bool color,
                  const char *name, bool value) {
  print(log_buffer, color, name, static_cast<unsigned long long>(value));
}

}  // namespace _token
}  // namespace ulog

#define ULOG_OUT_TOKEN_IMPLEMENT(log_buffer, color, token) \
  ulog::_token::print(log_buffer, color, #token, (token))

#else
// C version: implemented through GCC extension
#if defined(__GNUC__) || defined(__clang__)
#define ULOG_IS_SAME_TYPE(var, type) \
  __builtin_types_compatible_p(__typeof__(var), __typeof__(type))
#else
#pragma message( \
    "LOG_TOKEN is not available, plese use c++11 or clang or gcc compiler.")
#define ULOG_IS_SAME_TYPE(var, type) false
#endif

#define ULOG_OUT_TOKEN_IMPLEMENT(log_buffer, color, token)                     \
  do {                                                                         \
    if (ULOG_IS_SAME_TYPE(token, float) || ULOG_IS_SAME_TYPE(token, double)) { \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%f"), #token,  \
                      token);                                                  \
    } else if (ULOG_IS_SAME_TYPE(token, bool)) {                               \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%d"), #token,  \
                      ((int)(intptr_t)(token)) ? 1 : 0);                       \
      /* Signed integer */                                                     \
    } else if (ULOG_IS_SAME_TYPE(token, char) ||                               \
               ULOG_IS_SAME_TYPE(token, signed char) ||                        \
               ULOG_IS_SAME_TYPE(token, short) ||                              \
               ULOG_IS_SAME_TYPE(token, int) ||                                \
               ULOG_IS_SAME_TYPE(token, long) ||                               \
               ULOG_IS_SAME_TYPE(token, long long)) {                          \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%" PRId64),    \
                      #token, (int64_t)(token));                               \
      /* Unsigned integer */                                                   \
    } else if (ULOG_IS_SAME_TYPE(token, unsigned char) ||                      \
               ULOG_IS_SAME_TYPE(token, unsigned short) ||                     \
               ULOG_IS_SAME_TYPE(token, unsigned int) ||                       \
               ULOG_IS_SAME_TYPE(token, unsigned long) ||                      \
               ULOG_IS_SAME_TYPE(token, unsigned long long)) {                 \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%" PRIu64),    \
                      #token, (uint64_t)(token));                              \
    } else if (ULOG_IS_SAME_TYPE(token, char *) ||                             \
               ULOG_IS_SAME_TYPE(token, const char *) ||                       \
               ULOG_IS_SAME_TYPE(token, signed char *) ||                      \
               ULOG_IS_SAME_TYPE(token, const signed char *) ||                \
               ULOG_IS_SAME_TYPE(token, unsigned char *) ||                    \
               ULOG_IS_SAME_TYPE(token, const unsigned char *) ||              \
               ULOG_IS_SAME_TYPE(token, char[]) ||                             \
               ULOG_IS_SAME_TYPE(token, const char[]) ||                       \
               ULOG_IS_SAME_TYPE(token, unsigned char[]) ||                    \
               ULOG_IS_SAME_TYPE(token, const unsigned char[])) {              \
      /* Arrays can be changed to pointer types by (var) +1, but this is not   \
       * compatible with (void *) types */                                     \
      const char *_ulog_value = (const char *)(uintptr_t)(token);              \
      logger_snprintf(log_buffer, ULOG_GEN_STRING_TOKEN_FORMAT(color), #token, \
                      _ulog_value ? _ulog_value : "NULL");                     \
    } else if (ULOG_IS_SAME_TYPE(token, void *) ||                             \
               ULOG_IS_SAME_TYPE(token, short *) ||                            \
               ULOG_IS_SAME_TYPE(token, unsigned short *) ||                   \
               ULOG_IS_SAME_TYPE(token, int *) ||                              \
               ULOG_IS_SAME_TYPE(token, unsigned int *) ||                     \
               ULOG_IS_SAME_TYPE(token, long *) ||                             \
               ULOG_IS_SAME_TYPE(token, unsigned long *) ||                    \
               ULOG_IS_SAME_TYPE(token, long long *) ||                        \
               ULOG_IS_SAME_TYPE(token, unsigned long long *) ||               \
               ULOG_IS_SAME_TYPE(token, float *) ||                            \
               ULOG_IS_SAME_TYPE(token, double *)) {                           \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "%p"), #token,  \
                      (void *)(uintptr_t)(token));                             \
    } else {                                                                   \
      logger_snprintf(log_buffer, ULOG_GEN_TOKEN_FORMAT(color, "(none)"),      \
                      #token);                                                 \
    }                                                                          \
  } while (0)
#endif

#define ULOG_OUT_TOKEN(logger, token)                                      \
  do {                                                                     \
    struct ulog_s *_ulog_internal_logger_ = (logger);                      \
    struct ulog_buffer_s _ulog_internal_buf_;                              \
    logger_buffer_init(&_ulog_internal_buf_);                              \
    ULOG_OUT_TOKEN_IMPLEMENT(                                              \
        &_ulog_internal_buf_,                                              \
        logger_check_format(_ulog_internal_logger_, ULOG_F_COLOR), token); \
    LOGGER_LOCAL_DEBUG(_ulog_internal_logger_, "%s",                       \
                       _ulog_internal_buf_.log_out_buf_);                  \
  } while (0)

#define ULOG_EXPAND(...) __VA_ARGS__

#define ULOG_ARG_COUNT_N(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, \
                         _13, _14, _15, _16, N, ...)                        \
  N

/**
 * Get the number of parameters of the function-like macro (1..16)
 */
#define ULOG_ARG_COUNT(...)                                            \
  ULOG_EXPAND(ULOG_ARG_COUNT_N(__VA_ARGS__, 16, 15, 14, 13, 12, 11,    \
                               10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0))

/**
 * String concatenation
 */
#define ULOG_MACRO_CONCAT_PRIVATE(l, r) l##r
#define ULOG_MACRO_CONCAT(l, r) ULOG_MACRO_CONCAT_PRIVATE(l, r)
#define ULOG_UNIQUE(name) ULOG_MACRO_CONCAT(name, __LINE__)

#define ULOG_OUT_TOKEN_WRAPPER(log_buffer, color, token, left)         \
  do {                                                                 \
    ULOG_OUT_TOKEN_IMPLEMENT(log_buffer, color, token);                \
    if (left)                                                          \
      logger_snprintf(log_buffer, (color) ? ULOG_STR_RED ", " : ", "); \
    else if (color)                                                    \
      logger_snprintf(log_buffer, ULOG_STR_RESET);                     \
  } while (0)

#define ULOG_TOKEN_AUX_1(buf, col, _1) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 0);
#define ULOG_TOKEN_AUX_2(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_1(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_3(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_2(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_4(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_3(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_5(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_4(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_6(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_5(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_7(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_6(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_8(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_7(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_9(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);  \
  ULOG_EXPAND(ULOG_TOKEN_AUX_8(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_10(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_9(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_11(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_10(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_12(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_11(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_13(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_12(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_14(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_13(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_15(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_14(buf, col, __VA_ARGS__))
#define ULOG_TOKEN_AUX_16(buf, col, _1, ...) \
  ULOG_OUT_TOKEN_WRAPPER(buf, col, _1, 1);   \
  ULOG_EXPAND(ULOG_TOKEN_AUX_15(buf, col, __VA_ARGS__))

#define ULOG_OUT_MULTI_TOKEN(logger, ...)                             \
  do {                                                                \
    struct ulog_s *_ulog_internal_logger_ = (logger);                 \
    const bool _ulog_internal_color_ =                                \
        logger_check_format(_ulog_internal_logger_, ULOG_F_COLOR);    \
    struct ulog_buffer_s _ulog_internal_buf_;                         \
    logger_buffer_init(&_ulog_internal_buf_);                         \
    ULOG_EXPAND(ULOG_MACRO_CONCAT(ULOG_TOKEN_AUX_,                    \
                                  ULOG_ARG_COUNT(__VA_ARGS__))(       \
        &_ulog_internal_buf_, _ulog_internal_color_, __VA_ARGS__))    \
    LOGGER_LOCAL_DEBUG(_ulog_internal_logger_, "%s",                  \
                       _ulog_internal_buf_.log_out_buf_);             \
  } while (0)

#define ULOG_FORMAT_FOR_TIME_CODE(logger, string_format, time_format, unit) \
  logger_check_format(logger, ULOG_F_COLOR) ? ULOG_STR_GREEN                \
      "time " ULOG_STR_RED "{ " ULOG_STR_BLUE string_format ULOG_STR_RED    \
      " } => " ULOG_STR_GREEN time_format ULOG_STR_RED unit                 \
                                            : "time { " string_format       \
                                              " } => " time_format unit

#define ULOG_TIME_CODE(logger, ...)                                            \
  __extension__({                                                              \
    struct ulog_s *ULOG_UNIQUE(_ulog_l) = (logger);                            \
    uint64_t ULOG_UNIQUE(start) = logger_monotonic_time_us();                  \
    __VA_ARGS__;                                                               \
    uint64_t ULOG_UNIQUE(diff) =                                               \
        logger_monotonic_time_us() - ULOG_UNIQUE(start);                       \
    const char *ULOG_UNIQUE(code_str) = #__VA_ARGS__;                          \
    LOGGER_LOCAL_DEBUG(                                                        \
        ULOG_UNIQUE(_ulog_l),                                                  \
        ULOG_FORMAT_FOR_TIME_CODE(ULOG_UNIQUE(_ulog_l), "%.64s%s", "%" PRIu64, \
                                  "us"),                                       \
        ULOG_UNIQUE(code_str),                                                 \
        strlen(ULOG_UNIQUE(code_str)) > 64 ? "..." : "", ULOG_UNIQUE(diff));   \
    ULOG_UNIQUE(diff);                                                         \
  })

#define ULOG_GEN_COLOR_FORMAT_FOR_HEX_DUMP(place1, place2, place3, place4)    \
  ULOG_STR_RED place1 ULOG_STR_GREEN place2 ULOG_STR_RED place3 ULOG_STR_BLUE \
      place4

#define ULOG_HEX_DUMP_FORMAT(logger)                                           \
  logger_check_format(logger, ULOG_F_COLOR)                                    \
      ? ULOG_STR_GREEN                                                         \
      "hex_dump" ULOG_GEN_COLOR_FORMAT_FOR_HEX_DUMP("(", "data", ":", "%s")    \
          ULOG_GEN_COLOR_FORMAT_FOR_HEX_DUMP(", ", "length", ":", "%" PRIuMAX) \
              ULOG_GEN_COLOR_FORMAT_FOR_HEX_DUMP(                              \
                  ", ", "width", ":", "%" PRIuMAX ULOG_STR_RED ") =>")         \
      : "hex_dump(data:%s, length:%" PRIuMAX ", width:%" PRIuMAX ") =>"

#define ULOG_HEX_DUMP(logger, data, length, width)                             \
  __extension__({                                                              \
    struct ulog_s *ULOG_UNIQUE(_ulog_l) = (logger);                            \
    const void *ULOG_UNIQUE(_ulog_d) = (data);                                 \
    const size_t ULOG_UNIQUE(_ulog_len) = (length);                            \
    const size_t ULOG_UNIQUE(_ulog_w) = (width);                               \
    LOGGER_LOCAL_DEBUG(ULOG_UNIQUE(_ulog_l),                                   \
                       ULOG_HEX_DUMP_FORMAT(ULOG_UNIQUE(_ulog_l)), #data,      \
                       (uintmax_t)ULOG_UNIQUE(_ulog_len),                      \
                       (uintmax_t)ULOG_UNIQUE(_ulog_w));                       \
    logger_hex_dump(ULOG_UNIQUE(_ulog_l), ULOG_UNIQUE(_ulog_d),                \
                    ULOG_UNIQUE(_ulog_len), ULOG_UNIQUE(_ulog_w),              \
                    (uintptr_t)ULOG_UNIQUE(_ulog_d), true);                    \
  })
