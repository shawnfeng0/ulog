#include <gtest/gtest.h>
#include <zstd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <zeroring/mpmc_ring.h>
#include <zeroring/mpsc_ring.h>
#include <zeroring/sharded_mpsc_ring.h>
#include <zeroring/spsc_ring.h>

#include "ulog/deferred_backend.h"
#include "ulog/error_handler.h"
#include "ulog/file/file.h"
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/file_writer_zstd.h"
#include "ulog/file/sink_rotating_file.h"
#include "ulog/platform.h"
#include "ulog/ulog.h"

namespace {

struct DeferredCountingArg {
  int val = 0;
  inline static std::atomic<int> format_calls{0};
  inline static std::atomic<int64_t> last_format_tid{0};
};

struct NonTrivialPayload {
  std::string text;
  uint64_t magic = 0;
  inline static std::atomic<int> live_count{0};

  NonTrivialPayload(std::string t, uint64_t m) : text(std::move(t)), magic(m) {
    live_count.fetch_add(1, std::memory_order_relaxed);
  }
  NonTrivialPayload(const NonTrivialPayload& o) : text(o.text), magic(o.magic) {
    live_count.fetch_add(1, std::memory_order_relaxed);
  }
  NonTrivialPayload(NonTrivialPayload&& o) noexcept : text(std::move(o.text)), magic(o.magic) {
    live_count.fetch_add(1, std::memory_order_relaxed);
  }
  ~NonTrivialPayload() { live_count.fetch_sub(1, std::memory_order_relaxed); }
};

}  // namespace

#if defined(ULOG_FMT_USE_STD)
#  if ULOG_FMT_USE_STD
#    define ULOG_DEFERRED_TEST_STD_FMT 1
#  else
#    define ULOG_DEFERRED_TEST_STD_FMT 0
#  endif
#elif defined(__cpp_lib_format) && __cpp_lib_format >= 202106L
#  define ULOG_DEFERRED_TEST_STD_FMT 1
#else
#  define ULOG_DEFERRED_TEST_STD_FMT 0
#endif

#if ULOG_DEFERRED_TEST_STD_FMT
template <>
struct std::formatter<DeferredCountingArg> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const DeferredCountingArg& a, FormatContext& ctx) const {
    DeferredCountingArg::format_calls.fetch_add(1, std::memory_order_relaxed);
    DeferredCountingArg::last_format_tid.store(ulog::platform::get_tid(), std::memory_order_relaxed);
    return std::format_to(ctx.out(), "{}", a.val);
  }
};

template <>
struct std::formatter<NonTrivialPayload> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const NonTrivialPayload& p, FormatContext& ctx) const {
    return std::format_to(ctx.out(), "{}:{}", p.text, p.magic);
  }
};
#else
template <>
struct fmt::formatter<DeferredCountingArg> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const DeferredCountingArg& a, FormatContext& ctx) const {
    DeferredCountingArg::format_calls.fetch_add(1, std::memory_order_relaxed);
    DeferredCountingArg::last_format_tid.store(ulog::platform::get_tid(), std::memory_order_relaxed);
    return fmt::format_to(ctx.out(), "{}", a.val);
  }
};

template <>
struct fmt::formatter<NonTrivialPayload> {
  template <typename ParseContext>
  constexpr auto parse(ParseContext& ctx) {
    return ctx.begin();
  }
  template <typename FormatContext>
  auto format(const NonTrivialPayload& p, FormatContext& ctx) const {
    return fmt::format_to(ctx.out(), "{}:{}", p.text, p.magic);
  }
};
#endif

