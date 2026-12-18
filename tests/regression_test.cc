// Regression tests for the fixes from the repo-wide review.
#include <gtest/gtest.h>

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <zeroring/mpsc_ring.h>
#include <zstd.h>

#include "ulog/error_handler.h"
#include "ulog/file/file_writer_buffered_io.h"
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/file_writer_unbuffered_io.h"
#include "ulog/file/file_writer_zstd.h"
#include "ulog/file/sink_async_wrapper.h"
#include "ulog/file/sink_limit_size_file.h"
#include "ulog/file/sink_rotating_file.h"
#include "ulog/platform.h"
#include "ulog/result.h"
#include "ulog/status.h"
#include "ulog/ulog.h"
#include "ulog/ulog_c.h"

namespace {

std::string TempDir() {
  char tmpl[] = "/tmp/ulog_reg_XXXXXX";
  const char* d = mkdtemp(tmpl);
  return d ? d : "/tmp";
}

std::string ReadAll(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

TEST(StatusRegression, AssignOkOverErrorThenUse) {
  ulog::Status s = ulog::Status::IOError("boom", "detail");
  ASSERT_FALSE(s.ok());
  s = ulog::Status::OK();
  ASSERT_TRUE(s.ok());
  ASSERT_EQ(s.ToString(), "OK");
  ulog::Status copy = s;  // copy of a previously-errored object must not touch freed memory
  s = ulog::Status::NotFound("x");
  ASSERT_TRUE(s.IsNotFound());
  s = copy;
  ASSERT_TRUE(s.ok());
}

TEST(CoreRegression, FormatFlagMacrosAreParenthesized) {
  // Without parentheses `x & ULOG_F_TIME` would parse as `(x & 1) << 2`.
  ASSERT_EQ(4u & ULOG_F_TIME, 4u);
  ASSERT_EQ(ULOG_F_COLOR | ULOG_F_TIME, 5u);
}

TEST(CoreRegression, InvalidLevelDoesNotCrash) {
  struct ulog_s* logger = logger_create();
  ASSERT_NE(logger, nullptr);
  logger_log(logger, static_cast<enum ulog_level_e>(ULOG_LEVEL_NUMBER + 3), "f", 1, "fn", "x");
  logger_destroy(&logger);
}

TEST(UnbufferedIoRegression, LimitFullAndCloseResetsFd) {
  const std::string dir = TempDir();
  const std::string path = dir + "/a.log";
  ulog::file::FileWriterUnbufferedIo w;
  ASSERT_TRUE(w.Open(path, true, 10).ok());
  ASSERT_TRUE(w.Write("12345", 5).ok());
  ASSERT_TRUE(w.Write("67890", 5).ok());
  ASSERT_TRUE(w.Write("x", 1).IsFull());
  ASSERT_EQ(w.TellP(), 10u);
  ASSERT_TRUE(w.Close().ok());
  ASSERT_FALSE(w.Close().ok());  // second close reports "not opened" rather than closing a stale fd
  ASSERT_EQ(ReadAll(path), "1234567890");
}

TEST(BufferedIoRegression, AppendPreservesSizeAndBinary) {
  const std::string path = TempDir() + "/b.log";
  {
    ulog::file::FileWriterBufferedIo w;
    ASSERT_TRUE(w.Open(path, true, ulog::file::FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w.Write("a\0b", 3).ok());
    ASSERT_TRUE(w.Close().ok());
  }
  ulog::file::FileWriterBufferedIo w;
  ASSERT_TRUE(w.Open(path, false, 4).ok());
  ASSERT_EQ(w.TellP(), 3u);
  ASSERT_TRUE(w.Write("zz", 2).IsFull());
  ASSERT_TRUE(w.Write("z", 1).ok());
  ASSERT_TRUE(w.Close().ok());
  ASSERT_EQ(ReadAll(path), std::string("a\0bz", 4));
}

bool DecodeZstdClean(const std::string& in, std::string* out) {
  out->clear();
  ZSTD_DCtx* d = ZSTD_createDCtx();
  if (!d) return false;
  ZSTD_inBuffer ib{in.data(), in.size(), 0};
  std::vector<char> buf(16 * 1024);
  size_t last_r = 0;
  bool error = false;
  while (ib.pos < ib.size || last_r > 0) {
    const size_t prev_in = ib.pos;
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    last_r = ZSTD_decompressStream(d, &ob, &ib);
    out->append(buf.data(), ob.pos);
    if (ZSTD_isError(last_r)) {
      error = true;
      break;
    }
    if (ib.pos == prev_in && ob.pos == 0) break;
  }
  const bool ok = !error && (last_r == 0);
  ZSTD_freeDCtx(d);
  return ok;
}

TEST(RotatingFileRegression, OversizedRecordIsNotReportedAsFull) {
  const std::string dir = TempDir();
  const std::string path = dir + "/r.log";
  ulog::file::RotatingOptions opt;
  opt.filename = path;
  opt.file_size = 16;
  opt.max_files = 3;
  opt.rotate_on_open = false;
  opt.rotation_strategy = ulog::file::kRename;
  opt.allow_split_oversized = false;
  auto sink_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()), std::move(opt));
  ASSERT_TRUE(sink_res.ok());
  auto sink = std::move(sink_res).value();
  const std::string big(64, 'x');
  const auto st = sink->SinkIt(big.data(), big.size());
  ASSERT_FALSE(st.ok());
  ASSERT_FALSE(st.IsFull());
  ASSERT_FALSE(ulog::file::path_exists(dir + "/r.1.log"));
  // The sink stays usable for normal records.
  ASSERT_TRUE(sink->SinkIt("hello", 5).ok());
}

TEST(RotatingFileRegression, OversizedRecordSplitsAcrossFilesByDefault) {
  const std::string dir = TempDir() + "/split_default";
  ASSERT_TRUE(ulog::file::create_dir(dir));
  ulog::file::RotatingOptions opt;
  opt.filename = dir + "/split.log";
  opt.file_size = 16;
  opt.max_files = 10;
  opt.rotate_on_open = false;
  opt.rotation_strategy = ulog::file::kIncrement;
  opt.cb_file_head = [] { return std::vector<char>{'H', '\n'}; };
  auto sink_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()), std::move(opt));
  ASSERT_TRUE(sink_res.ok());
  auto sink = std::move(sink_res).value();

  const std::string big = "0123456789abcdefghijABCDEFGHIJ0123456789";
  ASSERT_TRUE(sink->SinkIt(big.data(), big.size()).ok());
  ASSERT_TRUE(sink->Flush().ok());
  sink.reset();

  std::string restored;
  size_t file_count = 0;
  for (size_t idx = 0;; ++idx) {
    const std::string file = dir + "/split-" + std::to_string(idx) + ".log";
    if (!ulog::file::path_exists(file)) break;
    ++file_count;
    const std::string raw = ReadAll(file);
    ASSERT_LE(raw.size(), 16u);
    ASSERT_GE(raw.size(), 2u);
    ASSERT_EQ(raw.substr(0, 2), "H\n");
    restored.append(raw.substr(2));
  }
  ASSERT_GT(file_count, 1u);
  ASSERT_EQ(restored, big);
}

