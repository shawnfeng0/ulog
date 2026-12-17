#include "ulog/ulog.h"
#include "ulog/ulog_c.h"

#include <gtest/gtest.h>
#include <zeroring/mpsc_ring.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

class DefaultLoggerGuard {
 public:
  DefaultLoggerGuard() {
    auto& def = ulog::get_default_logger();
    prev_level_   = def.get_level();
    prev_enabled_ = def.is_output_enabled();
    prev_format_  = def.format();
  }

  ~DefaultLoggerGuard() {
    auto& def = ulog::get_default_logger();
    def.set_reserve_writer({}, nullptr);
    def.set_output_callback(ulog::TextBackend::default_output, nullptr);
    def.set_flush_callback(nullptr);
    def.set_level(prev_level_);
    def.enable_output(prev_enabled_);
    def.set_format(static_cast<int>(prev_format_));
  }

 private:
  ulog::level prev_level_;
  bool prev_enabled_;
  uint32_t prev_format_;
};

// Captures all byte slices written to a Logger instance.
class OutputCapture {
 public:
  explicit OutputCapture(ulog::Logger& logger) {
    logger.set_output_callback(Callback, this);
  }
  const std::string& str() const { return buf_; }
  void clear() { buf_.clear(); }

 private:
  std::string buf_;
  static int Callback(void* self, const void* data, size_t len) {
    auto* cap = static_cast<OutputCapture*>(self);
    cap->buf_.append(static_cast<const char*>(data), len);
    return static_cast<int>(len);
  }
};

struct CountingArg {
  int val = 0;
  inline static int format_calls = 0;
};

}  // namespace

#if defined(ULOG_FMT_USE_STD)
#  if ULOG_FMT_USE_STD
#    define ULOG_TEST_USE_STD_FORMAT 1
#  else
#    define ULOG_TEST_USE_STD_FORMAT 0
#  endif
#elif defined(__cpp_lib_format) && __cpp_lib_format >= 202106L
#  define ULOG_TEST_USE_STD_FORMAT 1
#else
#  define ULOG_TEST_USE_STD_FORMAT 0
#endif

#if ULOG_TEST_USE_STD_FORMAT
template <>
struct std::formatter<CountingArg> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const CountingArg& a, FormatContext& ctx) const {
    ++CountingArg::format_calls;
    return std::format_to(ctx.out(), "{}", a.val);
  }
};
#else
template <>
struct fmt::formatter<CountingArg> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const CountingArg& a, FormatContext& ctx) const {
    ++CountingArg::format_calls;
    return fmt::format_to(ctx.out(), "{}", a.val);
  }
};
#endif

namespace {

class MockZeroStringBackend {
 public:
  void set_user_data(void* ud) noexcept { user_data_ = ud; }
  void* user_data() const noexcept { return user_data_; }
  void set_output_callback(ulog::OutputCallback) noexcept {}
  void set_output_callback(ulog::OutputCallback, void* ud) noexcept { user_data_ = ud; }
  void set_reserve_writer(ulog::ReserveWriter) noexcept {}
  void set_reserve_writer(ulog::ReserveWriter, void* ud) noexcept { user_data_ = ud; }
  void set_flush_callback(ulog::FlushCallback) noexcept {}
  bool is_ready() const noexcept { return true; }
  void flush() const noexcept { ++flush_calls; }
  int emit_raw(const void*, size_t len) noexcept { return static_cast<int>(len); }

  template <typename... Args>
  void log(const ulog::CallSite& site, const ulog::RecordMeta& meta,
           ulog::detail::format_string<Args...>, Args&&...) {
    ++log_calls;
    last_file = site.file ? site.file : "";
    last_line = site.line;
    last_func = site.func ? site.func : "";
    last_fmt  = std::string(site.fmt);
    last_meta = meta;
  }

  int log_calls         = 0;
  mutable int flush_calls = 0;
  std::string last_file;
  uint32_t last_line = 0;
  std::string last_func;
  std::string last_fmt;
  ulog::RecordMeta last_meta{};

