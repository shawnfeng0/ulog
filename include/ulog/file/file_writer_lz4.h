#pragma once
#include <lz4.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "file.h"
#include "file_writer_base.h"

namespace ulog::file {

/**
 * LZ4 compression parameters.
 *
 * The output is a standard LZ4 frame (`lz4 -d` / `lz4cat` can read it) made of *linked* blocks: every block of
 * `block_size` bytes may reference the last `history_size` bytes of the previous blocks. Small linked blocks give much
 * better ratios than independent small blocks while needing far less memory than the 64KB window of liblz4's frame API.
 *
 * Memory = LZ4 stream state (2^LZ4_MEMORY_USAGE, 16KB by default; configure with -DULOG_LZ4_MEMORY_USAGE=10..12 / -DLZ4_MEMORY_USAGE=10..12 for ~1..4KB)
 *          + block_size (input) + out_buffer_size (output, >= frame overhead + compressBound(block_size)) + history_size.
 *
 * Measured on real logs (macOS syslog / Hadoop, heap peak, ratio = original/compressed, 300-600MB/s):
 *
 *   preset     block/history/out   LZ4_MEMORY_USAGE   memory   ratio (syslog / hadoop)
 *   Tiny       2KB/2KB/3KB         12                 ~11KB    3.1 / 4.8
 *   Tiny       2KB/2KB/3KB         14                 ~23KB    3.1 / 4.8
 *   Low        4KB/4KB/8KB         12                 ~20KB    3.6 / 5.5
 *   Low        4KB/4KB/8KB         14                 ~32KB    3.6 / 5.5
 *   Balanced   8KB/8KB/16KB        14                 ~48KB    4.2 / 6.6
 *   High       64KB/64KB/96KB      14                 ~240KB   6.3 / 8.0
 *
 * Below ~12KB LZ4 is the only option; above that gzip (FileWriterDeflate) compresses 30-60% better at 5-10x lower
 * speed.
 */
struct FileWriterLz4Options {
  size_t block_size = 8 * 1024;    // Uncompressed bytes per block, 512..64KB
  size_t history_size = 8 * 1024;  // Bytes of previous data blocks may reference, 0..64KB (0 = independent blocks)
  int acceleration = 1;            // LZ4 fast acceleration factor (1 = default; larger = faster, worse ratio)
  size_t max_frame_in = 1 << 20;   // Frame restarts (history reset) after this many input bytes
  size_t out_buffer_size = 16 * 1024;  // Output staging buffer (flushed to file_ when full or on Flush/EndFrame)

  static FileWriterLz4Options Tiny() { return {2 << 10, 2 << 10, 1, 64 << 10, 3 << 10}; }
  static FileWriterLz4Options Low() { return {4 << 10, 4 << 10, 1, 256 << 10, 8 << 10}; }
  static FileWriterLz4Options Balanced() { return {}; }
  static FileWriterLz4Options High() { return {64 << 10, 64 << 10, 1, 4 << 20, 96 << 10}; }
};

/// Streams data into an LZ4 frame file (`.lz4`), restarting the frame every `max_frame_in` bytes.
class FileWriterLz4 final : public FileWriterBase {
 public:
  using Options = FileWriterLz4Options;

  explicit FileWriterLz4(std::unique_ptr<FileWriterBase>&& file_writer, const Options& opt = Options())
      : config_file_limit_size_(kNoLimit),
        block_size_(Clamp(opt.block_size, 512, 64 << 10)),
        history_size_(opt.history_size > (64 << 10) ? (64 << 10) : opt.history_size),
        acceleration_(opt.acceleration < 1 ? 1 : opt.acceleration),
        config_max_frame_in_(opt.max_frame_in),
        file_(std::move(file_writer)) {
    stream_ = LZ4_createStream();
    in_.resize(block_size_);
    const size_t min_out =
        sizeof(kFrameHeader) + 4 + static_cast<size_t>(LZ4_compressBound(static_cast<int>(block_size_))) + kEndMarkSize;
    const size_t req_out = std::min<size_t>(opt.out_buffer_size, 64u << 20);
    out_.resize(std::max(req_out, min_out));
    hist_.resize(history_size_);
  }