TEST(RotatingFileRegression, HeaderTooLargeRejected) {
  const std::string dir = TempDir() + "/hdr_too_big";
  ASSERT_TRUE(ulog::file::create_dir(dir));

  for (const size_t hdr_len : {size_t{8}, size_t{9}}) {
    ulog::file::RotatingOptions opt;
    opt.filename = dir + "/hdr.log";
    opt.file_size = 8;
    opt.max_files = 3;
    opt.cb_file_head = [hdr_len] { return std::vector<char>(hdr_len, 'H'); };
    auto res = ulog::file::SinkRotatingFile::Create(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        std::move(opt));
    ASSERT_FALSE(res.ok());
  }
}

TEST(RotatingFileRegression, OversizedSplitWorksWithCompressedWriter) {
  const std::string dir = TempDir() + "/zstd_split";
  ASSERT_TRUE(ulog::file::create_dir(dir));

  std::string big;
  big.reserve(4096);
  uint32_t x = 0x12345678u;
  for (size_t i = 0; i < 4096; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    big.push_back(static_cast<char>(x & 0xffu));
  }

  ulog::file::RotatingOptions opt;
  opt.filename = dir + "/rec.zst";
  opt.file_size = 512;
  opt.max_files = 32;
  opt.rotate_on_open = false;
  opt.rotation_strategy = ulog::file::kIncrement;
  auto sink_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterZstd>(
          std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
          ulog::file::FileWriterZstdOptions::Min()),
      std::move(opt));
  ASSERT_TRUE(sink_res.ok());
  auto sink = std::move(sink_res).value();

  ASSERT_TRUE(sink->SinkIt(big.data(), big.size()).ok());
  ASSERT_TRUE(sink->Flush().ok());
  sink.reset();

  std::string restored;
  size_t file_count = 0;
  for (size_t idx = 0;; ++idx) {
    const std::string file = dir + "/rec-" + std::to_string(idx) + ".zst";
    if (!ulog::file::path_exists(file)) break;
    ++file_count;
    const std::string raw = ReadAll(file);
    ASSERT_GT(raw.size(), 0u);
    ASSERT_LE(raw.size(), 512u);
    std::string decoded;
    ASSERT_TRUE(DecodeZstdClean(raw, &decoded));
    restored.append(decoded);
  }
  ASSERT_GT(file_count, 1u);
  ASSERT_EQ(restored, big);
}