 private:
  void* user_data_ = nullptr;
};

// ---------------------------------------------------------------------------
// Existing core tests upgraded to binary-safe (data, len) callbacks
// ---------------------------------------------------------------------------
TEST(UlogFmt, AllLevels) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.trace("trace {}", 1);
  logger.debug("debug {}", 2);
  logger.info("info {}", 3);
  logger.warn("warn {}", 4);
  logger.error("error {}", 5);
  logger.fatal("fatal {}", 6);

  ASSERT_NE(cap.str().find("trace 1"), std::string::npos);
  ASSERT_NE(cap.str().find("debug 2"), std::string::npos);
  ASSERT_NE(cap.str().find("info 3"), std::string::npos);
  ASSERT_NE(cap.str().find("warn 4"), std::string::npos);
  ASSERT_NE(cap.str().find("error 5"), std::string::npos);
  ASSERT_NE(cap.str().find("fatal 6"), std::string::npos);
}

TEST(UlogFmt, LevelFilter) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.set_level(ulog::level::warn);
  logger.trace("filtered trace");
  logger.debug("filtered debug");
  logger.info("filtered info");
  logger.warn("visible warn");
  logger.error("visible error");

  ASSERT_EQ(cap.str().find("filtered"), std::string::npos);
  ASSERT_NE(cap.str().find("visible warn"), std::string::npos);
  ASSERT_NE(cap.str().find("visible error"), std::string::npos);
}

TEST(UlogFmt, SourceLocation) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.info("location test");
  ASSERT_NE(cap.str().find("ulog_fmt_test"), std::string::npos);
}

TEST(UlogFmt, FormatSpecifiers) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.info("int={} float={:.2f} str={} hex={:#x}", 42, 3.14, "hi", 255);

  ASSERT_NE(cap.str().find("int=42"), std::string::npos);
  ASSERT_NE(cap.str().find("float=3.14"), std::string::npos);
  ASSERT_NE(cap.str().find("str=hi"), std::string::npos);
  ASSERT_NE(cap.str().find("hex=0xff"), std::string::npos);
}

TEST(UlogFmt, RawOutput) {
  ulog::Logger logger;
  OutputCapture cap(logger);
  logger.disable_format(ulog::kFormatTime | ulog::kFormatPid |
                        ulog::kFormatLevel | ulog::kFormatFileLine |
                        ulog::kFormatFunction | ulog::kFormatColor);
  cap.clear();

  logger.raw(ulog::level::info, "raw {}", 7);

  ASSERT_NE(cap.str().find("raw 7"), std::string::npos);
  ASSERT_EQ(cap.str().find('\n'), std::string::npos);
}

TEST(UlogFmt, RawOffAndDisabledLevelProduceNoOutput) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.set_level(ulog::level::trace);
  logger.raw(ulog::level::off, "off raw {}", 1);
  ASSERT_TRUE(cap.str().empty());

  logger.set_level(ulog::level::off);
  logger.fatal("suppressed by off {}", 2);
  logger.raw(ulog::level::fatal, "suppressed raw {}", 3);
  ASSERT_TRUE(cap.str().empty());

  logger.set_level(ulog::level::trace);
  logger.enable_output(false);
  logger.fatal("suppressed by disable {}", 4);
  ASSERT_TRUE(cap.str().empty());
}

TEST(UlogFmt, AutoIncludeViaUlogH) {
  DefaultLoggerGuard guard;
  ulog::get_default_logger().set_output_callback(
      [](void*, const void*, size_t len) -> int { return static_cast<int>(len); });
  ulog::info("auto-include check {}", 42);
}

