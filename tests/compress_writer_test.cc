//
// Round-trip, flush, size-limit, crash-boundary and truncation tests for zstd / gzip / lz4 writers.
//
#include <lz4frame.h>
#include <zlib.h>
#include <zstd.h>

#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "ulog/file/file_writer_deflate.h"
#include "ulog/file/file_writer_lz4.h"
#include "ulog/file/file_writer_unbuffered_io.h"
#include "ulog/file/file_writer_zstd.h"

using namespace ulog::file;

namespace {

// Deterministic, log-like text (compressible but not trivially so)
std::string MakeLog(size_t bytes) {
  static const char* kTags[] = {"ActivityManager", "WifiService", "kernel", "SurfaceFlinger", "bt_hci"};
  std::mt19937 rng(12345);
  std::string out;
  out.reserve(bytes + 256);
  int ts = 0;
  while (out.size() < bytes) {
    ts += rng() % 50;
    char line[256];
    snprintf(line, sizeof(line), "12-16 10:%02d:%02d.%03d %5u %5u %c %s: event=%u value=%x state=%s\n", (ts / 60000) % 60,
             (ts / 1000) % 60, ts % 1000, 1000 + static_cast<unsigned>(rng() % 30),
             1000 + static_cast<unsigned>(rng() % 30), "VDIWE"[rng() % 5], kTags[rng() % 5],
             static_cast<unsigned>(rng() % 100), static_cast<unsigned>(rng()), (rng() % 3) ? "idle" : "busy");
    out += line;
  }
  return out;
}

std::string ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

struct DecodeResult {
  std::string out;
  bool clean_eof = false;
  bool error = false;
};

DecodeResult DecodeGzipEx(const std::string& in) {
  DecodeResult res{{}, in.empty(), false};
  if (in.empty()) return res;
  z_stream z{};
  if (inflateInit2(&z, 15 + 32) != Z_OK) {
    res.error = true;
    return res;
  }
  z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  z.avail_in = static_cast<uInt>(in.size());
  std::vector<char> buf(64 * 1024);
  while (z.avail_in > 0) {  // concatenated gzip members
    res.clean_eof = false;
    while (true) {
      z.next_out = reinterpret_cast<Bytef*>(buf.data());
      z.avail_out = static_cast<uInt>(buf.size());
      const int ret = inflate(&z, Z_NO_FLUSH);
      res.out.append(buf.data(), buf.size() - z.avail_out);
      if (ret == Z_STREAM_END) {
        res.clean_eof = true;
        inflateReset(&z);
        break;
      }
      if (ret == Z_BUF_ERROR && z.avail_in == 0) {
        break;  // truncated stream
      }
      if (ret != Z_OK) {
        res.error = true;
        break;
      }
      if (z.avail_in == 0 && z.avail_out > 0) {
        break;  // consumed all input without reaching end of member
      }
    }
    if (res.error || !res.clean_eof) break;
  }
  inflateEnd(&z);
  return res;
}

DecodeResult DecodeZstdEx(const std::string& in) {
  DecodeResult res{{}, true, false};
  ZSTD_DCtx* d = ZSTD_createDCtx();
  if (!d) {
    res.error = true;
    res.clean_eof = false;
    return res;
  }
  ZSTD_inBuffer ib{in.data(), in.size(), 0};
  std::vector<char> buf(64 * 1024);
  size_t last_r = 0;
  while (ib.pos < ib.size || last_r > 0) {  // concatenated frames
    const size_t prev_in = ib.pos;
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    last_r = ZSTD_decompressStream(d, &ob, &ib);
    res.out.append(buf.data(), ob.pos);
    if (ZSTD_isError(last_r)) {
      res.error = true;
      break;
    }
    if (ib.pos == prev_in && ob.pos == 0) break;  // truncated input
  }
  res.clean_eof = (last_r == 0 && !res.error);
  ZSTD_freeDCtx(d);
  return res;
}

DecodeResult DecodeLz4Ex(const std::string& in) {
  DecodeResult res{{}, true, false};
  LZ4F_dctx* d = nullptr;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION))) {
    res.error = true;
    res.clean_eof = false;
    return res;
  }
  const char* src = in.data();
  size_t left = in.size();
  std::vector<char> buf(256 * 1024);
  size_t last_r = 0;
  while (left > 0 || last_r > 0) {  // concatenated frames
    size_t dst_size = buf.size(), src_size = left;
    last_r = LZ4F_decompress(d, buf.data(), &dst_size, src, &src_size, nullptr);
    res.out.append(buf.data(), dst_size);
    if (LZ4F_isError(last_r)) {
      res.error = true;
      break;
    }
    src += src_size;
    left -= src_size;
    if (src_size == 0 && dst_size == 0) break;  // truncated input
  }
  res.clean_eof = (last_r == 0 && !res.error);
  LZ4F_freeDecompressionContext(d);
  return res;
}

