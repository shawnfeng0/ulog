#include "ulog/file/file_writer_lz4.h"

#include <lz4.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "framed_compress_writer_base.h"

namespace ulog::file {

struct FileWriterLz4::Impl final : public detail::FramedCompressWriterBase<FileWriterLz4::Impl> {
  // Frame header: magic, FLG (v01, linked blocks, no checksums), BD (64KB max block), HC. Constant, precomputed.
  static constexpr uint8_t kFrameHeader[7] = {0x04, 0x22, 0x4d, 0x18, 0x40, 0x40, 0xc0};
  static constexpr size_t kEndMarkSize = 4u;
  static constexpr size_t kSlack = 16u;
  static constexpr size_t kMaxWrite = size_t{1} << 30;

  static size_t Clamp(const size_t v, const size_t lo, const size_t hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
  }

  static void PutLe32(uint8_t* dst, const uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v);
    dst[1] = static_cast<uint8_t>(v >> 8);
    dst[2] = static_cast<uint8_t>(v >> 16);
    dst[3] = static_cast<uint8_t>(v >> 24);
  }

  Impl(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
      : FramedCompressWriterBase(std::move(file_writer), opt.max_frame_in),
        block_size_(Clamp(opt.block_size, 512u, 64u << 10)),
        history_size_(opt.history_size > (64u << 10) ? (64u << 10) : opt.history_size),
        acceleration_(opt.acceleration < 1 ? 1 : opt.acceleration) {
    stream_ = LZ4_createStream();
    in_.resize(block_size_);
    const size_t min_out =
        sizeof(kFrameHeader) + 4u + static_cast<size_t>(LZ4_compressBound(static_cast<int>(block_size_))) + kEndMarkSize;
    const size_t req_out = std::min<size_t>(opt.out_buffer_size, 64u << 20);
    out_.resize(std::max(req_out, min_out));
    hist_.resize(history_size_);
  }

  ~Impl() {
    CloseIfOpen();
    if (stream_ != nullptr) {
      LZ4_freeStream(stream_);
      stream_ = nullptr;
    }
  }

  size_t MemoryUsage() const {
    return (stream_ != nullptr ? sizeof(LZ4_stream_t) : 0u) + in_.capacity() + out_.capacity() + hist_.capacity();
  }

  bool IsCodecInitialized() const noexcept { return stream_ != nullptr; }
  const char* CodecInitError() const noexcept { return "Error creating lz4 stream"; }

  Status ResetCodec() {
    pending_ = 0u;
    out_pos_ = 0u;
    frame_open_ = false;
    return Status::OK();
  }

  size_t MaxWriteChunk() const noexcept { return kMaxWrite; }
  size_t BudgetBasePos() const { return file_->TellP(); }
  bool HasOpenFrame() const noexcept { return pending_ > 0u || frame_open_; }

  size_t WorstCaseAdditionalBytes(const size_t new_input_len) const noexcept {
    if (file_limit_size_ == kNoLimit) return 0u;
    if (new_input_len > kMaxWrite - pending_) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t total = pending_ + new_input_len;
    if (total > static_cast<size_t>(INT_MAX)) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t blocks = total / block_size_ + 1u;
    const int bound = LZ4_compressBound(static_cast<int>(total));
    if (bound <= 0) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t per_block = 32u * blocks;
    const size_t fixed = out_pos_ + sizeof(kFrameHeader) + kEndMarkSize + kSlack;
    const size_t ub = static_cast<size_t>(bound);
    if (ub > std::numeric_limits<size_t>::max() - fixed ||
        per_block > std::numeric_limits<size_t>::max() - fixed - ub) {
      return std::numeric_limits<size_t>::max();
    }
    return fixed + ub + per_block;
  }

  Status CompressChunk(const void* data, size_t length) {
    auto p = static_cast<const uint8_t*>(data);
    while (length > 0u) {
      const size_t n = std::min(length, block_size_ - pending_);
      std::memcpy(in_.data() + pending_, p, n);
      pending_ += n;
      p += n;
      length -= n;
      if (pending_ == block_size_) {
        if (const Status status = CompressBlock(); !status) {
          return status;
        }
      }
    }
    return Status::OK();
  }

  Status EndFrame() {
    if (pending_ > 0u) {
      if (const Status status = CompressBlock(); !status) {
        return status;
      }
    }
    return CloseOpenFrame();
  }

 private:
  Status FlushOut() {
    if (out_pos_ == 0u) return Status::OK();
    if (const Status status = WriteToFile(out_.data(), out_pos_); !status) {
      return status;
    }
    out_pos_ = 0u;
    return Status::OK();
  }

  Status BeginFrame() {
    if (out_.size() - out_pos_ < sizeof(kFrameHeader)) {
      if (const Status status = FlushOut(); !status) return status;
    }
    std::memcpy(out_.data() + out_pos_, kFrameHeader, sizeof(kFrameHeader));
    out_pos_ += sizeof(kFrameHeader);
    LZ4_resetStream_fast(stream_);
    frame_open_ = true;
    frame_in_ = 0u;
    return Status::OK();
  }

  Status CloseOpenFrame() {
    if (!frame_open_) return FlushOut();
    if (out_.size() - out_pos_ < kEndMarkSize) {
      if (const Status status = FlushOut(); !status) return status;
    }
    PutLe32(out_.data() + out_pos_, 0u);
    out_pos_ += kEndMarkSize;
    frame_open_ = false;
    return FlushOut();
  }

  Status CompressBlock() {
    if (!frame_open_) {
      if (const Status status = BeginFrame(); !status) return status;
    }

    const size_t max_block_out = 4u + static_cast<size_t>(LZ4_compressBound(static_cast<int>(pending_)));
    if (out_.size() - out_pos_ < max_block_out) {
      if (const Status status = FlushOut(); !status) return status;
    }

    int r = 0;
    if (history_size_ == 0u) {
      LZ4_resetStream_fast(stream_);
      r = LZ4_compress_fast_continue(stream_, reinterpret_cast<const char*>(in_.data()),
                                     reinterpret_cast<char*>(out_.data() + out_pos_ + 4u),
                                     static_cast<int>(pending_),
                                     static_cast<int>(out_.size() - out_pos_ - 4u), acceleration_);
    } else {
      r = LZ4_compress_fast_continue(stream_, reinterpret_cast<const char*>(in_.data()),
                                     reinterpret_cast<char*>(out_.data() + out_pos_ + 4u),
                                     static_cast<int>(pending_),
                                     static_cast<int>(out_.size() - out_pos_ - 4u), acceleration_);
      if (r > 0) {
        // Keep the tail in a stable buffer: `in_` is overwritten by the next block.
        LZ4_saveDict(stream_, reinterpret_cast<char*>(hist_.data()), static_cast<int>(history_size_));
      }
    }
    if (r <= 0) {
      MarkFaulted();
      return Status::Corruption("lz4 compress error");
    }

    PutLe32(out_.data() + out_pos_, static_cast<uint32_t>(r));
    out_pos_ += 4u + static_cast<size_t>(r);

    frame_in_ += pending_;
    pending_ = 0u;
    if (frame_in_ >= max_frame_in_) {
      return CloseOpenFrame();
    }
    return Status::OK();
  }

  const size_t block_size_;
  const size_t history_size_;
  const int acceleration_;
  LZ4_stream_t* stream_{nullptr};
  std::vector<uint8_t> in_, out_, hist_;
  size_t pending_{0u};
  size_t out_pos_{0u};
  bool frame_open_{false};
};

FileWriterLz4::FileWriterLz4(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
    : impl_(std::make_unique<Impl>(std::move(file_writer), opt)) {}

FileWriterLz4::~FileWriterLz4() = default;

size_t FileWriterLz4::MemoryUsage() const { return impl_->MemoryUsage(); }

Status FileWriterLz4::Open(const std::string& filename, const bool truncate, const size_t limit) {
  return impl_->Open(filename, truncate, limit);
}

Status FileWriterLz4::Write(const void* data, const size_t length) {
  return impl_->Write(data, length);
}

Status FileWriterLz4::Flush() { return impl_->Flush(); }

Status FileWriterLz4::Close() { return impl_->Close(); }

size_t FileWriterLz4::TellP() { return impl_->TellP(); }

}  // namespace ulog::file