  ~FileWriterLz4() override {
    if (is_open_) {
      (void)FileWriterLz4::Close();
    }
    if (stream_) {
      LZ4_freeStream(stream_);
    }
  }

  /// Memory held by the compressor (bytes): stream state + buffers.
  size_t MemoryUsage() const {
    return (stream_ ? sizeof(LZ4_stream_t) : 0) + in_.capacity() + out_.capacity() + hist_.capacity();
  }

  Status Open(const std::string& filename, const bool truncate, const size_t limit) override {
    if (stream_ == nullptr) return Status::Corruption("Error creating lz4 stream");
    if (is_open_) return Status::Corruption("File already opened!", filename);

    if (!create_dir(dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }

    if (const auto status = file_->Open(filename, truncate, limit); !status) {
      return status;
    }

    pending_ = 0;
    frame_in_ = 0;
    out_pos_ = 0;
    frame_open_ = false;
    config_file_limit_size_ = limit;
    is_open_ = true;
    faulted_ = false;
    return Status::OK();
  }

  Status Write(const void* data, size_t length) override {
    if (!is_open_) return Status::Corruption("Not opened");
    if (faulted_) return Status::IOError("Writer is in faulted state");
    if (length == 0) return Status::OK();
    // Zlib/LZ4 APIs take 32-bit sizes; reject absurdly large single writes instead of truncating.
    if (length > kMaxWrite) return Status::InvalidArgument("write too large", std::to_string(length));

    if (ExceedsLimit(file_->TellP(), WorstCaseSize(length))) {
      if (pending_ > 0 || frame_open_) {
        if (pending_ > 0) {
          if (const auto status = CompressBlock(); !status) return status;
        }
        if (const auto status = EndFrame(); !status) return status;
        if (ExceedsLimit(file_->TellP(), WorstCaseSize(length))) {
          return Status::Full();
        }
      } else {
        return Status::Full();
      }
    }

    auto p = static_cast<const uint8_t*>(data);
    while (length > 0) {
      const size_t n = std::min(length, block_size_ - pending_);
      std::memcpy(in_.data() + pending_, p, n);
      pending_ += n;
      p += n;
      length -= n;
      if (pending_ == block_size_) {
        if (const auto status = CompressBlock(); !status) return status;
      }
    }
    return Status::OK();
  }

  Status Flush() override {
    if (!is_open_) return Status::Corruption("Not opened");
    if (faulted_) return Status::IOError("Writer is in faulted state");

    if (pending_ > 0) {
      if (const auto status = CompressBlock(); !status) return status;
    }
    // End the frame on flush so the file is a complete, decodable stream at any flush point
    if (const auto status = EndFrame(); !status) return status;

    return file_->Flush();
  }

  Status Close() override {
    if (!is_open_) return Status::Corruption("Not opened");

    Status f_result = faulted_ ? Status::OK() : Flush();
    Status c_result = file_->Close();
    is_open_ = false;
    return f_result.ok() ? c_result : f_result;
  }

  size_t TellP() override { return file_->TellP(); }

 private:
  // Frame header: magic, FLG (v01, linked blocks, no checksums), BD (64KB max block), HC. Constant, precomputed.
  static constexpr uint8_t kFrameHeader[7] = {0x04, 0x22, 0x4d, 0x18, 0x40, 0x40, 0xc0};
  static constexpr size_t kEndMarkSize = 4;
  static constexpr size_t kSlack = 16;
  static constexpr size_t kMaxWrite = size_t{1} << 30;

  static size_t Clamp(const size_t v, const size_t lo, const size_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

  bool ExceedsLimit(const size_t base, const size_t need) const {
    return config_file_limit_size_ != kNoLimit &&
           (need > config_file_limit_size_ || base > config_file_limit_size_ - need);
  }

  // Upper bound of what the file could grow by if `length` more bytes were written and the frame was ended.
  size_t WorstCaseSize(const size_t length) const {
    const size_t total = pending_ + length;
    const size_t blocks = total / block_size_ + 1;
    // Per block worst-case overhead: 4B block header + 16B compressBound slack + 11B frame restart (7B hdr + 4B mark).
    const int bound = LZ4_compressBound(static_cast<int>(total));
    if (bound <= 0) return std::numeric_limits<size_t>::max();
    return out_pos_ + sizeof(kFrameHeader) + static_cast<size_t>(bound) + 32 * blocks + kEndMarkSize + kSlack;
  }

  static void PutLe32(uint8_t* dst, const uint32_t v) {
    dst[0] = static_cast<uint8_t>(v);
    dst[1] = static_cast<uint8_t>(v >> 8);
    dst[2] = static_cast<uint8_t>(v >> 16);
    dst[3] = static_cast<uint8_t>(v >> 24);
  }

  Status FlushOut() {
    if (out_pos_ == 0) return Status::OK();
    if (const auto status = file_->Write(out_.data(), out_pos_); !status) {
      faulted_ = true;
      return status;
    }
    out_pos_ = 0;
    return Status::OK();
  }

  Status BeginFrame() {
    if (out_.size() - out_pos_ < sizeof(kFrameHeader)) {
      if (const auto status = FlushOut(); !status) return status;
    }
    std::memcpy(out_.data() + out_pos_, kFrameHeader, sizeof(kFrameHeader));
    out_pos_ += sizeof(kFrameHeader);
    LZ4_resetStream_fast(stream_);
    frame_open_ = true;
    frame_in_ = 0;
    return Status::OK();
  }

  Status EndFrame() {
    if (!frame_open_) return FlushOut();
    if (out_.size() - out_pos_ < kEndMarkSize) {
      if (const auto status = FlushOut(); !status) return status;
    }
    PutLe32(out_.data() + out_pos_, 0);
    out_pos_ += kEndMarkSize;
    frame_open_ = false;
    return FlushOut();
  }

  Status CompressBlock() {
    if (!frame_open_) {
      if (const auto status = BeginFrame(); !status) return status;
    }

    const size_t max_block_out = 4 + static_cast<size_t>(LZ4_compressBound(static_cast<int>(pending_)));
    if (out_.size() - out_pos_ < max_block_out) {
      if (const auto status = FlushOut(); !status) return status;
    }

    int r;
    if (history_size_ == 0) {
      LZ4_resetStream_fast(stream_);
      r = LZ4_compress_fast_continue(stream_, reinterpret_cast<const char*>(in_.data()),
                                     reinterpret_cast<char*>(out_.data() + out_pos_ + 4), static_cast<int>(pending_),
                                     static_cast<int>(out_.size() - out_pos_ - 4), acceleration_);
    } else {
      r = LZ4_compress_fast_continue(stream_, reinterpret_cast<const char*>(in_.data()),
                                     reinterpret_cast<char*>(out_.data() + out_pos_ + 4), static_cast<int>(pending_),
                                     static_cast<int>(out_.size() - out_pos_ - 4), acceleration_);
      if (r > 0) {
        // Keep the tail of the data in a stable buffer: `in_` is overwritten by the next block
        LZ4_saveDict(stream_, reinterpret_cast<char*>(hist_.data()), static_cast<int>(history_size_));
      }
    }
    if (r <= 0) {
      faulted_ = true;
      return Status::Corruption("lz4 compress error");
    }

    PutLe32(out_.data() + out_pos_, static_cast<uint32_t>(r));
    out_pos_ += 4 + static_cast<size_t>(r);

    frame_in_ += pending_;
    pending_ = 0;
    if (frame_in_ >= config_max_frame_in_) return EndFrame();
    return Status::OK();
  }

  size_t config_file_limit_size_;
  const size_t block_size_;
  const size_t history_size_;
  const int acceleration_;
  const size_t config_max_frame_in_;

  std::unique_ptr<FileWriterBase> file_;
  LZ4_stream_t* stream_ = nullptr;
  std::vector<uint8_t> in_, out_, hist_;
  size_t pending_{0};
  size_t frame_in_{0};
  size_t out_pos_{0};
  bool frame_open_ = false;
  bool is_open_ = false;
  bool faulted_ = false;
};

}  // namespace ulog::file
