#pragma once

// Single C++17 core for ulog.
//
// Features:
//   - Zero-string-preprocessing frontend: BasicLogger::dispatch_ checks levels
//     and captures only scalar metadata before forwarding (CallSite, RecordMeta,
//     format string, Args&&...) directly to the Backend policy.
//   - Stage 1 TextBackend: binary-safe (data, len) callbacks and direct
//     zero-copy ReserveWriter support with zero-truncation overflow fallback.
//   - Atomic hot-switching of level, output enable, and format flags.
//   - Modern C++17 helpers: hex_dump, time_code, token, and variadic tokens.

#ifdef __cplusplus

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__has_include)
#  if __has_include(<version>)
#    include <version>
#  endif
#endif

// Select the format backend:
//   ULOG_FMT_USE_STD=1  -> C++20 std::format
//   ULOG_FMT_USE_STD=0  -> {fmt} library
//   unspecified         -> auto-detect std::format in C++20+, else {fmt}
#if defined(ULOG_FMT_USE_STD)
#  if ULOG_FMT_USE_STD
#    include <format>
#    define ULOG_FMT_USE_STD_ 1
#  else
#    include <fmt/format.h>
#    define ULOG_FMT_USE_STD_ 0
#  endif
#elif defined(__cpp_lib_format) && __cpp_lib_format >= 202106L
#  include <format>
#  define ULOG_FMT_USE_STD_ 1
#else
#  include <fmt/format.h>
#  define ULOG_FMT_USE_STD_ 0
#endif

#if ULOG_FMT_USE_STD_ || (defined(__cpp_consteval) && __cpp_consteval >= 201811L)
#  define ULOG_FMT_STRLIT_CTOR consteval
#else
#  define ULOG_FMT_STRLIT_CTOR
#endif

#ifndef ULOG_STACK_BUF_SIZE
#  define ULOG_STACK_BUF_SIZE 512
#endif

#include "ulog/platform.h"

namespace ulog {

// ---------------------------------------------------------------------------
// Log level
// ---------------------------------------------------------------------------
enum class level : int {
  trace = 0,
  debug = 1,
  info  = 2,
  warn  = 3,
  error = 4,
  fatal = 5,
  off   = 6,
};

// ---------------------------------------------------------------------------
// Output format flags
// ---------------------------------------------------------------------------
constexpr int kFormatColor    = 1 << 0;
constexpr int kFormatNumber   = 1 << 1;
constexpr int kFormatTime     = 1 << 2;
constexpr int kFormatPid      = 1 << 3;
constexpr int kFormatLevel    = 1 << 4;
constexpr int kFormatFileLine = 1 << 5;
constexpr int kFormatFunction = 1 << 6;

constexpr int kDefaultFormat =
    kFormatColor | kFormatTime | kFormatPid |
    kFormatLevel | kFormatFileLine | kFormatFunction;

// ---------------------------------------------------------------------------
// Binary-safe callback types & direct queue reserve-write contract
// ---------------------------------------------------------------------------
using OutputCallback = int (*)(void* user_data, const void* data, size_t len);
using FlushCallback  = void (*)(void* user_data);

using output_callback_t = OutputCallback;
using flush_callback_t  = FlushCallback;

struct ReserveSlot {
  void* data      = nullptr;
  size_t capacity = 0;
  alignas(std::max_align_t) std::byte storage[64]{};
};

struct ReserveWriter {
  bool (*reserve)(void* user_data, size_t requested_len, ReserveSlot* slot) = nullptr;
  void (*commit)(void* user_data, ReserveSlot* slot, size_t written_len)  = nullptr;
  void (*abort)(void* user_data, ReserveSlot* slot)                       = nullptr;
  size_t initial_reserve_hint = 256;

  explicit operator bool() const noexcept {
    return reserve != nullptr && commit != nullptr && abort != nullptr;
  }
};

// ---------------------------------------------------------------------------
// Zero-string-preprocessing pipeline descriptors
// ---------------------------------------------------------------------------
struct SourceLocation {
  const char* file = "";
  uint32_t line    = 0;
  const char* func = "";