TEST(RotatingFileRegression, HeaderNotDuplicatedOnAppend) {
  const std::string path = TempDir() + "/h.log";
  auto make = [&]() -> ulog::Result<std::unique_ptr<ulog::file::SinkRotatingFile>> {
    ulog::file::RotatingOptions opt;
    opt.filename = path;
    opt.file_size = 1 << 20;
    opt.max_files = 3;
    opt.rotate_on_open = false;
    opt.rotation_strategy = ulog::file::kRename;
    opt.cb_file_head = [] { return std::vector<char>{'H', '\n'}; };
    return ulog::file::SinkRotatingFile::Create(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        std::move(opt));
  };
  {
    auto s_res = make();
    ASSERT_TRUE(s_res.ok());
    auto s = std::move(s_res).value();
    ASSERT_TRUE(s->SinkIt("a\n", 2).ok());
    ASSERT_TRUE(s->Flush().ok());
  }
  {
    auto s_res = make();
    ASSERT_TRUE(s_res.ok());
    auto s = std::move(s_res).value();
    ASSERT_TRUE(s->SinkIt("b\n", 2).ok());
    ASSERT_TRUE(s->Flush().ok());
  }
  ASSERT_EQ(ReadAll(path), "H\na\nb\n");
}

class FailingFlushSink final : public ulog::file::SinkBase {
 public:
  ulog::Status SinkIt(const void*, size_t) override { return ulog::Status::OK(); }
  ulog::Status Flush() override { return ulog::Status::IOError("flush failed"); }
};

TEST(AsyncRegression, FlushPropagatesDownstreamError) {
  std::atomic<int> err_calls{0};
  ulog::file::AsyncOptions opt;
  opt.fifo_size = 16 * 1024;
  opt.max_flush_period = std::chrono::milliseconds(50);
  opt.error_handler = [&](const ulog::Status& err) {
    if (err.IsIOError()) {
      err_calls.fetch_add(1, std::memory_order_relaxed);
    }
  };
  auto w_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
      opt, std::make_unique<FailingFlushSink>());
  ASSERT_TRUE(w_res.ok());
  auto w = std::move(w_res).value();
  ASSERT_TRUE(w->SinkIt("abc", 3).ok());
  const auto st = w->Flush();
  ASSERT_FALSE(st.ok());
  ASSERT_TRUE(st.IsIOError());
  ASSERT_GE(err_calls.load(std::memory_order_relaxed), 1);
}

