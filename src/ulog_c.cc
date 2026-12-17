#include "ulog/ulog_c.h"

#include <cstdarg>
#include <cstdio>
#include <new>
#include <string>
#include <string_view>

#include "ulog/logger.h"

namespace {

inline ulog::Logger *as_logger(struct ulog_s *logger) noexcept {
  return reinterpret_cast<ulog::Logger *>(logger);
}

inline ulog::level to_ulog_level(enum ulog_level_e lvl) noexcept {
  const int v = static_cast<int>(lvl);
  if (v <= static_cast<int>(ULOG_LEVEL_TRACE)) return ulog::level::trace;
  if (v >= static_cast<int>(ULOG_LEVEL_OFF)) return ulog::level::off;
  return static_cast<ulog::level>(v);
}

template <typename EmitFn>
void format_va_and_emit(const char *fmt, va_list ap, EmitFn &&emit) {
  char stack_buf[ULOG_STACK_BUF_SIZE];
  va_list ap_copy;
  va_copy(ap_copy, ap);
  const int n = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
  if (n < 0) {
    va_end(ap_copy);
    return;
  }
  if (static_cast<size_t>(n) < sizeof(stack_buf)) {
    va_end(ap_copy);
    emit(std::string_view(stack_buf, static_cast<size_t>(n)));
    return;
  }

  std::string overflow(static_cast<size_t>(n) + 1u, '\0');
  const int n2 = std::vsnprintf(&overflow[0], overflow.size(), fmt, ap_copy);
  va_end(ap_copy);
  if (n2 < 0) return;

  const size_t len = static_cast<size_t>(n2) < overflow.size()
                         ? static_cast<size_t>(n2)
                         : overflow.size() - 1u;
  emit(std::string_view(overflow.data(), len));
}

}  // namespace

extern "C" {

struct ulog_s *ulog_default_logger(void) {
  return reinterpret_cast<struct ulog_s *>(&ulog::get_default_logger());
}

struct ulog_s *logger_create(void) {
  auto *l = new (std::nothrow) ulog::Logger();
  if (l) {
    l->set_output_callback(nullptr);
  }
  return reinterpret_cast<struct ulog_s *>(l);
}

void logger_destroy(struct ulog_s **logger_ptr) {
  if (!logger_ptr || !*logger_ptr) return;
  ulog::Logger *l = as_logger(*logger_ptr);
  if (l != &ulog::get_default_logger()) {
    delete l;
  }
  *logger_ptr = nullptr;
}

void logger_set_user_data(struct ulog_s *logger, void *user_data) {
  if (auto *l = as_logger(logger)) l->set_user_data(user_data);
}

void logger_set_output_callback(struct ulog_s *logger, ulog_output_callback output_callback) {
  if (auto *l = as_logger(logger)) l->set_output_callback(output_callback);
}

void logger_set_flush_callback(struct ulog_s *logger, ulog_flush_callback flush_callback) {
  if (auto *l = as_logger(logger)) l->set_flush_callback(flush_callback);
}

void logger_set_output_level(struct ulog_s *logger, enum ulog_level_e level) {
  if (auto *l = as_logger(logger)) l->set_level(to_ulog_level(level));
}

void logger_enable_output(struct ulog_s *logger, bool enable) {
  if (auto *l = as_logger(logger)) l->enable_output(enable);
}

void logger_format_enable(struct ulog_s *logger, int32_t format) {
  if (auto *l = as_logger(logger)) l->enable_format(format);
}

void logger_format_disable(struct ulog_s *logger, int32_t format) {
  if (auto *l = as_logger(logger)) l->disable_format(format);
}

bool logger_check_format(struct ulog_s *logger, int32_t format) {
  auto *l = as_logger(logger);
  return l != nullptr && l->check_format(format);
}

void logger_log(struct ulog_s *logger, enum ulog_level_e level, const char *file,
                uint32_t line, const char *func, const char *fmt, ...) {
  auto *l = as_logger(logger);
  if (!l || !fmt) return;
  const int v = static_cast<int>(level);
  if (v < static_cast<int>(ULOG_LEVEL_TRACE) || v >= static_cast<int>(ULOG_LEVEL_OFF)) return;

  const ulog::level ulvl = static_cast<ulog::level>(v);
  if (!l->is_enabled(ulvl)) return;

  va_list ap;
  va_start(ap, fmt);
  format_va_and_emit(fmt, ap, [&](std::string_view msg) {
    l->log_preformatted(ulvl, file, line, func, msg);
  });
  va_end(ap);
}

void logger_raw(struct ulog_s *logger, enum ulog_level_e level, const char *fmt, ...) {
  auto *l = as_logger(logger);
  if (!l || !fmt) return;
  if (level < ULOG_LEVEL_TRACE || level > ULOG_LEVEL_RAW) return;
  if (level == ULOG_LEVEL_OFF) return;

  const ulog::level ulvl = (level == ULOG_LEVEL_RAW)
                               ? ulog::level::fatal
                               : static_cast<ulog::level>(static_cast<int>(level));
  if (!l->is_enabled(ulvl)) return;

  va_list ap;
  va_start(ap, fmt);
  format_va_and_emit(fmt, ap, [&](std::string_view msg) {
    l->raw_bytes(ulvl, msg);
  });
  va_end(ap);
}

uintptr_t logger_hex_dump(struct ulog_s *logger, const void *data, size_t length,
                          size_t width, uintptr_t base_address, bool tail_addr_out) {
  auto *l = as_logger(logger);
  if (!l) return 0;
  return l->hex_dump_raw(data, length, width, base_address, tail_addr_out);
}

uintptr_t logger_hex_dump_with_header(struct ulog_s *logger, const char *file,
                                      uint32_t line, const char *func,
                                      const char *data_expr, const void *data,
                                      size_t length, size_t width) {
  auto *l = as_logger(logger);
  if (!l) return 0;
  return l->hex_dump(data, length, width,
                     data_expr ? std::string_view(data_expr) : std::string_view("data"),
                     ulog::SourceLocation{file ? file : "", line, func ? func : ""});
}

}  // extern "C"