  static constexpr SourceLocation current(
      const char* f  = __builtin_FILE(),
      uint32_t l     = static_cast<uint32_t>(__builtin_LINE()),
      const char* fn = __builtin_FUNCTION()) noexcept {
    return {f, l, fn};
  }
};

struct CallSite {
  const char* file     = "";
  uint32_t line        = 0;
  const char* func     = "";
  std::string_view fmt{};
};

struct RecordMeta {
  uint64_t timestamp_us = 0;
  uint32_t seq          = 0;
  int32_t pid           = 0;
  int64_t tid           = 0;
  uint32_t format_flags = 0;
  level lvl             = level::trace;
  bool raw              = false;
  bool newline          = true;
};

template <typename T>
struct NamedToken {
  std::string_view name;
  const T& value;
};

template <typename T>
constexpr NamedToken<T> nv(std::string_view name, const T& value) noexcept {
  return {name, value};
}

// ---------------------------------------------------------------------------
// detail namespace – internal helpers
// ---------------------------------------------------------------------------
namespace detail {

template <typename T>
struct identity {
  using type = T;
};

template <typename T>
using non_deducible = typename identity<T>::type;

#if ULOG_FMT_USE_STD_
template <typename... Args>
using format_string = std::format_string<Args...>;
#else
template <typename... Args>
using format_string = fmt::format_string<Args...>;
#endif

template <typename FmtStr>
constexpr std::string_view format_string_view(const FmtStr& f) noexcept {
#if ULOG_FMT_USE_STD_
  return f.get();
#else
  const fmt::string_view sv = f;
  return std::string_view(sv.data(), sv.size());
#endif
}

template <typename... Args>
inline size_t do_format_to_n(char* dst, size_t cap, format_string<Args...> f, Args&&... args) {
  char dummy = '\0';
  char* target = (cap > 0 && dst != nullptr) ? dst : &dummy;
  const size_t n = (dst != nullptr) ? (std::min)(cap, static_cast<size_t>(PTRDIFF_MAX)) : 0u;
#if ULOG_FMT_USE_STD_
  const auto res = std::format_to_n(target, static_cast<std::ptrdiff_t>(n), f, std::forward<Args>(args)...);
  return static_cast<size_t>(res.size);
#else
  const auto res = fmt::format_to_n(target, n, f, std::forward<Args>(args)...);
  return static_cast<size_t>(res.size);
#endif
}

template <typename... Args>
struct loc_fmt_str {
  format_string<Args...> fmt;
  const char* file;
  uint32_t line;
  const char* func;

  constexpr loc_fmt_str(const loc_fmt_str&) = default;
  constexpr loc_fmt_str(loc_fmt_str&&)      = default;

  template <typename S,
            typename = std::enable_if_t<!std::is_same_v<std::decay_t<S>, loc_fmt_str>>>
  ULOG_FMT_STRLIT_CTOR loc_fmt_str(S&& s,
                                   const char* f  = __builtin_FILE(),
                                   uint32_t l     = static_cast<uint32_t>(__builtin_LINE()),
                                   const char* fn = __builtin_FUNCTION())
      : fmt(std::forward<S>(s)), file(f), line(l), func(fn) {}
};

// Extracts only the filename component from __FILE__ (handles '/' and '\\').
inline const char* basename(const char* path) noexcept {
  if (!path) return "";
  const char* slash  = std::strrchr(path, '/');
  const char* bslash = std::strrchr(path, '\\');
  const char* sep    = (slash && bslash) ? (slash > bslash ? slash : bslash)
                                         : (slash ? slash : bslash);
  return sep ? sep + 1 : path;
}

constexpr const char* kColorReset  = "\x1b[0m";
constexpr const char* kColorGray   = "\x1b[38;5;8m";
constexpr const char* kColorWhite  = "\x1b[37m";
constexpr const char* kColorBlue   = "\x1b[34m";
constexpr const char* kColorGreen  = "\x1b[32m";
constexpr const char* kColorYellow = "\x1b[33m";
constexpr const char* kColorRed    = "\x1b[31m";
constexpr const char* kColorPurple = "\x1b[35m";

struct level_info {
  const char* color;
  const char* mark;
};

constexpr level_info kLevelTable[] = {
    {kColorWhite,  "T"},  // trace
    {kColorBlue,   "D"},  // debug
    {kColorGreen,  "I"},  // info
    {kColorYellow, "W"},  // warn
    {kColorRed,    "E"},  // error
    {kColorPurple, "F"},  // fatal
};

// Two-pass-capable bounded writer: always tracks full untruncated `total`.
struct BoundedBuffer {
  char* data   = nullptr;
  size_t cap   = 0;
  size_t total = 0;

  [[nodiscard]] size_t written() const noexcept { return total < cap ? total : cap; }
  [[nodiscard]] size_t remaining() const noexcept { return total < cap ? (cap - total) : 0u; }
  [[nodiscard]] char* cursor() const noexcept {
    return (data != nullptr && total < cap) ? (data + total) : nullptr;
  }

  void append(const char* ptr, size_t len) noexcept {
    if (len == 0) return;
    if (ptr != nullptr && data != nullptr && total < cap) {
      const size_t avail  = cap - total;
      const size_t copy_n = len < avail ? len : avail;
      std::memcpy(data + total, ptr, copy_n);
    }
    total += len;
  }

  void append(std::string_view sv) noexcept { append(sv.data(), sv.size()); }

  void push_back(char ch) noexcept {
    if (data != nullptr && total < cap) {
      data[total] = ch;
    }
    ++total;
  }

  void append_uint(uint64_t val, int min_width = 0) noexcept {
    char digits[32];
    int count = 0;
    do {
      digits[count++] = static_cast<char>('0' + (val % 10u));
      val /= 10u;
    } while (val != 0u);
    for (int i = count; i < min_width; ++i) {
      push_back('0');
    }
    for (int i = count - 1; i >= 0; --i) {
      push_back(digits[i]);
    }
  }