class CountingSink final : public ulog::file::SinkBase {
 public:
  ulog::Status SinkIt(const void*, size_t len) override {
    bytes += len;
    return ulog::Status::OK();
  }
  ulog::Status Flush() override { return ulog::Status::OK(); }
  std::atomic<size_t> bytes{0};
};

TEST(AsyncRegression, ManyConcurrentFlushesNeverHang) {
  auto sink = std::make_unique<CountingSink>();
  auto* raw = sink.get();
  ulog::file::AsyncOptions opt;
  opt.fifo_size = 64 * 1024;
  opt.max_flush_period = std::chrono::seconds(60);
  auto w_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(opt, std::move(sink));
  ASSERT_TRUE(w_res.ok());
  auto w = std::move(w_res).value();
  constexpr int kThreads = 4, kIters = 500;
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&] {
      for (int i = 0; i < kIters; ++i) {
        ASSERT_TRUE(w->SinkIt("0123456789", 10, std::chrono::seconds(5)).ok());
        ASSERT_TRUE(w->Flush().ok());
      }
    });
  }
  for (auto& t : ts) t.join();
  ASSERT_TRUE(w->Flush().ok());
  ASSERT_EQ(raw->bytes.load(), static_cast<size_t>(kThreads) * kIters * 10);
}

int CaptureBytes(void* ud, const void* data, size_t len) {
  auto* out = static_cast<std::string*>(ud);
  out->append(static_cast<const char*>(data), len);
  return static_cast<int>(len);
}

int TrapGlobalOutput(void* ud, const void*, size_t len) {
  *static_cast<bool*>(ud) = true;
  return static_cast<int>(len);
}

TEST(CoreRegression, LocalTimeCodeUsesLocalLogger) {
  ulog::Logger local;
  std::string out;
  local.set_output_callback(CaptureBytes, &out);
  local.disable_format(ulog::kFormatColor);

  auto& def = ulog::get_default_logger();
  bool global_called = false;
  def.set_output_callback(TrapGlobalOutput, &global_called);

  (void)local.time_code("work", []() {
    volatile int x = 0;
    (void)x;
  });

  def.set_output_callback(ulog::TextBackend::default_output, nullptr);

  ASSERT_FALSE(global_called);
  ASSERT_NE(out.find("time {"), std::string::npos);
}

TEST(CoreRegression, MultiTokenUpTo16) {
  ulog::Logger local;
  std::string out;
  local.set_output_callback(CaptureBytes, &out);
  local.disable_format(ulog::kFormatColor);

  int t1 = 1, t2 = 2, t3 = 3, t4 = 4, t5 = 5, t6 = 6, t7 = 7, t8 = 8;
  int t9 = 9, t10 = 10, t11 = 11, t12 = 12, t13 = 13, t14 = 14, t15 = 15, t16 = 16;
  ulog::tokens(local, ulog::nv("t1", t1));
  ASSERT_NE(out.find("t1 => 1"), std::string::npos);
  out.clear();

  ulog::tokens(local, ulog::nv("t1", t1), ulog::nv("t2", t2), ulog::nv("t3", t3), ulog::nv("t4", t4),
               ulog::nv("t5", t5), ulog::nv("t6", t6), ulog::nv("t7", t7), ulog::nv("t8", t8),
               ulog::nv("t9", t9), ulog::nv("t10", t10), ulog::nv("t11", t11), ulog::nv("t12", t12),
               ulog::nv("t13", t13), ulog::nv("t14", t14), ulog::nv("t15", t15), ulog::nv("t16", t16));

  ASSERT_NE(out.find("t1 => 1"), std::string::npos);
  ASSERT_NE(out.find("t16 => 16"), std::string::npos);
}

