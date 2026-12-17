#include "ulog/ulog.h"

#include <gtest/gtest.h>
#include <cstring>
#include <string>

// Captures all output written to a Logger instance
class OutputCapture {
 public:
  explicit OutputCapture(ulog::Logger& logger) {
    logger.set_output_callback(Callback, this);
  }
  const std::string& str() const { return buf_; }
  void clear() { buf_.clear(); }

 private:
  std::string buf_;
  static int Callback(void* self, const char* s) {
    static_cast<OutputCapture*>(self)->buf_ += s;
    return static_cast<int>(strlen(s));
  }
};

// ---------------------------------------------------------------------------
// All log levels produce output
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

// ---------------------------------------------------------------------------
// Level filtering works
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// Source location is automatically captured (filename appears in output)
// ---------------------------------------------------------------------------
TEST(UlogFmt, SourceLocation) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.info("location test");

  // The captured output should contain this file's name
  ASSERT_NE(cap.str().find("ulog_fmt_test"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Various format specifiers
// ---------------------------------------------------------------------------
TEST(UlogFmt, FormatSpecifiers) {
  ulog::Logger logger;
  OutputCapture cap(logger);

  logger.info("int={} float={:.2f} str={} hex={:#x}", 42, 3.14, "hi", 255);

  ASSERT_NE(cap.str().find("int=42"), std::string::npos);
  ASSERT_NE(cap.str().find("float=3.14"), std::string::npos);
  ASSERT_NE(cap.str().find("str=hi"), std::string::npos);
  ASSERT_NE(cap.str().find("hex=0xff"), std::string::npos);
}

// ---------------------------------------------------------------------------
// raw() produces output without a header
// ---------------------------------------------------------------------------
TEST(UlogFmt, RawOutput) {
  ulog::Logger logger;
  OutputCapture cap(logger);
  // Disable all format flags so a normal log would emit nothing but the msg
  logger.disable_format(ulog::kFormatTime | ulog::kFormatPid |
                        ulog::kFormatLevel | ulog::kFormatFileLine |
                        ulog::kFormatFunction | ulog::kFormatColor);
  cap.clear();

  logger.raw(ulog::level::info, "raw {}", 7);

  ASSERT_NE(cap.str().find("raw 7"), std::string::npos);
  // raw() should not include a trailing newline from the header logic
  ASSERT_EQ(cap.str().find('\n'), std::string::npos);
}

// ---------------------------------------------------------------------------
// raw(level::off, ...) and disabled output/level::off suppress logging
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// ulog.h is the single entry point: in C++ it includes ulog_fmt.h, giving
// ulog::Logger and free functions without any extra includes.
// ---------------------------------------------------------------------------
TEST(UlogFmt, AutoIncludeViaUlogH) {
  // The ulog:: namespace is available from just #include "ulog/ulog.h" —
  // this test would fail to compile if the dispatcher were not working.
  ulog::get_default_logger().set_output_callback(
      [](void*, const char*) -> int { return 0; });
  ulog::info("auto-include check {}", 42);
}

// ---------------------------------------------------------------------------
// Free functions forward to the default logger and emit each level
// ---------------------------------------------------------------------------
TEST(UlogFmt, FreeFunctions) {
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

  // Detach capture before cap goes out of scope.
  def.set_output_callback([](void*, const char*) -> int { return 0; });

  ASSERT_NE(cap.str().find("trace free 1"), std::string::npos);
  ASSERT_NE(cap.str().find("debug free 2"), std::string::npos);
  ASSERT_NE(cap.str().find("info free 3"), std::string::npos);
  ASSERT_NE(cap.str().find("warn free 4"), std::string::npos);
  ASSERT_NE(cap.str().find("error free 5"), std::string::npos);
  ASSERT_NE(cap.str().find("fatal free 6"), std::string::npos);
  ASSERT_NE(cap.str().find("raw free 7"), std::string::npos);
}
