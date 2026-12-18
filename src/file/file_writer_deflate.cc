#include "ulog/file/file_writer_deflate.h"

#include <zlib.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "framed_compress_writer_base.h"

static_assert(Z_DEFAULT_STRATEGY == 0, "Z_DEFAULT_STRATEGY must match FileWriterDeflateOptions default 0");

namespace ulog::file {

struct FileWriterDeflate::Impl final : public detail::FramedCompressWriterBase<FileWriterDeflate::Impl> {
  static constexpr size_t kSlack = 32u;
  static constexpr size_t kMaxChunk = size_t{1} << 30;

  Impl(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
      : FramedCompressWriterBase(std::move(file_writer), opt.max_frame_in) {
    const size_t out_sz = opt.out_buffer_size < 64u ? 64u : opt.out_buffer_size;
    out_buffer_.resize(out_sz);
    strm_ = {};
    // windowBits + 16 selects the gzip wrapper. 9 is not supported by every zlib for raw streams; keep >= 9.
    const int wb = opt.window_bits < 9 ? 9 : (opt.window_bits > 15 ? 15 : opt.window_bits);
    const int ml = opt.mem_level < 1 ? 1 : (opt.mem_level > 9 ? 9 : opt.mem_level);
    // zlib has no memory query API; estimate: window+prev (4 * 2^wb), head (2^(ml+8)), pending (2^(ml+8)), state ~7KB.
    deflate_mem_ = (size_t{4} << wb) + (size_t{1} << (ml + 9)) + 7u * 1024u;
    init_ok_ = deflateInit2(&strm_, opt.level, Z_DEFLATED, wb + 16, ml, opt.strategy) == Z_OK;
  }

  ~Impl() {
    CloseIfOpen();
    if (init_ok_) {
      deflateEnd(&strm_);
      init_ok_ = false;
    }
  }

  size_t MemoryUsage() const { return out_buffer_.capacity() + (init_ok_ ? deflate_mem_ : 0u); }

  bool IsCodecInitialized() const noexcept { return init_ok_; }
  const char* CodecInitError() const noexcept { return "Error creating deflate stream"; }

  Status ResetCodec() {
    if (deflateReset(&strm_) != Z_OK) {
      return Status::Corruption("Error resetting deflate stream");
    }
    out_pos_ = 0u;
    return Status::OK();
  }

  size_t MaxWriteChunk() const noexcept { return kMaxChunk; }
  size_t BudgetBasePos() const noexcept { return frame_start_pos_; }
  bool HasOpenFrame() const noexcept { return frame_in_ > 0u; }

  size_t WorstCaseAdditionalBytes(const size_t new_input_len) {
    if (file_limit_size_ == kNoLimit) return 0u;
    if (new_input_len > kMaxChunk - frame_in_) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t bound = static_cast<size_t>(deflateBound(&strm_, static_cast<uLong>(frame_in_ + new_input_len)));
    if (bound > std::numeric_limits<size_t>::max() - kSlack) {
      return std::numeric_limits<size_t>::max();
    }
    return bound + kSlack;
  }

  Status CompressChunk(const void* data, const size_t length) {
    const bool end = (length >= max_frame_in_ || frame_in_ >= max_frame_in_ - length);
    const Status status = Compress(data, length, end ? Z_FINISH : Z_NO_FLUSH);
    if (status) {
      if (end) {
        frame_in_ = 0u;
        frame_start_pos_ = file_->TellP();
      } else {
        frame_in_ += length;
      }
    }
    return status;
  }

  Status EndFrame() { return Compress(nullptr, 0u, Z_FINISH); }

 private:
  Status Compress(const void* data, const size_t length, const int flush) {
    strm_.next_in = static_cast<Bytef*>(const_cast<void*>(data));
    strm_.avail_in = static_cast<uInt>(length);
    while (true) {
      const size_t prev_out = out_pos_;
      strm_.next_out = out_buffer_.data() + out_pos_;
      strm_.avail_out = static_cast<uInt>(out_buffer_.size() - out_pos_);
      const int ret = deflate(&strm_, flush);
      if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
        MarkFaulted();
        return Status::Corruption("deflate error", std::to_string(ret));
      }
      out_pos_ = out_buffer_.size() - strm_.avail_out;
      if (ret == Z_BUF_ERROR && out_pos_ == prev_out && out_pos_ < out_buffer_.size()) {
        if (strm_.avail_in == 0u && flush != Z_FINISH) break;
        MarkFaulted();
        return Status::Corruption("deflate stalled");
      }

      const bool done = (flush == Z_FINISH) ? (ret == Z_STREAM_END) : (strm_.avail_in == 0u && strm_.avail_out > 0u);
      if (out_pos_ == out_buffer_.size() || (flush == Z_FINISH && done)) {
        if (out_pos_ > 0u) {
          if (const Status status = WriteToFile(out_buffer_.data(), out_pos_); !status) {
            return status;
          }
          out_pos_ = 0u;
        }
      }
      if (done) break;
    }

    if (flush == Z_FINISH) {
      if (deflateReset(&strm_) != Z_OK) {  // Start the next gzip member, preserving allocated memory.
        MarkFaulted();
        return Status::Corruption("deflate reset error");
      }
    }
    return Status::OK();
  }

  z_stream strm_{};
  bool init_ok_{false};
  size_t deflate_mem_{0u};
  size_t out_pos_{0u};
  std::vector<uint8_t> out_buffer_;
};

FileWriterDeflate::FileWriterDeflate(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
    : impl_(std::make_unique<Impl>(std::move(file_writer), opt)) {}

FileWriterDeflate::~FileWriterDeflate() = default;

size_t FileWriterDeflate::MemoryUsage() const { return impl_->MemoryUsage(); }

Status FileWriterDeflate::Open(const std::string& filename, const bool truncate, const size_t limit) {
  return impl_->Open(filename, truncate, limit);
}

Status FileWriterDeflate::Write(const void* data, const size_t length) {
  return impl_->Write(data, length);
}

Status FileWriterDeflate::Flush() { return impl_->Flush(); }

Status FileWriterDeflate::Close() { return impl_->Close(); }

size_t FileWriterDeflate::TellP() { return impl_->TellP(); }

}  // namespace ulog::file