TEST(FileRegression, CreateDirRejectsRegularFile) {
  const std::string dir = TempDir();
  const std::string reg = dir + "/regular_file";
  {
    std::ofstream f(reg, std::ios::binary);
    f << "x";
  }
  ASSERT_FALSE(ulog::file::create_dir(reg));
  ASSERT_FALSE(ulog::file::create_dir(reg + "/sub"));
}

TEST(RotatingFileRegression, RotateOnOpenCreatesParentDir) {
  const std::string nested_dir = TempDir() + "/nested/sub";
  const std::string base = nested_dir + "/inc.log";
  ulog::file::RotatingOptions opt;
  opt.filename = base;
  opt.file_size = 1024;
  opt.max_files = 3;
  opt.rotate_on_open = true;
  opt.rotation_strategy = ulog::file::kIncrement;
  auto sink_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()), std::move(opt));
  ASSERT_TRUE(sink_res.ok());
  auto sink = std::move(sink_res).value();
  ASSERT_TRUE(sink->SinkIt("hello\n", 6).ok());
  ASSERT_TRUE(sink->Flush().ok());
  ASSERT_TRUE(ulog::file::path_exists(nested_dir + "/inc-1.log"));
  ASSERT_TRUE(ulog::file::path_exists(base + ".latest"));
  ASSERT_EQ(ReadAll(nested_dir + "/inc-1.log"), "hello\n");
}

TEST(SinkLimitSizeFileRegression, WritesUpToLimit) {
  const std::string path = TempDir() + "/limit.log";

  // Invalid factory inputs must be rejected cleanly via Result<>.
  ASSERT_FALSE(ulog::file::SinkLimitSizeFile::Create(nullptr, path, 10).ok());
  ASSERT_FALSE(ulog::file::SinkLimitSizeFile::Create(
                   std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()), "",
                   10)
                   .ok());
  ASSERT_FALSE(ulog::file::SinkLimitSizeFile::Create(
                   std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
                   path, 0)
                   .ok());

  auto sink_res = ulog::file::SinkLimitSizeFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()), path, 10);
  ASSERT_TRUE(sink_res.ok());
  auto sink = std::move(sink_res).value();
  ASSERT_TRUE(sink->SinkIt("12345", 5).ok());
  ASSERT_TRUE(sink->SinkIt("67890", 5).ok());
  ASSERT_TRUE(sink->SinkIt("x", 1).IsFull());
  ASSERT_TRUE(sink->Flush().ok());
  ASSERT_EQ(ReadAll(path), "1234567890");
}