using WriterFactory = std::function<std::unique_ptr<FileWriterBase>()>;
using DecoderEx = std::function<DecodeResult(const std::string&)>;

struct Case {
  const char* name;
  WriterFactory make;
  DecoderEx decode_ex;
};

std::unique_ptr<FileWriterBase> Io() { return std::make_unique<FileWriterUnbufferedIo>(); }

std::vector<Case> Cases() {
  return {
      {"zstd_min", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Min()); }, DecodeZstdEx},
      {"zstd_balanced", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Balanced()); },
       DecodeZstdEx},
      {"zstd_small_frames",
       [] {
         auto o = FileWriterZstdOptions::Low();
         o.max_frame_in = 4096;
         return std::make_unique<FileWriterZstd>(Io(), o);
       },
       DecodeZstdEx},
      {"gzip_tiny", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::Tiny()); },
       DecodeGzipEx},
      {"gzip_balanced", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::Balanced()); },
       DecodeGzipEx},
      {"gzip_high", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::High()); },
       DecodeGzipEx},
      {"gzip_small_frames",
       [] {
         auto o = FileWriterDeflateOptions::Min();
         o.max_frame_in = 4096;
         return std::make_unique<FileWriterDeflate>(Io(), o);
       },
       DecodeGzipEx},
      {"lz4_tiny", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Tiny()); }, DecodeLz4Ex},
      {"lz4_balanced", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Balanced()); },
       DecodeLz4Ex},
      {"lz4_high", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::High()); }, DecodeLz4Ex},
      {"lz4_independent",
       [] {
         auto o = FileWriterLz4Options::Tiny();
         o.history_size = 0;
         return std::make_unique<FileWriterLz4>(Io(), o);
       },
       DecodeLz4Ex},
      {"lz4_small_frames",
       [] {
         auto o = FileWriterLz4Options::Tiny();
         o.max_frame_in = 5000;
         return std::make_unique<FileWriterLz4>(Io(), o);
       },
       DecodeLz4Ex},
  };
}

class CompressWriterTest : public ::testing::TestWithParam<size_t> {
 protected:
  void SetUp() override {
    path_ = "/tmp/ulog_compress_test_" + std::to_string(getpid()) + "_" + std::to_string(GetParam());
  }
  void TearDown() override { std::remove(path_.c_str()); }
  std::string path_;
};

}  // namespace

// Parameter: size of each Write() call (0 = one big write)
TEST_P(CompressWriterTest, RoundTrip) {
  const std::string input = MakeLog(300 * 1024);
  const size_t chunk = GetParam() ? GetParam() : input.size();
  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path_, true, FileWriterBase::kNoLimit).ok());
    for (size_t pos = 0; pos < input.size(); pos += chunk) {
      ASSERT_TRUE(w->Write(input.data() + pos, std::min(chunk, input.size() - pos)).ok());
    }
    ASSERT_TRUE(w->Close().ok());
    const std::string compressed = ReadFile(path_);
    ASSERT_LT(compressed.size(), input.size());
    const auto r = c.decode_ex(compressed);
    ASSERT_FALSE(r.error);
    ASSERT_TRUE(r.clean_eof);
    ASSERT_EQ(r.out, input);
  }
}

INSTANTIATE_TEST_SUITE_P(ChunkSizes, CompressWriterTest, ::testing::Values(0, 1, 77, 1000, 5000, 70000));