TEST(UlogFmt, FreeFunctions) {
  DefaultLoggerGuard guard;
  auto& def = ulog::get_default_logger();
  def.set_level(ulog::level::trace);
  def.enable_output(true);
  OutputCapture cap(def);

  ulog::trace("trace free {}", 1);
  ulog::debug("debug free {}", 2);
  ulog::info("info free {}", 3);
  ulog::warn("warn free {}", 4);
  ulog::error("error free {}", 5);
  ulog::fatal("fatal free {}", 6);
  ulog::raw(ulog::level::info, "raw free {}", 7);

  def.set_output_callback(ulog::TextBackend::default_output, nullptr);

  ASSERT_NE(cap.str().find("trace free 1"), std::string::npos);
  ASSERT_NE(cap.str().find("debug free 2"), std::string::npos);
  ASSERT_NE(cap.str().find("info free 3"), std::string::npos);
  ASSERT_NE(cap.str().find("warn free 4"), std::string::npos);
  ASSERT_NE(cap.str().find("error free 5"), std::string::npos);
  ASSERT_NE(cap.str().find("fatal free 6"), std::string::npos);
  ASSERT_NE(cap.str().find("raw free 7"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Phase 2 new tests: REQ-1 + REQ-6A
// ---------------------------------------------------------------------------
TEST(UlogFmt, BinarySafeCallbackAndEmbeddedNull) {
  ulog::Logger logger;
  OutputCapture cap(logger);
  logger.set_format(ulog::kFormatLevel);

  const char raw_payload[] = {'a', '\0', 'b', '\0', 'c'};
  logger.raw_bytes(ulog::level::info, raw_payload, sizeof(raw_payload));
  ASSERT_EQ(cap.str(), std::string("a\0b\0c", 5));

  cap.clear();
  logger.info("prefix {} suffix", std::string_view("x\0y", 3));
  ASSERT_EQ(cap.str(), std::string("I prefix x\0y suffix\n", 20));
}

TEST(UlogFmt, OversizedMessageNoTruncation) {
  ulog::Logger logger;
  OutputCapture cap(logger);
  logger.set_format(ulog::kFormatLevel);

  const std::string big(2500, 'Z');
  logger.info("{}", big);

  ASSERT_EQ(cap.str(), "I " + big + "\n");
}

TEST(UlogFmt, ReserveWriterZeroCopyAndOversizedRetry) {
  using Ring        = zeroring::MpscRing<std::byte>;
  using Reservation = Ring::Reservation;

  struct State {
    std::shared_ptr<Ring> ring = Ring::Create();
    int reserve_calls          = 0;
    int commit_calls           = 0;
    int abort_calls            = 0;
  } st;

  ulog::ReserveWriter rw{};
  rw.initial_reserve_hint = 64u;
  rw.reserve = [](void* ud, size_t req, ulog::ReserveSlot* slot) -> bool {
    auto* s = static_cast<State*>(ud);
    ++s->reserve_calls;
    auto res = Ring::Producer(*s->ring).try_reserve(req);
    if (!res) return false;
    auto* placed = ::new (static_cast<void*>(slot->storage)) Reservation(std::move(res));
    const auto raw = placed->raw_bytes();
    slot->data     = raw.data;
    slot->capacity = raw.size;
    return true;
  };
  rw.commit = [](void* ud, ulog::ReserveSlot* slot, size_t written) {
    auto* s = static_cast<State*>(ud);
    ++s->commit_calls;
    auto* placed = std::launder(reinterpret_cast<Reservation*>(slot->storage));
    placed->commit(written);
    placed->~Reservation();
    slot->data     = nullptr;
    slot->capacity = 0;
  };
  rw.abort = [](void* ud, ulog::ReserveSlot* slot) {
    auto* s = static_cast<State*>(ud);
    ++s->abort_calls;
    auto* placed = std::launder(reinterpret_cast<Reservation*>(slot->storage));
    placed->cancel();
    placed->~Reservation();
    slot->data     = nullptr;
    slot->capacity = 0;
  };

  ulog::Logger logger;
  logger.set_format(ulog::kFormatLevel);
  logger.set_reserve_writer(rw, &st);

  // Small record fits in initial 64-byte hint -> single reserve + commit.
  logger.info("small");
  ASSERT_EQ(st.reserve_calls, 1);
  ASSERT_EQ(st.commit_calls, 1);
  ASSERT_EQ(st.abort_calls, 0);

  // Oversized record triggers abort + exact re-reserve + commit with zero heap allocation on small path.
  const std::string big(600, 'X');
  logger.info("{}", big);
  ASSERT_EQ(st.reserve_calls, 3);
  ASSERT_EQ(st.commit_calls, 2);
  ASSERT_EQ(st.abort_calls, 1);

  Ring::Consumer cons(*st.ring);
  std::vector<std::string> frames;
  while (auto batch = cons.try_read()) {
    while (const auto chunk = batch.next()) {
      frames.emplace_back(reinterpret_cast<const char*>(chunk.data), chunk.size);
    }
    batch.release();
  }
  ASSERT_EQ(frames.size(), 2u);
  ASSERT_EQ(frames[0], "I small\n");
  ASSERT_EQ(frames[1], "I " + big + "\n");
}

TEST(UlogFmt, ZeroStringPreprocessingBackend) {
  CountingArg::format_calls = 0;

  ulog::BasicLogger<MockZeroStringBackend> mock;
  mock.enable_format(ulog::kFormatNumber);

  const CountingArg arg{99};
  mock.info("val={}", arg);

  ASSERT_EQ(CountingArg::format_calls, 0);
  ASSERT_EQ(mock.backend().log_calls, 1);
  ASSERT_EQ(mock.backend().last_fmt, "val={}");
  ASSERT_EQ(mock.backend().last_meta.lvl, ulog::level::info);
  ASSERT_FALSE(mock.backend().last_meta.raw);
  ASSERT_TRUE(mock.backend().last_meta.newline);
  ASSERT_EQ(mock.backend().last_meta.seq, 1u);
  ASSERT_GT(mock.backend().last_meta.timestamp_us, 0u);
  ASSERT_GT(mock.backend().last_meta.pid, 0);
  ASSERT_NE(mock.backend().last_meta.tid, 0);
  ASSERT_NE(mock.backend().last_file.find("ulog_fmt_test"), std::string::npos);

  // Disabled level must neither format nor bump sequence number.
  mock.set_level(ulog::level::error);
  mock.info("dropped {}", arg);
  ASSERT_EQ(CountingArg::format_calls, 0);
  ASSERT_EQ(mock.backend().log_calls, 1);

  mock.error("kept {}", arg);
  ASSERT_EQ(CountingArg::format_calls, 0);
  ASSERT_EQ(mock.backend().log_calls, 2);
  ASSERT_EQ(mock.backend().last_meta.seq, 2u);

  // Real TextBackend invokes formatter when rendering.
  ulog::Logger real_logger;
  OutputCapture cap(real_logger);
  real_logger.set_format(ulog::kFormatLevel);
  real_logger.info("val={}", arg);
  ASSERT_EQ(CountingArg::format_calls, 1);
  ASSERT_EQ(cap.str(), "I val=99\n");
}

TEST(UlogFmt, AtomicHotSwitchConcurrent) {
  struct ThreadSafeCapture {
    std::mutex mu;
    std::vector<std::string> lines;
  } cap;

  ulog::Logger logger;
  logger.set_output_callback(
      [](void* ud, const void* data, size_t len) -> int {
        auto* c = static_cast<ThreadSafeCapture*>(ud);
        std::lock_guard<std::mutex> lock(c->mu);
        c->lines.emplace_back(static_cast<const char*>(data), len);
        return static_cast<int>(len);
      },
      &cap);
  logger.set_format(ulog::kFormatColor | ulog::kFormatNumber | ulog::kFormatLevel | ulog::kFormatTime);

  std::atomic<bool> stop{false};
  std::thread mutator([&] {
    for (int i = 0; i < 400 && !stop.load(std::memory_order_relaxed); ++i) {
      logger.set_level((i % 2 == 0) ? ulog::level::trace : ulog::level::warn);
      logger.enable_output((i % 7) != 0);
      if (i % 3 == 0) {
        logger.enable_format(ulog::kFormatColor | ulog::kFormatNumber);
      } else {
        logger.disable_format(ulog::kFormatColor | ulog::kFormatNumber);
      }
    }
  });

  std::vector<std::thread> writers;
  for (int t = 0; t < 3; ++t) {
    writers.emplace_back([&, t] {
      for (int i = 0; i < 300; ++i) {
        logger.info("writer={} idx={}", t, i);
        logger.warn("warn={} idx={}", t, i);
      }
    });
  }

  for (auto& w : writers) w.join();
  stop.store(true, std::memory_order_relaxed);
  mutator.join();

  logger.enable_output(true);
  logger.set_level(ulog::level::trace);
  logger.info("final");

  std::lock_guard<std::mutex> lock(cap.mu);
  ASSERT_FALSE(cap.lines.empty());
  for (const auto& line : cap.lines) {
    ASSERT_FALSE(line.empty());
    ASSERT_EQ(line.back(), '\n');
    const bool has_reset  = line.find("\x1b[0m") != std::string::npos;
    const bool starts_esc = line.rfind("\x1b[", 0) == 0;
    // Per-record atomic format snapshot guarantees header color matches trailing reset.
    ASSERT_EQ(has_reset, starts_esc);
  }
}

TEST(UlogFmt, Cpp17DebugHelpers) {
  DefaultLoggerGuard guard;
  ulog::Logger logger;
  OutputCapture cap(logger);
  logger.disable_format(ulog::kFormatColor | ulog::kFormatTime | ulog::kFormatPid |
                        ulog::kFormatFileLine | ulog::kFormatFunction);

  // hex_dump + hex_dump_raw
  const uint8_t payload[3] = {'A', 'B', 0x00};
  const uintptr_t end_addr = logger.hex_dump(payload, sizeof(payload), 2, "payload");
  ASSERT_EQ(end_addr, reinterpret_cast<uintptr_t>(payload) + sizeof(payload));
  ASSERT_NE(cap.str().find("D hex_dump(data:payload, length:3, width:2) =>\n"), std::string::npos);
  ASSERT_NE(cap.str().find("41  42  |AB|"), std::string::npos);

  cap.clear();
  ASSERT_EQ(logger.hex_dump_raw(payload, 2, 1, 0, true), 2u);
  ASSERT_EQ(cap.str(), "00000000  41  |A|\n00000001  42  |B|\n00000002\n");

  // Early break when callback returns <= 0
  cap.clear();
  std::string break_out;
  logger.set_output_callback(
      [](void* ud, const void* d, size_t l) -> int {
        auto* s = static_cast<std::string*>(ud);
        s->append(static_cast<const char*>(d), l);
        return s->find("hex dump is break!") == std::string::npos ? 0 : static_cast<int>(l);
      },
      &break_out);
  ASSERT_EQ(logger.hex_dump_raw(payload, 3, 1, 0, true), 0u);
  ASSERT_NE(break_out.find("hex dump is break!\n"), std::string::npos);

  // Restore OutputCapture
  OutputCapture cap2(logger);

  // time_code executes body even when level::off
  int side_effect = 0;
  logger.set_level(ulog::level::off);
  (void)logger.time_code("off_work", [&] { side_effect += 10; });
  ASSERT_EQ(side_effect, 10);
  ASSERT_TRUE(cap2.str().empty());

  logger.set_level(ulog::level::trace);
  (void)logger.time_code("custom_work", [&] { side_effect += 5; });
  ASSERT_EQ(side_effect, 15);
  ASSERT_NE(cap2.str().find("time { custom_work } => "), std::string::npos);
  cap2.clear();
  (void)logger.time_code([&] { side_effect += 1; });
  ASSERT_EQ(side_effect, 16);
  ASSERT_NE(cap2.str().find("time { block } => "), std::string::npos);

  // token across scalar/string/pointer/nullptr types
  cap2.clear();
  int v_int           = -42;
  unsigned int v_uint = 77u;
  double v_dbl        = 3.5;
  bool v_bool         = true;
  const char* cstr    = "hi";
  const char* null_cs = nullptr;
  std::string sstr    = "cpp";
  std::string_view sv = "view";
  logger.token("v_int", v_int);
  logger.token("v_uint", v_uint);
  logger.token("v_dbl", v_dbl);
  logger.token("v_bool", v_bool);
  logger.token("cstr", cstr);
  logger.token("null_cs", null_cs);
  logger.token("sstr", sstr);
  logger.token("sv", sv);
  logger.token("ptr", &v_int);
  logger.token("null", nullptr);

  ASSERT_NE(cap2.str().find("v_int => -42"), std::string::npos);
  ASSERT_NE(cap2.str().find("v_uint => 77"), std::string::npos);
  ASSERT_NE(cap2.str().find("v_dbl => 3.5"), std::string::npos);
  ASSERT_NE(cap2.str().find("v_bool => true"), std::string::npos);
  ASSERT_NE(cap2.str().find("cstr => \"hi\""), std::string::npos);
  ASSERT_NE(cap2.str().find("null_cs => NULL"), std::string::npos);
  ASSERT_NE(cap2.str().find("sstr => \"cpp\""), std::string::npos);
  ASSERT_NE(cap2.str().find("sv => \"view\""), std::string::npos);
  ASSERT_NE(cap2.str().find("ptr => 0x"), std::string::npos);
  ASSERT_NE(cap2.str().find("null => nullptr"), std::string::npos);

  // Variadic CTAD ulog::tokens on local logger and default logger
  cap2.clear();
  ulog::tokens(logger, ulog::nv("a", v_int), ulog::nv("b", sstr));
  ASSERT_NE(cap2.str().find("a => -42, b => \"cpp\""), std::string::npos);

  auto& def = ulog::get_default_logger();
  OutputCapture def_cap(def);
  def.disable_format(ulog::kFormatColor | ulog::kFormatTime | ulog::kFormatPid);
  def.enable_output(true);
  def.set_level(ulog::level::trace);
  ulog::tokens(ulog::nv("x", 1), ulog::nv("y", "ok"));
  ASSERT_NE(def_cap.str().find("x => 1, y => \"ok\""), std::string::npos);
  ASSERT_NE(def_cap.str().find("ulog_fmt_test"), std::string::npos);
}

TEST(UlogFmt, CBridgeSharesSingleDefaultLogger) {
  DefaultLoggerGuard guard;
  auto& def = ulog::get_default_logger();
  OutputCapture cap(def);
  def.enable_output(true);
  def.set_level(ulog::level::trace);
  def.disable_format(ulog::kFormatColor | ulog::kFormatTime | ulog::kFormatPid);

  // C logging forwards to the exact same default logger as C++.
  LOGGER_INFO("c_msg=%d", 12);
  LOGGER_RAW("c_raw=%s\n", "ok");
  const uint8_t bytes[2] = {'O', 'K'};
  LOGGER_HEX_DUMP(bytes, sizeof(bytes), 2);
  ASSERT_NE(cap.str().find("c_msg=12"), std::string::npos);
  ASSERT_NE(cap.str().find("c_raw=ok\n"), std::string::npos);
  ASSERT_NE(cap.str().find("hex_dump(data:bytes, length:2, width:2) =>\n"), std::string::npos);
  ASSERT_NE(cap.str().find("4f  4b  |OK|"), std::string::npos);

  // Level set via C API immediately affects C++ free functions.
  cap.clear();
  logger_set_output_level(ULOG_GLOBAL, ULOG_LEVEL_WARN);
  ulog::info("filtered_cpp");
  ulog::warn("kept_cpp");
  ASSERT_EQ(cap.str().find("filtered_cpp"), std::string::npos);
  ASSERT_NE(cap.str().find("kept_cpp"), std::string::npos);

  // Standalone C logger preserves user_data when set_output_callback is called later.
  struct ulog_s* local = logger_create();
  ASSERT_NE(local, nullptr);
  std::string local_buf;
  logger_set_user_data(local, &local_buf);
  logger_set_output_callback(local, [](void* ud, const void* data, size_t len) -> int {
    static_cast<std::string*>(ud)->append(static_cast<const char*>(data), len);
    return static_cast<int>(len);
  });
  logger_format_disable(local, ULOG_F_COLOR | ULOG_F_TIME | ULOG_F_PROCESS_ID);

  // >1024-byte C log message is not truncated.
  const std::string long_msg(1200, 'C');
  LOGGER_LOCAL_INFO(local, "%s", long_msg.c_str());
  ASSERT_NE(local_buf.find(long_msg), std::string::npos);
  logger_destroy(&local);
  ASSERT_EQ(local, nullptr);

  // logger_destroy safely ignores ULOG_GLOBAL and nulls caller pointer.
  struct ulog_s* global_ptr = ULOG_GLOBAL;
  logger_destroy(&global_ptr);
  ASSERT_EQ(global_ptr, nullptr);

  cap.clear();
  ulog::warn("still_alive");
  ASSERT_NE(cap.str().find("still_alive"), std::string::npos);
}

}  // namespace