  void append_int(int64_t val) noexcept {
    if (val < 0) {
      push_back('-');
      const uint64_t uv = uint64_t{0} - static_cast<uint64_t>(val);
      append_uint(uv);
      return;
    }
    append_uint(static_cast<uint64_t>(val));
  }

  void append_hex(uintptr_t val, int min_width = 0) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    char digits[sizeof(uintptr_t) * 2u + 1u];
    int count = 0;
    do {
      digits[count++] = kHex[val & 0xFu];
      val >>= 4u;
    } while (val != 0u);
    for (int i = count; i < min_width; ++i) {
      push_back('0');
    }
    for (int i = count - 1; i >= 0; --i) {
      push_back(digits[i]);
    }
  }

  template <typename... Args>
  void append_formatted(format_string<Args...> fmt_str, Args&&... args) {
    const size_t n = do_format_to_n(cursor(), remaining(), fmt_str, std::forward<Args>(args)...);
    total += n;
  }
};

inline void format_header(BoundedBuffer& buf, const CallSite& site, const RecordMeta& meta) noexcept {
  const int li = static_cast<int>(meta.lvl);
  if (li < 0 || li >= static_cast<int>(level::off)) return;

  const auto& lv   = kLevelTable[li];
  const auto has   = [&](int flag) noexcept -> bool {
    return (meta.format_flags & static_cast<uint32_t>(flag)) != 0u;
  };
  const bool col = has(kFormatColor);

  if (has(kFormatNumber | kFormatTime | kFormatLevel) && col) {
    buf.append(lv.color);
  }

  if (has(kFormatNumber)) {
    buf.push_back('#');
    buf.append_uint(meta.seq, 6);
    buf.push_back(' ');
  }

  if (has(kFormatTime)) {
    const std::time_t s = static_cast<std::time_t>(meta.timestamp_us / 1000000ULL);
    const uint64_t ms   = (meta.timestamp_us % 1000000ULL) / 1000ULL;
    std::tm lt{};
    if (!platform::localtime_safe(s, &lt)) {
      std::memset(&lt, 0, sizeof(lt));
      lt.tm_year = 70;
      lt.tm_mday = 1;
    }
    buf.append_uint(static_cast<uint64_t>(lt.tm_year + 1900), 4);
    buf.push_back('-');
    buf.append_uint(static_cast<uint64_t>(lt.tm_mon + 1), 2);
    buf.push_back('-');
    buf.append_uint(static_cast<uint64_t>(lt.tm_mday), 2);
    buf.push_back(' ');
    buf.append_uint(static_cast<uint64_t>(lt.tm_hour), 2);
    buf.push_back(':');
    buf.append_uint(static_cast<uint64_t>(lt.tm_min), 2);
    buf.push_back(':');
    buf.append_uint(static_cast<uint64_t>(lt.tm_sec), 2);
    buf.push_back('.');
    buf.append_uint(ms, 3);
    buf.push_back(' ');
  }

  if (has(kFormatPid)) {
    buf.append_int(meta.pid);
    buf.push_back('-');
    buf.append_int(meta.tid);
    buf.push_back(' ');
  }

  if (has(kFormatLevel)) {
    buf.append(lv.mark);
  }

  if (has(kFormatLevel | kFormatFileLine | kFormatFunction) && col) {
    buf.append(kColorGray);
  }

  if (has(kFormatLevel) && has(kFormatFileLine | kFormatFunction)) {
    buf.push_back(' ');
  }

  if (has(kFormatFileLine | kFormatFunction)) {
    buf.push_back('(');
    if (has(kFormatFileLine)) {
      buf.append(basename(site.file));
      buf.push_back(':');
      buf.append_uint(site.line);
    }
    if (has(kFormatFunction)) {
      if (has(kFormatFileLine)) {
        buf.push_back(' ');
      }
      buf.append(site.func ? site.func : "");
    }
    buf.push_back(')');
  }

  if (has(kFormatLevel | kFormatFileLine | kFormatFunction)) {
    buf.push_back(' ');
  }
}

template <typename... Args>
inline void append_vformatted(std::string& out, std::string_view fmt_sv, Args&... args) {
#if ULOG_FMT_USE_STD_
  std::vformat_to(std::back_inserter(out), fmt_sv, std::make_format_args(args...));
#else
  fmt::vformat_to(std::back_inserter(out), fmt::string_view(fmt_sv.data(), fmt_sv.size()),
                  fmt::make_format_args(args...));
#endif
}

template <typename... Args>
inline void append_formatted_record(std::string& out, const CallSite& site, const RecordMeta& meta, Args&... args) {
  const int li     = static_cast<int>(meta.lvl);
  const bool valid = li >= 0 && li < static_cast<int>(level::off);
  const bool col   = valid && !meta.raw &&
                     ((meta.format_flags & static_cast<uint32_t>(kFormatColor)) != 0u);

  if (!meta.raw) {
    char hdr_stack[256];
    BoundedBuffer hdr_buf{hdr_stack, sizeof(hdr_stack), 0};
    format_header(hdr_buf, site, meta);
    if (col) {
      hdr_buf.append(kLevelTable[li].color);
    }
    if (hdr_buf.total <= sizeof(hdr_stack)) {
      out.append(hdr_stack, hdr_buf.total);
    } else {
      const size_t base = out.size();
      out.resize(base + hdr_buf.total);
      BoundedBuffer big_buf{&out[base], hdr_buf.total, 0};
      format_header(big_buf, site, meta);
      if (col) {
        big_buf.append(kLevelTable[li].color);
      }
    }
  }

  append_vformatted(out, site.fmt, args...);

  if (!meta.raw) {
    if (col) {
      out.append(kColorReset);
    }
    if (meta.newline) {
      out.push_back('\n');
    }
  }
}

template <typename T>
inline void format_token_item(BoundedBuffer& buf, bool color, std::string_view name, const T& val) {
  using D = std::decay_t<T>;

  if (color) buf.append(kColorBlue);
  buf.append(name.empty() ? "unnamed" : name);
  if (color) {
    buf.push_back(' ');
    buf.append(kColorRed);
    buf.append("=> ");
  } else {
    buf.append(" => ");
  }

  if constexpr (std::is_same_v<D, bool>) {
    if (color) buf.append(kColorGreen);
    buf.append(val ? "true" : "false");
  } else if constexpr (std::is_same_v<D, std::nullptr_t>) {
    if (color) buf.append(kColorGreen);
    buf.append("nullptr");
  } else if constexpr (std::is_same_v<D, const char*> || std::is_same_v<D, char*> ||
                       std::is_same_v<D, const signed char*> || std::is_same_v<D, signed char*> ||
                       std::is_same_v<D, const unsigned char*> || std::is_same_v<D, unsigned char*>) {
    const void* raw_ptr = static_cast<const void*>(val);
    if (!raw_ptr) {
      if (color) buf.append(kColorGreen);
      buf.append("NULL");
    } else {
      const char* s = static_cast<const char*>(raw_ptr);
      if (color) {
        buf.append(kColorRed);
        buf.push_back('"');
        buf.append(kColorGreen);
        buf.append(s);
        buf.append(kColorRed);
        buf.push_back('"');
      } else {
        buf.push_back('"');
        buf.append(s);
        buf.push_back('"');
      }
    }
  } else if constexpr (std::is_same_v<D, std::string> || std::is_same_v<D, std::string_view>) {
    const std::string_view sv(val);
    if (color) {
      buf.append(kColorRed);
      buf.push_back('"');
      buf.append(kColorGreen);
      buf.append(sv);
      buf.append(kColorRed);
      buf.push_back('"');
    } else {
      buf.push_back('"');
      buf.append(sv);
      buf.push_back('"');
    }
  } else if constexpr (std::is_pointer_v<D> && !std::is_function_v<std::remove_pointer_t<D>>) {
    if (color) buf.append(kColorGreen);
    if (val == nullptr) {
      buf.append("nullptr");
    } else {
      buf.append("0x");
      buf.append_hex(reinterpret_cast<uintptr_t>(static_cast<const volatile void*>(val)));
    }
  } else if constexpr (std::is_integral_v<D>) {
    if (color) buf.append(kColorGreen);
    if constexpr (std::is_signed_v<D>) {
      buf.append_int(static_cast<int64_t>(val));
    } else {
      buf.append_uint(static_cast<uint64_t>(val));
    }
  } else {
    if (color) buf.append(kColorGreen);
    buf.append_formatted("{}", val);
  }
}

template <typename... Ts>
inline size_t format_tokens_to_buffer(char* dst, size_t cap, bool color, const NamedToken<Ts>&... items) {
  BoundedBuffer buf{dst, cap, 0};
  size_t idx = 0;
  auto emit_one = [&](const auto& item) {
    if (idx > 0) {
      if (color) {
        buf.append(kColorRed);
      }
      buf.append(", ");
    }
    format_token_item(buf, color, item.name, item.value);
    ++idx;
  };
  (emit_one(items), ...);
  if (color) {
    buf.append(kColorReset);
  }
  return buf.total;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Stage 1 default text formatting backend
// ---------------------------------------------------------------------------
class TextBackend {
 public:
  static int default_output(void*, const void* data, size_t len) noexcept {
    if (!data || len == 0) return 0;
    const size_t n = std::fwrite(data, 1u, len, stdout);
    return n > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(n);
  }

  void set_user_data(void* user_data) noexcept { user_data_ = user_data; }
  [[nodiscard]] void* user_data() const noexcept { return user_data_; }

  void set_output_callback(OutputCallback cb) noexcept { output_cb_ = cb; }
  void set_output_callback(OutputCallback cb, void* user_data) noexcept {
    output_cb_ = cb;
    user_data_ = user_data;
  }

  void set_reserve_writer(ReserveWriter rw) noexcept { reserve_writer_ = rw; }
  void set_reserve_writer(ReserveWriter rw, void* user_data) noexcept {
    reserve_writer_ = rw;
    user_data_      = user_data;
  }

  void set_flush_callback(FlushCallback cb) noexcept { flush_cb_ = cb; }

  [[nodiscard]] bool is_ready() const noexcept {
    return static_cast<bool>(reserve_writer_) || output_cb_ != nullptr;
  }

  void flush() const noexcept {
    if (flush_cb_) {
      flush_cb_(user_data_);
    }
  }

  int emit_raw(const void* data, size_t len) noexcept {
    if (!data || len == 0) return 0;
    if (reserve_writer_) {
      ReserveSlot slot{};
      if (!reserve_writer_.reserve(user_data_, len, &slot) ||
          slot.data == nullptr || slot.capacity < len) {
        if (slot.data != nullptr) {
          reserve_writer_.abort(user_data_, &slot);
        }
        return 0;
      }
      std::memcpy(slot.data, data, len);
      reserve_writer_.commit(user_data_, &slot, len);
      return len > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(len);
    }
    if (output_cb_) {
      return output_cb_(user_data_, data, len);
    }
    return 0;
  }

  template <typename... Args>
  void log(const CallSite& site, const RecordMeta& meta, detail::format_string<Args...> fmt_str, Args&&... args) {
    if (!is_ready()) return;

    auto render = [&](char* dst, size_t cap) -> size_t {
      detail::BoundedBuffer buf{dst, cap, 0};
      const int li     = static_cast<int>(meta.lvl);
      const bool valid = li >= 0 && li < static_cast<int>(level::off);
      const bool col   = valid && !meta.raw &&
                         ((meta.format_flags & static_cast<uint32_t>(kFormatColor)) != 0u);

      if (!meta.raw) {
        detail::format_header(buf, site, meta);
        if (col) {
          buf.append(detail::kLevelTable[li].color);
        }
      }

      buf.append_formatted(fmt_str, std::forward<Args>(args)...);

      if (!meta.raw) {
        if (col) {
          buf.append(detail::kColorReset);
        }
        if (meta.newline) {
          buf.push_back('\n');
        }
      }
      return buf.total;
    };

    if (reserve_writer_) {
      ReserveSlot slot{};
      const size_t hint = reserve_writer_.initial_reserve_hint > 0 ? reserve_writer_.initial_reserve_hint : 256u;
      if (!reserve_writer_.reserve(user_data_, hint, &slot) || slot.data == nullptr || slot.capacity == 0) {
        if (slot.data != nullptr) {
          reserve_writer_.abort(user_data_, &slot);
        }
        return;
      }

      const size_t needed = render(static_cast<char*>(slot.data), slot.capacity);
      if (needed == 0) {
        reserve_writer_.abort(user_data_, &slot);
        return;
      }
      if (needed <= slot.capacity) {
        reserve_writer_.commit(user_data_, &slot, needed);
        return;
      }

      reserve_writer_.abort(user_data_, &slot);
      ReserveSlot exact_slot{};
      if (!reserve_writer_.reserve(user_data_, needed, &exact_slot) ||
          exact_slot.data == nullptr || exact_slot.capacity == 0) {
        if (exact_slot.data != nullptr) {
          reserve_writer_.abort(user_data_, &exact_slot);
        }
        return;
      }
      const size_t n2         = render(static_cast<char*>(exact_slot.data), exact_slot.capacity);
      const size_t commit_len = n2 < exact_slot.capacity ? n2 : exact_slot.capacity;
      if (commit_len == 0) {
        reserve_writer_.abort(user_data_, &exact_slot);
        return;
      }
      reserve_writer_.commit(user_data_, &exact_slot, commit_len);
      return;
    }

    char stack_buf[ULOG_STACK_BUF_SIZE];
    const size_t needed = render(stack_buf, sizeof(stack_buf));
    if (needed == 0) return;

    if (needed <= sizeof(stack_buf)) {
      (void)output_cb_(user_data_, stack_buf, needed);
      return;
    }

    std::string overflow(needed, '\0');
    const size_t n2       = render(&overflow[0], overflow.size());
    const size_t emit_len = n2 < overflow.size() ? n2 : overflow.size();
    if (emit_len > 0) {
      (void)output_cb_(user_data_, overflow.data(), emit_len);
    }
  }

 private:
  OutputCallback output_cb_ = default_output;
  FlushCallback flush_cb_   = nullptr;
  ReserveWriter reserve_writer_{};
  void* user_data_          = nullptr;
};

// ---------------------------------------------------------------------------
// BasicLogger – Single C++17 Core with atomic configuration & zero string work
// ---------------------------------------------------------------------------
template <typename Backend = TextBackend>
class BasicLogger {
 public:
  BasicLogger() = default;
  explicit BasicLogger(Backend backend) : backend_(std::move(backend)) {}
  ~BasicLogger() = default;

  BasicLogger(const BasicLogger&)            = delete;
  BasicLogger& operator=(const BasicLogger&) = delete;
  BasicLogger(BasicLogger&&)                 = delete;
  BasicLogger& operator=(BasicLogger&&)      = delete;

  // --- Atomic hot-switch configuration (REQ-6A) ---
  void set_level(level lvl) noexcept { level_.store(static_cast<int>(lvl), std::memory_order_relaxed); }
  [[nodiscard]] level get_level() const noexcept {
    return static_cast<level>(level_.load(std::memory_order_relaxed));
  }

  void enable_output(bool enable) noexcept { output_enabled_.store(enable, std::memory_order_relaxed); }
  [[nodiscard]] bool is_output_enabled() const noexcept {
    return output_enabled_.load(std::memory_order_relaxed);
  }

  void set_format(int flags) noexcept { format_.store(static_cast<uint32_t>(flags), std::memory_order_relaxed); }
  [[nodiscard]] uint32_t format() const noexcept { return format_.load(std::memory_order_relaxed); }

  void enable_format(int flags) noexcept {
    format_.fetch_or(static_cast<uint32_t>(flags), std::memory_order_relaxed);
  }
  void disable_format(int flags) noexcept {
    format_.fetch_and(~static_cast<uint32_t>(flags), std::memory_order_relaxed);
  }
  [[nodiscard]] bool check_format(int flags) const noexcept {
    return (format_.load(std::memory_order_relaxed) & static_cast<uint32_t>(flags)) != 0u;
  }

  [[nodiscard]] bool is_enabled(level lvl) const noexcept {
    const int li      = static_cast<int>(lvl);
    const int min_lvl = level_.load(std::memory_order_relaxed);
    return output_enabled_.load(std::memory_order_relaxed) && backend_.is_ready() &&
           li >= 0 && li < static_cast<int>(level::off) && li >= min_lvl;
  }

  // --- Backend access & forwarding configuration ---
  Backend& backend() noexcept { return backend_; }
  const Backend& backend() const noexcept { return backend_; }

  void set_user_data(void* user_data) noexcept { backend_.set_user_data(user_data); }
  [[nodiscard]] void* user_data() const noexcept { return backend_.user_data(); }

  void set_output_callback(OutputCallback cb) noexcept { backend_.set_output_callback(cb); }
  void set_output_callback(OutputCallback cb, void* user_data) noexcept {
    backend_.set_output_callback(cb, user_data);
  }

  void set_reserve_writer(ReserveWriter rw) noexcept { backend_.set_reserve_writer(rw); }
  void set_reserve_writer(ReserveWriter rw, void* user_data) noexcept {
    backend_.set_reserve_writer(rw, user_data);
  }

  void set_flush_callback(FlushCallback cb) noexcept { backend_.set_flush_callback(cb); }
  void flush() const noexcept { backend_.flush(); }

  // --- Zero-string-preprocessing logging methods ---
  template <typename... Args>
  void trace(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::trace, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void debug(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::debug, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void info(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::info, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void warn(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::warn, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void error(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::error, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void fatal(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
    dispatch_(level::fatal, lf.file, lf.line, lf.func, false, lf.fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  void raw(level lvl, detail::format_string<Args...> fmt_str, Args&&... args) {
    dispatch_(lvl, "", 0u, "", true, fmt_str, std::forward<Args>(args)...);
  }

  void raw_bytes(level lvl, const void* data, size_t len) noexcept {
    if (!is_enabled(lvl)) return;
    (void)backend_.emit_raw(data, len);
  }

  void raw_bytes(level lvl, std::string_view sv) noexcept {
    raw_bytes(lvl, sv.data(), sv.size());
  }

  // Bridge entry point for preformatted C/external strings (shares atomic header/level state).
  void log_preformatted(level lvl, const char* file, uint32_t line, const char* func, std::string_view msg) {
    dispatch_(lvl, file, line, func, false, "{}", msg);
  }

  // --- C++17 debug helpers (replaces ulog_private.h macros) ---
  uintptr_t hex_dump_raw(const void* data, size_t length, size_t width = 16,
                         uintptr_t base_address = 0, bool tail_addr_out = true) {
    if (!data || width == 0 || !output_enabled_.load(std::memory_order_relaxed) || !backend_.is_ready()) {
      return 0;
    }

    const uint8_t* data_raw = static_cast<const uint8_t*>(data);
    const uint8_t* data_cur = data_raw;

    auto render_line = [&](char* dst, size_t cap, const uint8_t* cur, size_t rem) -> size_t {
      detail::BoundedBuffer buf{dst, cap, 0};
      const uintptr_t offset = static_cast<uintptr_t>(cur - data_raw);
      buf.append_hex(base_address + offset, 8);
      buf.append("  ");
      const size_t half = width >= 2 ? (width / 2u - 1u) : width;
      for (size_t i = 0; i < width; ++i) {
        if (i < rem) {
          buf.append_hex(cur[i], 2);
          buf.push_back(' ');
        } else {
          buf.append("   ");
        }
        if (width >= 2 && i == half) {
          buf.push_back(' ');
        }
      }
      buf.append(" |");
      const size_t ascii_len = rem < width ? rem : width;
      for (size_t i = 0; i < ascii_len; ++i) {
        const unsigned char c = cur[i];
        buf.push_back(std::isprint(c) ? static_cast<char>(c) : '.');
      }
      buf.append("|\n");
      return buf.total;
    };

    bool out_break = false;
    while (length > 0) {
      char stack_buf[ULOG_STACK_BUF_SIZE];
      const size_t needed = render_line(stack_buf, sizeof(stack_buf), data_cur, length);
      int emit_res        = 0;
      if (needed <= sizeof(stack_buf)) {
        emit_res = backend_.emit_raw(stack_buf, needed);
      } else {
        std::string overflow(needed, '\0');
        const size_t n2 = render_line(&overflow[0], overflow.size(), data_cur, length);
        const size_t len = n2 < overflow.size() ? n2 : overflow.size();
        emit_res         = backend_.emit_raw(overflow.data(), len);
      }
      if (emit_res <= 0) {
        out_break = true;
        break;
      }
      const size_t step = length < width ? length : width;
      data_cur += step;
      length -= step;
    }

    const uintptr_t end_addr = base_address + static_cast<uintptr_t>(data_cur - data_raw);
    if (out_break) {
      static constexpr char kBreakMsg[] = "hex dump is break!\n";
      (void)backend_.emit_raw(kBreakMsg, sizeof(kBreakMsg) - 1u);
    } else if (tail_addr_out) {
      char tail_buf[32];
      detail::BoundedBuffer tb{tail_buf, sizeof(tail_buf), 0};
      tb.append_hex(end_addr, 8);
      tb.push_back('\n');
      (void)backend_.emit_raw(tail_buf, tb.written());
    }
    return end_addr;
  }

  uintptr_t hex_dump(const void* data, size_t length, size_t width = 16,
                     std::string_view label = "data",
                     SourceLocation loc = SourceLocation::current()) {
    if (!data || width == 0 || !is_enabled(level::debug)) {
      return 0;
    }
    const std::string_view safe_label = label.empty() ? std::string_view("data") : label;
    if (check_format(kFormatColor)) {
      dispatch_(level::debug, loc.file, loc.line, loc.func, false,
                "\x1b[32mhex_dump\x1b[31m(\x1b[32mdata\x1b[31m:\x1b[34m{}\x1b[31m, "
                "\x1b[32mlength\x1b[31m:\x1b[34m{}\x1b[31m, "
                "\x1b[32mwidth\x1b[31m:\x1b[34m{}\x1b[31m) =>",
                safe_label, length, width);
    } else {
      dispatch_(level::debug, loc.file, loc.line, loc.func, false,
                "hex_dump(data:{}, length:{}, width:{}) =>",
                safe_label, length, width);
    }
    return hex_dump_raw(data, length, width, reinterpret_cast<uintptr_t>(data), true);
  }

  template <typename Fn>
  uint64_t time_code(std::string_view label, Fn&& fn, SourceLocation loc = SourceLocation::current()) {
    const uint64_t start = platform::monotonic_time_us();
    std::forward<Fn>(fn)();
    const uint64_t end  = platform::monotonic_time_us();
    const uint64_t diff = end >= start ? (end - start) : 0u;
    if (is_enabled(level::debug)) {
      const bool truncated            = label.size() > 64u;
      const std::string_view trimmed  = truncated ? label.substr(0u, 64u) : label;
      const char* ellipsis            = truncated ? "..." : "";
      if (check_format(kFormatColor)) {
        dispatch_(level::debug, loc.file, loc.line, loc.func, false,
                  "\x1b[32mtime \x1b[31m{{ \x1b[34m{}{}\x1b[31m }} => \x1b[32m{}\x1b[31mus",
                  trimmed, ellipsis, diff);
      } else {
        dispatch_(level::debug, loc.file, loc.line, loc.func, false,
                  "time {{ {}{} }} => {}us",
                  trimmed, ellipsis, diff);
      }
    }
    return diff;
  }

  template <typename Fn, typename = std::enable_if_t<!std::is_convertible_v<Fn, std::string_view>>>
  uint64_t time_code(Fn&& fn, SourceLocation loc = SourceLocation::current()) {
    return time_code(std::string_view("block"), std::forward<Fn>(fn), loc);
  }

  template <typename T>
  void token(std::string_view name, const T& value, SourceLocation loc = SourceLocation::current()) {
    tokens_at(loc, nv(name, value));
  }

  template <typename... Ts>
  void tokens_at(SourceLocation loc, const NamedToken<Ts>&... items) {
    if (!is_enabled(level::debug)) return;
    const bool col = check_format(kFormatColor);
    char stack_buf[ULOG_STACK_BUF_SIZE];
    const size_t needed = detail::format_tokens_to_buffer(stack_buf, sizeof(stack_buf), col, items...);
    if (needed <= sizeof(stack_buf)) {
      dispatch_(level::debug, loc.file, loc.line, loc.func, false, "{}",
                std::string_view(stack_buf, needed));
      return;
    }
    std::string overflow(needed, '\0');
    const size_t n2 = detail::format_tokens_to_buffer(&overflow[0], overflow.size(), col, items...);
    dispatch_(level::debug, loc.file, loc.line, loc.func, false, "{}",
              std::string_view(overflow.data(), n2 < overflow.size() ? n2 : overflow.size()));
  }

 private:
  template <typename... Args>
  void dispatch_(level lvl, const char* file, uint32_t line, const char* func,
                 bool is_raw, detail::format_string<Args...> fmt_str, Args&&... args) {
    if (!is_enabled(lvl)) return;

    const uint32_t fmt_flags = format_.load(std::memory_order_relaxed);
    RecordMeta meta{};
    meta.lvl          = lvl;
    meta.raw          = is_raw;
    meta.newline      = !is_raw;
    meta.format_flags = fmt_flags;

    if (!is_raw) {
      if ((fmt_flags & static_cast<uint32_t>(kFormatNumber)) != 0u) {
        meta.seq = log_num_.fetch_add(1, std::memory_order_relaxed);
      }
      if ((fmt_flags & static_cast<uint32_t>(kFormatTime)) != 0u) {
        meta.timestamp_us = platform::real_time_us();
      }
      if ((fmt_flags & static_cast<uint32_t>(kFormatPid)) != 0u) {
        meta.pid = platform::get_pid();
        meta.tid = platform::get_tid();
      }
    }

    const CallSite site{file ? file : "", line, func ? func : "", detail::format_string_view(fmt_str)};
    backend_.log(site, meta, fmt_str, std::forward<Args>(args)...);
    if (!is_raw && lvl == level::fatal) {
      backend_.flush();
    }
  }

  Backend backend_{};
  std::atomic<int> level_{static_cast<int>(level::trace)};
  std::atomic<uint32_t> format_{static_cast<uint32_t>(kDefaultFormat)};
  std::atomic<bool> output_enabled_{true};
  std::atomic<uint32_t> log_num_{1};
};

using Logger = BasicLogger<TextBackend>;

// ---------------------------------------------------------------------------
// Global default logger
// ---------------------------------------------------------------------------
inline Logger& get_default_logger() {
  static Logger instance;
  return instance;
}

// ---------------------------------------------------------------------------
// Free functions – forward to the default logger
// ---------------------------------------------------------------------------
template <typename... Args>
inline void trace(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().trace(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void debug(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().debug(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void info(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().info(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void warn(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().warn(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void error(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().error(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void fatal(detail::non_deducible<detail::loc_fmt_str<Args...>> lf, Args&&... args) {
  get_default_logger().fatal(lf, std::forward<Args>(args)...);
}

template <typename... Args>
inline void raw(level lvl, detail::format_string<Args...> fmt_str, Args&&... args) {
  get_default_logger().raw(lvl, fmt_str, std::forward<Args>(args)...);
}

inline void raw_bytes(level lvl, const void* data, size_t len) noexcept {
  get_default_logger().raw_bytes(lvl, data, len);
}

inline void raw_bytes(level lvl, std::string_view sv) noexcept {
  get_default_logger().raw_bytes(lvl, sv);
}

inline uintptr_t hex_dump_raw(const void* data, size_t length, size_t width = 16,
                              uintptr_t base_address = 0, bool tail_addr_out = true) {
  return get_default_logger().hex_dump_raw(data, length, width, base_address, tail_addr_out);
}

inline uintptr_t hex_dump(const void* data, size_t length, size_t width = 16,
                          std::string_view label = "data",
                          SourceLocation loc = SourceLocation::current()) {
  return get_default_logger().hex_dump(data, length, width, label, loc);
}

template <typename Fn>
inline uint64_t time_code(std::string_view label, Fn&& fn, SourceLocation loc = SourceLocation::current()) {
  return get_default_logger().time_code(label, std::forward<Fn>(fn), loc);
}

template <typename Fn, typename = std::enable_if_t<!std::is_convertible_v<Fn, std::string_view>>>
inline uint64_t time_code(Fn&& fn, SourceLocation loc = SourceLocation::current()) {
  return get_default_logger().time_code(std::forward<Fn>(fn), loc);
}

template <typename T>
inline void token(std::string_view name, const T& value, SourceLocation loc = SourceLocation::current()) {
  get_default_logger().token(name, value, loc);
}

template <typename... Ts>
struct tokens {
  tokens(const NamedToken<Ts>&... items, SourceLocation loc = SourceLocation::current()) {
    get_default_logger().tokens_at(loc, items...);
  }

  template <typename Backend>
  tokens(BasicLogger<Backend>& logger, const NamedToken<Ts>&... items,
         SourceLocation loc = SourceLocation::current()) {
    logger.tokens_at(loc, items...);
  }
};

template <typename T0, typename... Ts>
tokens(const NamedToken<T0>&, const NamedToken<Ts>&...) -> tokens<T0, Ts...>;

template <typename Backend, typename T0, typename... Ts>
tokens(BasicLogger<Backend>&, const NamedToken<T0>&, const NamedToken<Ts>&...) -> tokens<T0, Ts...>;

}  // namespace ulog

#undef ULOG_FMT_USE_STD_
#undef ULOG_FMT_STRLIT_CTOR

#endif  // __cplusplus