TEST(CompressWriter, FlushKeepsFileDecodable) {
  const std::string input = MakeLog(50 * 1024);
  const std::string path = "/tmp/ulog_compress_flush_" + std::to_string(getpid());
  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path, true, FileWriterBase::kNoLimit).ok());
    const size_t half = input.size() / 2;
    ASSERT_TRUE(w->Write(input.data(), half).ok());
    ASSERT_TRUE(w->Flush().ok());
    // Everything written before Flush() must be decodable while the file is still open
    {
      const auto r = c.decode_ex(ReadFile(path));
      ASSERT_FALSE(r.error);
      ASSERT_TRUE(r.clean_eof);
      ASSERT_EQ(r.out, input.substr(0, half));
    }
    ASSERT_TRUE(w->Write(input.data() + half, input.size() - half).ok());
    ASSERT_TRUE(w->Close().ok());
    {
      const auto r = c.decode_ex(ReadFile(path));
      ASSERT_FALSE(r.error);
      ASSERT_TRUE(r.clean_eof);
      ASSERT_EQ(r.out, input);
    }
  }
  std::remove(path.c_str());
}

TEST(CompressWriter, ReportsFullAndStaysUnderLimit) {
  const std::string input = MakeLog(200 * 1024);
  const std::string path = "/tmp/ulog_compress_full_" + std::to_string(getpid());
  constexpr size_t kLimit = 20 * 1024;
  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path, true, kLimit).ok());
    size_t written = 0;
    bool full = false;
    for (size_t pos = 0; pos < input.size(); pos += 1000) {
      const size_t n = std::min<size_t>(1000, input.size() - pos);
      const auto st = w->Write(input.data() + pos, n);
      if (st.IsFull()) {
        full = true;
        break;
      }
      ASSERT_TRUE(st.ok());
      written += n;
    }
    ASSERT_TRUE(full);
    ASSERT_TRUE(w->Close().ok());
    const std::string compressed = ReadFile(path);
    ASSERT_LE(compressed.size(), kLimit);
    ASSERT_GT(compressed.size(), kLimit / 2);
    const auto r = c.decode_ex(compressed);
    ASSERT_FALSE(r.error);
    ASSERT_TRUE(r.clean_eof);
    ASSERT_EQ(r.out, input.substr(0, written));
  }
  std::remove(path.c_str());
}

TEST(CompressWriter, UnflushedSmallWriteKeepsDiskFrameCleanAndAppendable) {
  const std::string input = MakeLog(40 * 1024);
  const std::string part1 = input.substr(0, 20 * 1024);
  const std::string unflushed = input.substr(20 * 1024, 3 * 1024);
  const std::string part3 = input.substr(23 * 1024, 10 * 1024);
  const std::string path = "/tmp/ulog_compress_unflushed_" + std::to_string(getpid());
  const std::string path2 = path + "_append";

  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    {
      auto w1 = c.make();
      ASSERT_TRUE(w1->Open(path, true, FileWriterBase::kNoLimit).ok());
      ASSERT_TRUE(w1->Write(part1.data(), part1.size()).ok());
      ASSERT_TRUE(w1->Flush().ok());

      // Write small amount that fits in staging/compressor output buffers without calling Flush()
      ASSERT_TRUE(w1->Write(unflushed.data(), unflushed.size()).ok());

      // Snapshot the file while w1 is still open and unflushed (simulates sudden kill before next Flush)
      const std::string on_disk = ReadFile(path);
      const auto r1 = c.decode_ex(on_disk);
      ASSERT_FALSE(r1.error);
      ASSERT_TRUE(r1.clean_eof);
      ASSERT_EQ(r1.out, part1);

      {
        std::ofstream copy(path2, std::ios::binary | std::ios::trunc);
        copy.write(on_disk.data(), static_cast<std::streamsize>(on_disk.size()));
      }
      ASSERT_TRUE(w1->Close().ok());
    }

    // Reopen snapshot with truncate=false (O_APPEND) and append new frame cleanly
    auto w2 = c.make();
    ASSERT_TRUE(w2->Open(path2, false, FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w2->Write(part3.data(), part3.size()).ok());
    ASSERT_TRUE(w2->Close().ok());

    const auto r2 = c.decode_ex(ReadFile(path2));
    ASSERT_FALSE(r2.error);
    ASSERT_TRUE(r2.clean_eof);
    ASSERT_EQ(r2.out, part1 + part3);
  }
  std::remove(path.c_str());
  std::remove(path2.c_str());
}