namespace {

std::string TempDir() {
  char tmpl[] = "/tmp/ulog_def_XXXXXX";
  const char* d = ::mkdtemp(tmpl);
  return d ? std::string(d) : "/tmp";
}

std::string ReadAll(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool DecodeZstd(const std::string& in, std::string* out) {
  out->clear();
  ZSTD_DCtx* d = ZSTD_createDCtx();
  if (!d) return false;
  ZSTD_inBuffer ib{in.data(), in.size(), 0};
  std::vector<char> buf(32 * 1024);
  size_t last_r = 0;
  bool err = false;
  while (ib.pos < ib.size || last_r > 0) {
    const size_t prev = ib.pos;
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    last_r = ZSTD_decompressStream(d, &ob, &ib);
    out->append(buf.data(), ob.pos);
    if (ZSTD_isError(last_r)) {
      err = true;
      break;
    }
    if (ib.pos == prev && ob.pos == 0) break;
  }
  const bool ok = !err && last_r == 0;
  ZSTD_freeDCtx(d);
  return ok;
}

struct CaptureSink final : public ulog::file::SinkBase {
  struct State {
    std::mutex mtx;
    std::string data;
    std::atomic<uint32_t> flushes{0};
  };
  explicit CaptureSink(std::shared_ptr<State> s) : state(std::move(s)) {}
  ulog::Status SinkIt(const void* data, size_t len) override {
    std::lock_guard<std::mutex> lk(state->mtx);
    state->data.append(static_cast<const char*>(data), len);
    return ulog::Status::OK();
  }
  ulog::Status Flush() override {
    state->flushes.fetch_add(1, std::memory_order_release);
    return ulog::Status::OK();
  }
  std::shared_ptr<State> state;
};

struct FullAfterOneDeferredSink final : public ulog::file::SinkBase {
  struct State {
    std::mutex mtx;
    size_t writes{0};
    bool saw_full{false};
    size_t flushes_after_full{0};
  };
  explicit FullAfterOneDeferredSink(std::shared_ptr<State> s) : state(std::move(s)) {}
  ulog::Status SinkIt(const void*, size_t) override {
    std::lock_guard<std::mutex> lk(state->mtx);
    if (state->writes == 0) {
      ++state->writes;
      return ulog::Status::OK();
    }
    state->saw_full = true;
    return ulog::Status::Full();
  }
  ulog::Status Flush() override {
    std::lock_guard<std::mutex> lk(state->mtx);
    if (state->saw_full) {
      ++state->flushes_after_full;
    }
    return ulog::Status::OK();
  }
  std::shared_ptr<State> state;
};

const uint8_t kParityHexBytes[4] = {0x41, 0x00, 0x42, 0x7f};

void EmitParityBoth(ulog::Logger& text_log, ulog::DeferredLogger<>& def_log) {
  const uint32_t fmt = ulog::kFormatColor | ulog::kFormatLevel | ulog::kFormatFileLine | ulog::kFormatFunction;
  text_log.set_format(fmt);
  def_log.set_format(fmt);
#define ULOG_PARITY_EMIT(lhs, rhs) do { lhs; rhs; } while (0)
  ULOG_PARITY_EMIT(text_log.trace("trace msg {}", 1), def_log.trace("trace msg {}", 1));
  ULOG_PARITY_EMIT(text_log.debug("debug {{braces}} {}", "abc"), def_log.debug("debug {{braces}} {}", "abc"));
  ULOG_PARITY_EMIT(text_log.info("info {:.2f}", 3.5), def_log.info("info {:.2f}", 3.5));
  ULOG_PARITY_EMIT(text_log.warn("warn bool={}", true), def_log.warn("warn bool={}", true));
  const void* null_ptr = nullptr;
  ULOG_PARITY_EMIT(text_log.error("err ptr={}", null_ptr), def_log.error("err ptr={}", null_ptr));
  ULOG_PARITY_EMIT(text_log.raw(ulog::level::info, "raw {}!", 99), def_log.raw(ulog::level::info, "raw {}!", 99));
  const std::string_view nl("\n", 1);
  ULOG_PARITY_EMIT(text_log.raw_bytes(ulog::level::info, nl), def_log.raw_bytes(ulog::level::info, nl));
  ULOG_PARITY_EMIT(text_log.token("single", 7), def_log.token("single", 7));
  ULOG_PARITY_EMIT(ulog::tokens(text_log, ulog::nv("a", 10), ulog::nv("b", "txt")), ulog::tokens(def_log, ulog::nv("a", 10), ulog::nv("b", "txt")));
  ULOG_PARITY_EMIT(text_log.hex_dump(kParityHexBytes, sizeof(kParityHexBytes), 4, "hdr"), def_log.hex_dump(kParityHexBytes, sizeof(kParityHexBytes), 4, "hdr"));
#undef ULOG_PARITY_EMIT
}

TEST(DeferredBackendTest, SerializationHappensOffProducerThread) {
  DeferredCountingArg::format_calls.store(0);
  DeferredCountingArg::last_format_tid.store(0);

  struct CbState {
    std::mutex mtx;
    std::string data;
    std::atomic<int> flushes{0};
  } cap;

  ulog::DeferredOptions opt;
  opt.ring_capacity = 64u * 1024u;
  opt.max_flush_period = std::chrono::milliseconds(50);
  opt.output_cb = [](void* ud, const void* d, size_t len) -> int {
    auto* s = static_cast<CbState*>(ud);
    std::lock_guard<std::mutex> lk(s->mtx);
    s->data.append(static_cast<const char*>(d), len);
    return static_cast<int>(len);
  };
  opt.user_data = &cap;
  opt.flush_cb = [](void* ud) {
    static_cast<CbState*>(ud)->flushes.fetch_add(1, std::memory_order_release);
  };

  auto res = ulog::CreateDeferredLogger(opt);
  ASSERT_TRUE(res.ok());
  auto logger = std::move(res).value();
  logger->set_format(ulog::kFormatLevel);

  const int64_t prod_tid = ulog::platform::get_tid();
  logger->info("deferred={}", DeferredCountingArg{42});
  // Producer must never invoke the formatter.
  ASSERT_EQ(DeferredCountingArg::format_calls.load(std::memory_order_acquire), 0);

  logger->flush();
  ASSERT_EQ(DeferredCountingArg::format_calls.load(std::memory_order_acquire), 1);
  ASSERT_NE(DeferredCountingArg::last_format_tid.load(std::memory_order_acquire), 0);
  ASSERT_NE(DeferredCountingArg::last_format_tid.load(std::memory_order_acquire), prod_tid);
  ASSERT_GE(cap.flushes.load(std::memory_order_acquire), 1);

  std::lock_guard<std::mutex> lk(cap.mtx);
  ASSERT_EQ(cap.data, "I deferred=42\n");
}

TEST(DeferredBackendTest, ByteForByteParityWithTextBackend) {
  ulog::Logger text_log;
  std::string text_out;
  text_log.set_output_callback(
      [](void* ud, const void* d, size_t l) -> int {
        static_cast<std::string*>(ud)->append(static_cast<const char*>(d), l);
        return static_cast<int>(l);
      },
      &text_out);

  auto cap_state = std::make_shared<CaptureSink::State>();
  ulog::DeferredOptions opt;
  opt.ring_capacity = 64u * 1024u;
  opt.max_flush_period = std::chrono::milliseconds(50);
  auto def_res = ulog::CreateDeferredLogger(opt, std::make_unique<CaptureSink>(cap_state));
  ASSERT_TRUE(def_res.ok());
  auto def_log = std::move(def_res).value();

  EmitParityBoth(text_log, *def_log);
  def_log->flush();

  {
    std::lock_guard<std::mutex> lk(cap_state->mtx);
    ASSERT_EQ(cap_state->data, text_out);
  }

  const uint64_t elapsed = def_log->time_code("work", []() {});
  (void)elapsed;
  def_log->flush();
  {
    std::lock_guard<std::mutex> lk(cap_state->mtx);
    ASSERT_NE(cap_state->data.find("work"), std::string::npos);
  }
}

TEST(DeferredBackendTest, DeepCopiesEphemeralStringsNullAndNonTrivialArgs) {
  ASSERT_EQ(NonTrivialPayload::live_count.load(), 0);
  auto cap_state = std::make_shared<CaptureSink::State>();

  {
    ulog::DeferredOptions opt;
    opt.ring_capacity = 64u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(50);
    auto def_res = ulog::CreateDeferredLogger(opt, std::make_unique<CaptureSink>(cap_state));
    ASSERT_TRUE(def_res.ok());
    auto logger = std::move(def_res).value();
    logger->set_format(ulog::kFormatLevel);

    const char* null_cstr = nullptr;
    {
      char stack_arr[20] = "arr-value";
      std::string heap_str = "heap-value";
      std::string_view sv(heap_str);
      std::string embedded("a\0b", 3);
      NonTrivialPayload nt("custom", 777);

      logger->info("arr={} str={} sv={} null={} nt={}", stack_arr, heap_str, sv, null_cstr, nt);
      logger->raw(ulog::level::info, "{}", embedded);

      // Mutate and drop all source buffers before the consumer drains.
      std::memset(stack_arr, 'X', sizeof(stack_arr) - 1);
      heap_str.assign("CORRUPTED!!");
      embedded.assign("ZZZ");
    }

    logger->flush();
    std::lock_guard<std::mutex> lk(cap_state->mtx);
    ASSERT_NE(cap_state->data.find("I arr=arr-value str=heap-value sv=heap-value null=(null) nt=custom:777\n"),
              std::string::npos);
    ASSERT_NE(cap_state->data.find(std::string("a\0b", 3)), std::string::npos);
  }

  // Every copied NonTrivialPayload instance in the ring must be destroyed on drain/shutdown.
  ASSERT_EQ(NonTrivialPayload::live_count.load(), 0);
}

TEST(DeferredBackendTest, RotatingCompressedSinkAndFatalAutoFlush) {
  const std::string dir = TempDir();
  ulog::file::RotatingOptions rot_opt;
  rot_opt.filename = dir + "/def.zst";
  rot_opt.file_size = 64u * 1024u;
  rot_opt.max_files = 3u;
  auto rot_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterZstd>(
          std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
          ulog::file::FileWriterZstdOptions::Min()),
      std::move(rot_opt));
  ASSERT_TRUE(rot_res.ok());

  ulog::DeferredOptions opt;
  opt.ring_capacity = 64u * 1024u;
  opt.max_flush_period = std::chrono::seconds(10);
  auto def_res = ulog::CreateDeferredLogger(opt, std::move(rot_res).value());
  ASSERT_TRUE(def_res.ok());
  auto logger = std::move(def_res).value();
  logger->set_format(ulog::kFormatLevel);

  // fatal() must flush automatically without calling logger->flush() explicitly.
  logger->fatal("crash code={}", 911);

  logger.reset();

  std::string decoded;
  ASSERT_TRUE(DecodeZstd(ReadAll(dir + "/def.zst"), &decoded));
  ASSERT_EQ(decoded, "F crash code=911\n");
}

TEST(DeferredBackendTest, ExhaustionOverflowPoliciesAndOversizedDrop) {
  // 1) Multi-sink full removal -> IsExhausted() + ErrorHandler + clean non-trivial dtor drain
  {
    auto full_state = std::make_shared<FullAfterOneDeferredSink::State>();
    std::mutex err_mtx;
    std::vector<ulog::Status> errs;

    ulog::DeferredOptions opt;
    opt.ring_capacity = 32u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.error_handler = [&](const ulog::Status& st) {
      std::lock_guard<std::mutex> lk(err_mtx);
      errs.push_back(st);
    };
    auto res = ulog::CreateDeferredLogger(opt, std::make_unique<FullAfterOneDeferredSink>(full_state));
    ASSERT_TRUE(res.ok());
    auto logger = std::move(res).value();
    logger->set_format(ulog::kFormatLevel);

    logger->info("first {}", NonTrivialPayload("p1", 1));
    logger->flush();
    ASSERT_FALSE(logger->backend().IsExhausted());

    logger->info("second {}", NonTrivialPayload("p2", 2));
    logger->flush();
    ASSERT_TRUE(logger->backend().IsExhausted());

    // Further writes must be skipped immediately once exhausted.
    logger->info("third {}", NonTrivialPayload("p3", 3));
    std::lock_guard<std::mutex> lk(err_mtx);
    ASSERT_FALSE(errs.empty());
  }
  ASSERT_EQ(NonTrivialPayload::live_count.load(), 0);

  // 2) OverflowPolicy::kDrop when blocked/tiny ring, and oversized frame rejection
  {
    struct BlockerState {
      std::mutex mtx;
      bool gate_open{false};
    } blk;

    std::atomic<uint64_t> written{0};
    struct BlockingCbState {
      BlockerState* blk;
      std::atomic<uint64_t>* written;
    } cbs{&blk, &written};

    ulog::DeferredOptions opt;
    opt.ring_capacity = 2048u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.overflow_policy = ulog::OverflowPolicy::kDrop;
    opt.user_data = &cbs;
    opt.output_cb = [](void* ud, const void*, size_t len) -> int {
      auto* s = static_cast<BlockingCbState*>(ud);
      for (int spin = 0; spin < 200; ++spin) {
        {
          std::lock_guard<std::mutex> lk(s->blk->mtx);
          if (s->blk->gate_open) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      s->written->fetch_add(len, std::memory_order_relaxed);
      return static_cast<int>(len);
    };

    auto res = ulog::CreateDeferredLogger(opt);
    ASSERT_TRUE(res.ok());
    auto logger = std::move(res).value();
    logger->set_format(ulog::kFormatLevel);

    const std::string big(192, 'A');
    for (int i = 0; i < 64; ++i) {
      logger->info("{} {}", i, big);
    }
    const std::string huge(4096, 'B');
    logger->info("{}", huge);

    {
      std::lock_guard<std::mutex> lk(blk.mtx);
      blk.gate_open = true;
    }
    logger->flush();
    ASSERT_GT(logger->backend().dropped_count(), 0u);
    ASSERT_GT(written.load(), 0u);
  }

  // 3) OverflowPolicy::kBlock avoids drops under burst
  {
    auto cap = std::make_shared<CaptureSink::State>();
    ulog::DeferredOptions opt;
    opt.ring_capacity = 4096u;
    opt.max_flush_period = std::chrono::milliseconds(10);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(2);
    auto res = ulog::CreateDeferredLogger(opt, std::make_unique<CaptureSink>(cap));
    ASSERT_TRUE(res.ok());
    auto logger = std::move(res).value();
    logger->set_format(ulog::kFormatLevel);

    const std::string pad(80, 'K');
    for (int i = 0; i < 120; ++i) {
      logger->info("b={} {}", i, pad);
    }
    logger->flush();
    ASSERT_EQ(logger->backend().dropped_count(), 0u);
    std::lock_guard<std::mutex> lk(cap->mtx);
    ASSERT_GT(cap->data.size(), 120u * 80u);
  }
}

TEST(DeferredBackendTest, AllZeroringBackendsAndConcurrentFlush) {
  // 1) SpscRing (1T)
  {
    auto cap = std::make_shared<CaptureSink::State>();
    ulog::DeferredOptions opt;
    opt.ring_capacity = 32u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    auto res = ulog::CreateDeferredLogger<zeroring::SpscRing<std::byte>>(opt, std::make_unique<CaptureSink>(cap));
    ASSERT_TRUE(res.ok());
    auto logger = std::move(res).value();
    logger->set_format(ulog::kFormatLevel);
    for (int i = 0; i < 100; ++i) {
      logger->info("spsc={}", i);
    }
    logger->flush();
    ASSERT_EQ(logger->backend().dropped_count(), 0u);
    std::lock_guard<std::mutex> lk(cap->mtx);
    ASSERT_NE(cap->data.find("I spsc=99\n"), std::string::npos);
  }

  // 2) MpscRing, ShardedMpscRing, MpmcRing (4T concurrent logging + flushes)
  auto verify_mt = [](auto logger_res) {
    ASSERT_TRUE(logger_res.ok());
    auto logger = std::move(logger_res).value();
    auto cap = std::make_shared<CaptureSink::State>();
    logger->set_format(ulog::kFormatLevel);
    logger->set_output_callback(
        [](void* ud, const void* d, size_t len) -> int {
          auto* s = static_cast<CaptureSink::State*>(ud);
          std::lock_guard<std::mutex> lk(s->mtx);
          s->data.append(static_cast<const char*>(d), len);
          return static_cast<int>(len);
        },
        cap.get());

    constexpr int kThreads = 4;
    constexpr int kIters = 150;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
      ts.emplace_back([&, t] {
        for (int i = 0; i < kIters; ++i) {
          logger->info("t={} i={}", t, i);
          if ((i % 50) == 0) logger->flush();
        }
      });
    }
    for (auto& th : ts) th.join();
    logger->flush();
    ASSERT_EQ(logger->backend().dropped_count(), 0u);

    std::lock_guard<std::mutex> lk(cap->mtx);
    size_t lines = 0;
    for (char ch : cap->data) {
      if (ch == '\n') ++lines;
    }
    ASSERT_EQ(lines, static_cast<size_t>(kThreads * kIters));
  };

  {
    ulog::DeferredOptions opt;
    opt.ring_capacity = 256u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(2);
    verify_mt(ulog::CreateDeferredLogger<zeroring::MpscRing<std::byte>>(opt));
  }
  {
    ulog::DeferredOptions opt;
    opt.ring_capacity = 64u * 1024u;
    opt.num_shards = 4u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(2);
    verify_mt(ulog::CreateDeferredLogger<zeroring::ShardedMpscRing<std::byte>>(opt));
  }
  {
    ulog::DeferredOptions opt;
    opt.ring_capacity = 256u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(2);
    verify_mt(ulog::CreateDeferredLogger<zeroring::MpmcRing<std::byte>>(opt));
  }

  // 3) Create validation checks
  {
    ulog::DeferredOptions bad;
    bad.ring_capacity = 0u;
    ASSERT_FALSE(ulog::CreateDeferredLogger(bad).ok());
  }
  {
    ulog::DeferredOptions opt;
    std::unique_ptr<ulog::file::SinkBase> null_sink;
    ASSERT_FALSE(ulog::CreateDeferredLogger(opt, std::move(null_sink)).ok());
  }
}

}  // namespace
