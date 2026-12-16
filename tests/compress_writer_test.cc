//
// Round-trip tests for the compressing file writers (zstd / gzip / lz4).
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
             (ts / 1000) % 60, ts % 1000, 1000 + static_cast<unsigned>(rng() % 30), 1000 + static_cast<unsigned>(rng() % 30), "VDIWE"[rng() % 5], kTags[rng() % 5],
             static_cast<unsigned>(rng() % 100), static_cast<unsigned>(rng()), (rng() % 3) ? "idle" : "busy");
    out += line;
  }
  return out;
}

std::string ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string DecodeGzip(const std::string& in) {
  std::string out;
  z_stream z{};
  EXPECT_EQ(inflateInit2(&z, 15 + 32), Z_OK);
  z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  z.avail_in = static_cast<uInt>(in.size());
  std::vector<char> buf(64 * 1024);
  while (z.avail_in > 0) {  // concatenated gzip members
    int ret;
    do {
      z.next_out = reinterpret_cast<Bytef*>(buf.data());
      z.avail_out = static_cast<uInt>(buf.size());
      ret = inflate(&z, Z_NO_FLUSH);
      EXPECT_TRUE(ret == Z_OK || ret == Z_STREAM_END) << ret;
      if (ret != Z_OK && ret != Z_STREAM_END) return out;
      out.append(buf.data(), buf.size() - z.avail_out);
    } while (ret != Z_STREAM_END);
    inflateReset(&z);
  }
  inflateEnd(&z);
  return out;
}

std::string DecodeZstd(const std::string& in) {
  std::string out;
  ZSTD_DCtx* d = ZSTD_createDCtx();
  ZSTD_inBuffer ib{in.data(), in.size(), 0};
  std::vector<char> buf(64 * 1024);
  while (ib.pos < ib.size) {  // concatenated frames
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    const size_t r = ZSTD_decompressStream(d, &ob, &ib);
    EXPECT_FALSE(ZSTD_isError(r)) << ZSTD_getErrorName(r);
    if (ZSTD_isError(r)) break;
    out.append(buf.data(), ob.pos);
  }
  ZSTD_freeDCtx(d);
  return out;
}

std::string DecodeLz4(const std::string& in) {
  std::string out;
  LZ4F_dctx* d = nullptr;
  EXPECT_FALSE(LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION)));
  const char* src = in.data();
  size_t left = in.size();
  std::vector<char> buf(256 * 1024);
  while (left > 0) {  // concatenated frames
    size_t dst_size = buf.size(), src_size = left;
    const size_t r = LZ4F_decompress(d, buf.data(), &dst_size, src, &src_size, nullptr);
    EXPECT_FALSE(LZ4F_isError(r)) << LZ4F_getErrorName(r);
    if (LZ4F_isError(r)) break;
    out.append(buf.data(), dst_size);
    src += src_size;
    left -= src_size;
    if (src_size == 0 && dst_size == 0) break;
  }
  LZ4F_freeDecompressionContext(d);
  return out;
}

using WriterFactory = std::function<std::unique_ptr<FileWriterBase>()>;
using Decoder = std::function<std::string(const std::string&)>;

struct Case {
  const char* name;
  WriterFactory make;
  Decoder decode;
};

std::unique_ptr<FileWriterBase> Io() { return std::make_unique<FileWriterUnbufferedIo>(); }

std::vector<Case> Cases() {
  return {
      {"zstd_min", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Min()); }, DecodeZstd},
      {"zstd_balanced", [] { return std::make_unique<FileWriterZstd>(Io(), FileWriterZstdOptions::Balanced()); },
       DecodeZstd},
      {"zstd_small_frames",
       [] {
         auto o = FileWriterZstdOptions::Low();
         o.max_frame_in = 4096;
         return std::make_unique<FileWriterZstd>(Io(), o);
       },
       DecodeZstd},
      {"gzip_tiny", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::Tiny()); },
       DecodeGzip},
      {"gzip_high", [] { return std::make_unique<FileWriterDeflate>(Io(), FileWriterDeflateOptions::High()); },
       DecodeGzip},
      {"gzip_small_frames",
       [] {
         auto o = FileWriterDeflateOptions::Min();
         o.max_frame_in = 4096;
         return std::make_unique<FileWriterDeflate>(Io(), o);
       },
       DecodeGzip},
      {"lz4_tiny", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Tiny()); }, DecodeLz4},
      {"lz4_balanced", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::Balanced()); },
       DecodeLz4},
      {"lz4_high", [] { return std::make_unique<FileWriterLz4>(Io(), FileWriterLz4Options::High()); }, DecodeLz4},
      {"lz4_independent",
       [] {
         auto o = FileWriterLz4Options::Tiny();
         o.history_size = 0;
         return std::make_unique<FileWriterLz4>(Io(), o);
       },
       DecodeLz4},
      {"lz4_small_frames",
       [] {
         auto o = FileWriterLz4Options::Tiny();
         o.max_frame_in = 5000;
         return std::make_unique<FileWriterLz4>(Io(), o);
       },
       DecodeLz4},
  };
}

class CompressWriterTest : public ::testing::TestWithParam<size_t> {
 protected:
  void SetUp() override { path_ = "/tmp/ulog_compress_test_" + std::to_string(getpid()) + "_" + std::to_string(GetParam()); }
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
    ASSERT_EQ(c.decode(compressed), input);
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
    ASSERT_EQ(c.decode(ReadFile(path)), input.substr(0, half));
    ASSERT_TRUE(w->Write(input.data() + half, input.size() - half).ok());
    ASSERT_TRUE(w->Close().ok());
    ASSERT_EQ(c.decode(ReadFile(path)), input);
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
    ASSERT_EQ(c.decode(compressed), input.substr(0, written));
  }
  std::remove(path.c_str());
}

TEST(CompressWriter, MemoryUsage) {
  // LZ4 tiny preset must stay far below the other backends
  FileWriterLz4 lz4(Io(), FileWriterLz4Options::Tiny());
  EXPECT_LT(lz4.MemoryUsage(), 24u * 1024);
  FileWriterDeflate gz(Io(), FileWriterDeflateOptions::Tiny());
  EXPECT_LT(gz.MemoryUsage(), 33u * 1024);
}