TEST(CompressWriter, TruncatedMidFrameRecoversValidPrefix) {
  const std::string input = MakeLog(200 * 1024);
  const std::string path = "/tmp/ulog_compress_trunc_" + std::to_string(getpid());
  const std::vector<Case> targets = {
      {"zstd_min", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Min()); }, DecodeZstdEx},
      {"zstd_balanced", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Balanced()); },
       DecodeZstdEx},
      {"gzip_tiny", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::Tiny()); },
       DecodeGzipEx},
      {"gzip_balanced", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::Balanced()); },
       DecodeGzipEx},
      {"lz4_tiny", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Tiny()); }, DecodeLz4Ex},
      {"lz4_balanced", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Balanced()); },
       DecodeLz4Ex},
  };

  for (const auto& c : targets) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path, true, FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w->Write(input.data(), 50 * 1024).ok());
    ASSERT_TRUE(w->Flush().ok());
    const size_t after_flush_size = ReadFile(path).size();
    ASSERT_GT(after_flush_size, 0u);

    ASSERT_TRUE(w->Write(input.data() + 50 * 1024, input.size() - 50 * 1024).ok());
    ASSERT_TRUE(w->Close().ok());

    const std::string compressed = ReadFile(path);
    ASSERT_GT(compressed.size(), after_flush_size + 50);

    const std::vector<size_t> cuts = {
        compressed.size() - 1,
        compressed.size() - 15,
        compressed.size() / 2,
        after_flush_size + 5,
    };
    for (const size_t len : cuts) {
      SCOPED_TRACE(len);
      const auto r = c.decode_ex(compressed.substr(0, len));
      ASSERT_EQ(r.out, input.substr(0, r.out.size()));
      ASSERT_GE(r.out.size(), 50u * 1024);
    }
  }
  std::remove(path.c_str());
}

TEST(CompressWriter, ZeroLengthWrite) {
  const std::string input = MakeLog(8 * 1024);
  const std::string path = "/tmp/ulog_compress_zero_" + std::to_string(getpid());
  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path, true, FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w->Write("", 0).ok());
    ASSERT_TRUE(w->Write(input.data(), input.size()).ok());
    ASSERT_TRUE(w->Write("", 0).ok());
    ASSERT_TRUE(w->Flush().ok());
    ASSERT_TRUE(w->Write("", 0).ok());
    ASSERT_TRUE(w->Close().ok());
    const auto r = c.decode_ex(ReadFile(path));
    ASSERT_FALSE(r.error);
    ASSERT_TRUE(r.clean_eof);
    ASSERT_EQ(r.out, input);
  }
  std::remove(path.c_str());
}

TEST(CompressWriter, MemoryUsage) {
  // LZ4 tiny preset must stay far below the other backends
  FileWriterLz4 lz4(Io(), FileWriterLz4Options::Tiny());
  ASSERT_LT(lz4.MemoryUsage(), 24u * 1024);
  FileWriterDeflate gz(Io(), FileWriterDeflateOptions::Tiny());
  ASSERT_LT(gz.MemoryUsage(), 33u * 1024);
}

TEST(CompressWriter, AdaptiveLimitHandlesRandomData) {
  std::string input(32 * 1024, '\0');
  unsigned seed = 0x12345678u;
  for (size_t i = 0; i < input.size(); ++i) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    input[i] = static_cast<char>(seed & 0xffu);
  }
  const std::string path = "/tmp/ulog_compress_rand_" + std::to_string(getpid());
  constexpr size_t kLimit = 10 * 1024;
  for (const auto& c : Cases()) {
    SCOPED_TRACE(c.name);
    auto w = c.make();
    ASSERT_TRUE(w->Open(path, true, kLimit).ok());
    size_t written = 0;
    bool full = false;
    for (size_t pos = 0; pos < input.size(); pos += 512) {
      const size_t n = std::min<size_t>(512, input.size() - pos);
      const auto st = w->Write(input.data() + pos, n);
      if (st.IsFull()) {
        full = true;
        break;
      }
      ASSERT_TRUE(st.ok());
      written += n;
    }
    ASSERT_TRUE(full);
    ASSERT_GT(written, 0u);
    ASSERT_TRUE(w->Close().ok());
    const std::string compressed = ReadFile(path);
    ASSERT_LE(compressed.size(), kLimit);
    const auto r = c.decode_ex(compressed);
    ASSERT_FALSE(r.error);
    ASSERT_TRUE(r.clean_eof);
    ASSERT_EQ(r.out, input.substr(0, written));
  }
  std::remove(path.c_str());
}