TEST(RotationRegression, RenameAndIncrementalCleanupAndCorruptLatest) {
  const std::string dir = TempDir() + "/rotation_reg";
  ASSERT_TRUE(ulog::file::create_dir(dir));

  auto write_file = [](const std::string& p, const std::string& data) {
    ulog::file::FileWriterUnbufferedIo w;
    ASSERT_TRUE(w.Open(p, true, ulog::file::FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w.Write(data.data(), data.size()).ok());
    ASSERT_TRUE(w.Close().ok());
  };

  // RotationStrategyRename: rotate, preserve latest->#1, and clean up extra old files across gaps.
  {
    const std::string base = dir + "/rename_app";
    const std::string ext = ".log";
    ulog::file::RotationStrategyRename rot5(base, ext, 5);
    for (int i = 0; i < 3; ++i) {
      write_file(rot5.LatestFilename(), "msg_" + std::to_string(i));
      ASSERT_TRUE(rot5.Rotate().ok());
    }

    auto backup_path = [&](size_t idx) -> std::string {
      if (ulog::file::path_exists(base + ".1" + ext)) {
        return base + "." + std::to_string(idx) + ext;
      }
      if (ulog::file::path_exists(base + ext + ".1")) {
        return base + ext + "." + std::to_string(idx);
      }
      return base + "-" + std::to_string(idx) + ext;
    };

    ASSERT_TRUE(ulog::file::path_exists(backup_path(1)));
    ASSERT_TRUE(ulog::file::path_exists(backup_path(2)));
    ASSERT_TRUE(ulog::file::path_exists(backup_path(3)));

    // Lower max_files to 2 and leave gaps (#3 missing, #4 present, #5 missing, #6 and #7 present).
    std::remove(backup_path(3).c_str());
    write_file(backup_path(4), "old4");
    write_file(backup_path(6), "old6");
    write_file(backup_path(7), "old7");

    ulog::file::RotationStrategyRename rot2(base, ext, 2);
    write_file(rot2.LatestFilename(), "latest");
    ASSERT_TRUE(rot2.Rotate().ok());

    ASSERT_EQ(ReadAll(backup_path(1)), "latest");
    ASSERT_FALSE(ulog::file::path_exists(backup_path(4)));
    ASSERT_FALSE(ulog::file::path_exists(backup_path(6)));
    ASSERT_FALSE(ulog::file::path_exists(backup_path(7)));
  }

  // RotationStrategyIncremental: atomic .latest, cleanup through index 0 across gaps, and corrupt/empty .latest.
  {
    const std::string base = dir + "/inc_app";
    const std::string ext = ".log";
    const std::string meta = base + ext + ".latest";

    ulog::file::RotationStrategyIncremental inc5(base, ext, 5);
    ASSERT_EQ(inc5.LatestFilename(), base + "-0" + ext);
    for (int i = 0; i < 4; ++i) {
      write_file(inc5.LatestFilename(), "inc_" + std::to_string(i));
      ASSERT_TRUE(inc5.Rotate().ok());
    }
    ASSERT_EQ(inc5.LatestFilename(), base + "-4" + ext);
    ASSERT_EQ(ReadAll(meta), "4");
    ASSERT_FALSE(ulog::file::path_exists(meta + ".tmp"));

    // Create a gap by removing -1.log before lowering max_files to 2; index 0 must still be cleaned up.
    std::remove((base + "-1" + ext).c_str());
    ulog::file::RotationStrategyIncremental inc2(base, ext, 2);
    ASSERT_EQ(inc2.LatestFilename(), base + "-4" + ext);
    write_file(inc2.LatestFilename(), "inc_4");
    ASSERT_TRUE(inc2.Rotate().ok());
    ASSERT_EQ(inc2.LatestFilename(), base + "-5" + ext);
    ASSERT_EQ(ReadAll(meta), "5");
    ASSERT_FALSE(ulog::file::path_exists(meta + ".tmp"));
    ASSERT_TRUE(ulog::file::path_exists(base + "-4" + ext));
    ASSERT_FALSE(ulog::file::path_exists(base + "-3" + ext));
    ASSERT_FALSE(ulog::file::path_exists(base + "-2" + ext));
    ASSERT_FALSE(ulog::file::path_exists(base + "-1" + ext));
    ASSERT_FALSE(ulog::file::path_exists(base + "-0" + ext));

    write_file(meta, "");
    ulog::file::RotationStrategyIncremental inc_empty(base, ext, 2);
    ASSERT_EQ(inc_empty.LatestFilename(), base + "-0" + ext);

    write_file(meta, "not-a-number");
    ulog::file::RotationStrategyIncremental inc_corrupt(base, ext, 2);
    ASSERT_EQ(inc_corrupt.LatestFilename(), base + "-0" + ext);
  }
}

TEST(CoreMacroRegression, HexDumpWidthOneAndFilename) {
  ASSERT_EQ(std::string(ulog::detail::basename("a/b\\c.c")), "c.c");
  ASSERT_EQ(std::string(ulog::detail::basename("a\\b/c.c")), "c.c");

  struct Capture {
    std::string out;
  } cap;
  struct ulog_s *logger = logger_create();
  ASSERT_NE(logger, nullptr);
  logger_set_user_data(logger, &cap);
  logger_set_output_callback(logger, [](void *ud, const void *d, size_t len) -> int {
    auto *c = static_cast<Capture *>(ud);
    c->out.append(static_cast<const char *>(d), len);
    return static_cast<int>(len);
  });
  logger_format_disable(logger, ULOG_F_COLOR | ULOG_F_NUMBER | ULOG_F_TIME |
                                ULOG_F_PROCESS_ID | ULOG_F_LEVEL |
                                ULOG_F_FILE_LINE | ULOG_F_FUNCTION);

  const uint8_t data[2] = {'A', 'B'};
  const uintptr_t end_addr = logger_hex_dump(logger, data, sizeof(data), 1, 0, true);
  ASSERT_EQ(end_addr, 2u);
  ASSERT_EQ(cap.out, "00000000  41  |A|\n00000001  42  |B|\n00000002\n");

  cap.out.clear();
  LOGGER_LOCAL_HEX_DUMP(logger, data, sizeof(data), 1);
  ASSERT_NE(cap.out.find("hex_dump(data:data, length:2, width:1) =>\n"), std::string::npos);

  logger_destroy(&logger);
}

TEST(FoundationTest, ResultValueMoveOnlyAndError) {
  ulog::Result<int> r(42);
  ASSERT_TRUE(r.ok());
  ASSERT_TRUE(static_cast<bool>(r));
  ASSERT_TRUE(r.status().ok());
  ASSERT_EQ(*r, 42);
  ASSERT_EQ(r.value(), 42);
  ASSERT_EQ(r.value_or(7), 42);

  ulog::Result<std::unique_ptr<int>> mv(std::make_unique<int>(42));
  ASSERT_TRUE(mv.ok());
  ASSERT_NE(*mv, nullptr);
  ASSERT_EQ(**mv, 42);
  std::unique_ptr<int> taken = std::move(mv).value();
  ASSERT_NE(taken, nullptr);
  ASSERT_EQ(*taken, 42);

  ulog::Result<std::unique_ptr<ulog::file::FileWriterBase>> poly(
      std::make_unique<ulog::file::FileWriterUnbufferedIo>());
  ASSERT_TRUE(poly.ok());
  ASSERT_NE(poly.value().get(), nullptr);

  ulog::Result<int> err(ulog::Status::IOError("disk full"));
  ASSERT_FALSE(err.ok());
  ASSERT_FALSE(static_cast<bool>(err));
  ASSERT_TRUE(err.status().IsIOError());
  ASSERT_EQ(err.value_or(7), 7);

  ulog::Result<int> bad_ok(ulog::Status::OK());
  ASSERT_FALSE(bad_ok.ok());
  ASSERT_TRUE(bad_ok.status().IsCorruption());
}

TEST(FoundationTest, ErrorHandlerDispatch) {
  int calls = 0;
  ulog::Status last_status = ulog::Status::OK();
  ulog::ErrorHandler handler = [&](const ulog::Status& status) {
    ++calls;
    last_status = status;
  };

  ulog::ReportError(handler, ulog::Status::OK());
  ASSERT_EQ(calls, 0);
  ASSERT_TRUE(last_status.ok());

  ulog::ReportError(handler, ulog::Status::IOError("x"));
  ASSERT_EQ(calls, 1);
  ASSERT_TRUE(last_status.IsIOError());

  ulog::ReportError(ulog::IgnoreErrorHandler, ulog::Status::IOError("ignored"));
}

TEST(FoundationTest, PlatformPosixDefaults) {
  ASSERT_GT(ulog::platform::real_time_us(), 0u);
  const auto t1 = ulog::platform::monotonic_time_us();
  const auto t2 = ulog::platform::monotonic_time_us();
  ASSERT_GE(t2, t1);
  ASSERT_GT(ulog::platform::get_pid(), 0);
  ASSERT_NE(ulog::platform::get_tid(), 0);

  std::tm lt{};
  ASSERT_TRUE(ulog::platform::localtime_safe(0, &lt));
  ASSERT_GE(lt.tm_year, 69);
  ASSERT_LE(lt.tm_year, 71);
  ASSERT_FALSE(ulog::platform::localtime_safe(0, nullptr));
}

}  // namespace
