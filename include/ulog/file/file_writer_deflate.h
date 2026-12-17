#pragma once
#include <zlib.h>

#include <cassert>
#include <cstdint>
#include <memory>
#include <vector>

#include "file.h"
#include "file_writer_base.h"

namespace ulog::file {

/**
 * Deflate (gzip container) compression parameters.
 *
 * zlib's memory is roughly: 2 * 2^window_bits (window) + 2 * 2^(mem_level+7) (hash heads/prev, pending buffer)
 * + ~7KB of state. On Android logcat text, deflate gives a better ratio than zstd below ~150KB of memory.
 *
 * Measured on the loghub Android logcat sample (heap peak incl. 4KB out buffer, ratio = original/compressed):
 *
 *   preset     level/wbits/memLevel   memory   ratio
 *   Min        6/11/2                 ~20KB    5.0
 *   Low        6/13/2                 ~45KB    7.4
 *   Balanced   6/14/3                 ~80KB    9.4
 *   High       6/15/8                 ~272KB   10.9
 *
 * Speed (single thread, level 6): ~20-35MB/s on logcat, i.e. 2-4x slower than zstd btlazy2 at similar memory
 * and ~10x slower than zstd fast strategies; use level 1 (~60-150MB/s) if CPU matters more than ratio.
 */
struct FileWriterDeflateOptions {
  int level = 6;
  int window_bits = 14;  // 9..15
  int mem_level = 3;     // 1..9
  int strategy = Z_DEFAULT_STRATEGY;
  size_t max_frame_in = 1 << 20;  // Each frame is an independent gzip member (`zcat` handles concatenation)
  size_t out_buffer_size = 4 * 1024;

  /// Fits in 32KB total (~31.6KB incl. 1KB out buffer): ratio ~5.0 (mac syslog) / ~8.4 (hadoop), 30-50MB/s. Hard 32KB budgets.
  static FileWriterDeflateOptions Tiny() { return {9, 12, 4, Z_DEFAULT_STRATEGY, 64 << 10, 1 << 10}; }
  static FileWriterDeflateOptions Min() { return {6, 11, 2, Z_DEFAULT_STRATEGY, 64 << 10, 4 << 10}; }
  static FileWriterDeflateOptions Low() { return {6, 13, 2, Z_DEFAULT_STRATEGY, 256 << 10, 4 << 10}; }
  static FileWriterDeflateOptions Balanced() { return {}; }
  static FileWriterDeflateOptions High() { return {6, 15, 8, Z_DEFAULT_STRATEGY, 4 << 20, 16 << 10}; }
};

/// Streams data into a gzip file (`.gz`), one gzip member per frame.
class FileWriterDeflate final : public FileWriterBase {
 public:
  using Options = FileWriterDeflateOptions;

  explicit FileWriterDeflate(std::unique_ptr<FileWriterBase>&& file_writer, const Options& opt = Options())
      : config_file_limit_size_(kNoLimit), config_max_frame_in_(opt.max_frame_in), file_(std::move(file_writer)) {
    const size_t out_sz = opt.out_buffer_size < 64 ? 64 : opt.out_buffer_size;
    out_buffer_.resize(out_sz);
    strm_ = {};
    // windowBits + 16 selects the gzip wrapper. 9 is not supported by every zlib for raw streams; keep >= 9.
    const int wb = opt.window_bits < 9 ? 9 : (opt.window_bits > 15 ? 15 : opt.window_bits);
    const int ml = opt.mem_level < 1 ? 1 : (opt.mem_level > 9 ? 9 : opt.mem_level);
    // zlib has no memory query API; estimate: window+prev (4 * 2^wb), head (2^(ml+8)), pending (2^(ml+8)), state ~7KB
    deflate_mem_ = (size_t{4} << wb) + (size_t{1} << (ml + 9)) + 7 * 1024;
    init_ok_ = deflateInit2(&strm_, opt.level, Z_DEFLATED, wb + 16, ml, opt.strategy) == Z_OK;
  }

  /// Estimated memory held by the compressor (bytes) including the output buffer.
  size_t MemoryUsage() const { return out_buffer_.capacity() + (init_ok_ ? deflate_mem_ : 0); }

  ~FileWriterDeflate() override {
    FileWriterDeflate::Close();
    if (init_ok_) deflateEnd(&strm_);
  }

  Status Open(const std::string& filename, const bool truncate, const size_t limit) override {
    if (!init_ok_) return Status::Corruption("Error creating deflate stream");

    if (!create_dir(dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }

    if (const auto status = file_->Open(filename, truncate, limit); !status) {
      return status;
    }

    deflateReset(&strm_);
    frame_in_ = 0;
    out_pos_ = 0;
    config_file_limit_size_ = limit;
    return Status::OK();
  }

  Status Write(const void* data, const size_t length) override {
    // Zlib/LZ4 APIs take 32-bit sizes; reject absurdly large single writes instead of truncating.
    if (length > (size_t{1} << 30)) return Status::InvalidArgument("write too large", std::to_string(length));
    if (file_->TellP() + deflateBound(&strm_, frame_in_ + length) + kSlack > config_file_limit_size_) {
      return Status::Full();
    }

    const bool end = frame_in_ + length >= config_max_frame_in_;
    if (length == 0 && !end) return Status::OK();

    if (const auto status = Compress(data, length, end ? Z_FINISH : Z_NO_FLUSH); !status) {
      return status;
    }
    frame_in_ = end ? 0 : frame_in_ + length;
    return Status::OK();
  }

  Status Flush() override {
    if (frame_in_ > 0) {
      if (const auto status = Compress(nullptr, 0, Z_FINISH); !status) {
        return status;
      }
      frame_in_ = 0;
    }

    return file_->Flush();
  }

  Status Close() override {
    auto f_result = Flush();
    auto c_result = file_->Close();

    return std::move(f_result.ok() ? c_result : f_result);
  }

  size_t TellP() override { return file_->TellP(); }

 private:
  static constexpr size_t kSlack = 32;

  Status Compress(const void* data, const size_t length, const int flush) {
    strm_.next_in = static_cast<Bytef*>(const_cast<void*>(data));
    strm_.avail_in = static_cast<uInt>(length);
    while (true) {
      strm_.next_out = out_buffer_.data() + out_pos_;
      strm_.avail_out = static_cast<uInt>(out_buffer_.size() - out_pos_);
      const int ret = deflate(&strm_, flush);
      if (ret == Z_STREAM_ERROR) return Status::Corruption("deflate stream error");
      out_pos_ = out_buffer_.size() - strm_.avail_out;

      const bool done = (flush == Z_FINISH) ? (ret == Z_STREAM_END) : (strm_.avail_in == 0 && strm_.avail_out > 0);
      if (out_pos_ == out_buffer_.size() || (flush == Z_FINISH && done)) {
        if (out_pos_ > 0) {
          if (const auto status = file_->Write(out_buffer_.data(), out_pos_); !status) {
            return status;
          }
          out_pos_ = 0;
        }
      }
      if (done) break;
    }

    if (flush == Z_FINISH) {
      deflateReset(&strm_);  // start the next gzip member, keeps allocated memory
    }
    return Status::OK();
  }

  size_t config_file_limit_size_;
  const size_t config_max_frame_in_;

  std::unique_ptr<FileWriterBase> file_;
  z_stream strm_{};
  bool init_ok_ = false;
  size_t deflate_mem_ = 0;
  size_t frame_in_{0};
  size_t out_pos_{0};
  std::vector<uint8_t> out_buffer_;
};

}  // namespace ulog::file