namespace {
class FailingFileWriter final : public FileWriterBase {
public:
  explicit FailingFileWriter(std::shared_ptr<bool> fail_io) : fail_io_(std::move(fail_io)) {}

  ulog::Status Open(const std::string&, bool, size_t) override {
    open_ = true;
    pos_ = 0;
    return ulog::Status::OK();
  }

  ulog::Status Write(const void*, size_t length) override {
    if (!open_) return ulog::Status::Corruption("Not opened");
    if (*fail_io_) return ulog::Status::IOError("Injected write failure");
    pos_ += length;
    return ulog::Status::OK();
  }

  ulog::Status Flush() override {
    if (!open_) return ulog::Status::Corruption("Not opened");
    if (*fail_io_) return ulog::Status::IOError("Injected flush failure");
    return ulog::Status::OK();
  }

  ulog::Status Close() override {
    open_ = false;
    return ulog::Status::OK();
  }

  size_t TellP() override { return pos_; }

private:
  std::shared_ptr<bool> fail_io_;
  bool open_{false};
  size_t pos_{0};
};
}  // namespace

TEST(CompressWriter, UnopenedAndFaultedWriterReturnErrorWithoutHanging) {
  std::string big(256 * 1024, '\0');
  unsigned seed = 0x9e3779b9u;
  for (size_t i = 0; i < big.size(); ++i) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    big[i] = static_cast<char>(seed & 0xffu);
  }

  using MakeWithIo = std::function<std::unique_ptr<FileWriterBase>(std::unique_ptr<FileWriterBase>)>;
  const std::vector<std::pair<const char*, MakeWithIo>> factories = {
      {"zstd", [](std::unique_ptr<FileWriterBase> io) {
         return std::make_unique<FileWriterZstd>(std::move(io), FileWriterZstdOptions::Min());
       }},
      {"deflate", [](std::unique_ptr<FileWriterBase> io) {
         return std::make_unique<FileWriterDeflate>(std::move(io), FileWriterDeflateOptions::Tiny());
       }},
      {"lz4", [](std::unique_ptr<FileWriterBase> io) {
         return std::make_unique<FileWriterLz4>(std::move(io), FileWriterLz4Options::Tiny());
       }},
  };

  for (const auto& entry : factories) {
    SCOPED_TRACE(entry.first);
    {
      auto w = entry.second(Io());
      ASSERT_FALSE(w->Write("abc", 3).ok());
      ASSERT_FALSE(w->Flush().ok());
    }
    {
      auto fail_io = std::make_shared<bool>(false);
      auto w = entry.second(std::make_unique<FailingFileWriter>(fail_io));
      ASSERT_TRUE(w->Open("/tmp/unused_fault_flush", true, FileWriterBase::kNoLimit).ok());
      ASSERT_TRUE(w->Write("hello", 5).ok());
      *fail_io = true;
      ASSERT_FALSE(w->Flush().ok());
      ASSERT_FALSE(w->Write("more", 4).ok());
      ASSERT_FALSE(w->Flush().ok());
      (void)w->Close();
    }
    {
      auto fail_io = std::make_shared<bool>(false);
      auto w = entry.second(std::make_unique<FailingFileWriter>(fail_io));
      ASSERT_TRUE(w->Open("/tmp/unused_fault_write", true, FileWriterBase::kNoLimit).ok());
      *fail_io = true;
      ASSERT_FALSE(w->Write(big.data(), big.size()).ok());
      ASSERT_FALSE(w->Write("x", 1).ok());
      ASSERT_FALSE(w->Flush().ok());
      (void)w->Close();
    }
  }
}

TEST(CompressWriter, NullUnderlyingWriterReturnsError) {
  const std::string path = "/tmp/ulog_null_writer_test_" + std::to_string(getpid());
  FileWriterZstd zstd(nullptr);
  FileWriterDeflate deflate(nullptr);
  FileWriterLz4 lz4(nullptr);

  ASSERT_TRUE(zstd.Open(path, true, FileWriterBase::kNoLimit).IsInvalidArgument());
  ASSERT_TRUE(deflate.Open(path, true, FileWriterBase::kNoLimit).IsInvalidArgument());
  ASSERT_TRUE(lz4.Open(path, true, FileWriterBase::kNoLimit).IsInvalidArgument());
}

