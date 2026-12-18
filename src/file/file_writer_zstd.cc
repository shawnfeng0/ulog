#include "ulog/file/file_writer_zstd.h"

#include <zstd.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "framed_compress_writer_base.h"

namespace ulog::file {

struct FileWriterZstd::Impl final : public detail::FramedCompressWriterBase<FileWriterZstd::Impl> {
  static constexpr size_t kSlack = 64u;

  Impl(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
      : FramedCompressWriterBase(std::move(file_writer), opt.max_frame_in) {
    out_storage_.resize(opt.out_buffer_size > 0u ? opt.out_buffer_size : ZSTD_CStreamOutSize());
    out_buffer_ = {out_storage_.data(), out_storage_.size(), 0u};

    cctx_ = ZSTD_createCCtx();
    if (cctx_ != nullptr) {
      init_ok_ = true;
      SetParam(ZSTD_c_compressionLevel, opt.level);
      SetParam(ZSTD_c_nbWorkers, 0);
      SetParam(ZSTD_c_checksumFlag, 0);
      SetIfNonZero(ZSTD_c_windowLog, opt.window_log);
      SetIfNonZero(ZSTD_c_chainLog, opt.chain_log);
      SetIfNonZero(ZSTD_c_hashLog, opt.hash_log);
      SetIfNonZero(ZSTD_c_searchLog, opt.search_log);
      SetIfNonZero(ZSTD_c_minMatch, opt.min_match);
      SetIfNonZero(ZSTD_c_targetLength, opt.target_length);
      SetIfNonZero(ZSTD_c_strategy, opt.strategy);
    }
  }

  ~Impl() {
    CloseIfOpen();
    if (cctx_ != nullptr) {
      ZSTD_freeCCtx(cctx_);
      cctx_ = nullptr;
    }
  }

  size_t MemoryUsage() const {
    const size_t sz = cctx_ != nullptr ? ZSTD_sizeof_CCtx(cctx_) : 0u;
    return (ZSTD_isError(sz) ? 0u : sz) + out_storage_.capacity();
  }

  bool IsCodecInitialized() const noexcept { return cctx_ != nullptr && init_ok_; }
  const char* CodecInitError() const noexcept { return "Error creating ZSTD context"; }

  Status ResetCodec() {
    const size_t rc = ZSTD_CCtx_reset(cctx_, ZSTD_reset_session_only);
    if (ZSTD_isError(rc)) {
      return Status::Corruption(ZSTD_getErrorName(rc));
    }
    out_buffer_.pos = 0u;
    return Status::OK();
  }

  size_t MaxWriteChunk() const noexcept { return static_cast<size_t>(ZSTD_MAX_INPUT_SIZE) - 1u; }
  size_t BudgetBasePos() const noexcept { return frame_start_pos_; }
  bool HasOpenFrame() const noexcept { return frame_in_ > 0u; }

  size_t WorstCaseAdditionalBytes(const size_t new_input_len) const noexcept {
    if (file_limit_size_ == kNoLimit) return 0u;
    if (new_input_len > std::numeric_limits<size_t>::max() - frame_in_) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t total_in = frame_in_ + new_input_len;
    if (total_in >= ZSTD_MAX_INPUT_SIZE) {
      return std::numeric_limits<size_t>::max();
    }
    const size_t bound = ZSTD_compressBound(total_in);
    if (ZSTD_isError(bound) || bound > std::numeric_limits<size_t>::max() - kSlack) {
      return std::numeric_limits<size_t>::max();
    }
    return bound + kSlack;
  }

  Status CompressChunk(const void* data, const size_t length) {
    const ZSTD_EndDirective mode =
        (length >= max_frame_in_ || frame_in_ >= max_frame_in_ - length) ? ZSTD_e_end : ZSTD_e_continue;
    const Status status = WriteCompressData(data, length, mode);
    if (status) {
      if (mode == ZSTD_e_end) {
        frame_in_ = 0u;
        frame_start_pos_ = file_->TellP();
      } else {
        frame_in_ += length;
      }
    }
    return status;
  }

  Status EndFrame() { return WriteCompressData(nullptr, 0u, ZSTD_e_end); }

 private:
  void SetParam(const ZSTD_cParameter param, const int value) {
    if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx_, param, value))) {
      init_ok_ = false;
    }
  }

  void SetIfNonZero(const ZSTD_cParameter param, const int value) {
    if (value != 0) SetParam(param, value);
  }

  Status WriteCompressData(const void* data, const size_t length, const ZSTD_EndDirective mode) {
    size_t remaining = 0u;
    ZSTD_inBuffer in_buffer{data, length, 0u};
    do {
      remaining = ZSTD_compressStream2(cctx_, &out_buffer_, &in_buffer, mode);
      if (ZSTD_isError(remaining)) {
        MarkFaulted();
        return Status::Corruption(ZSTD_getErrorName(remaining));
      }
      if (mode == ZSTD_e_end || out_buffer_.size == out_buffer_.pos) {
        if (out_buffer_.pos > 0u) {
          if (const Status status = WriteToFile(out_buffer_.dst, out_buffer_.pos); !status) {
            return status;
          }
          out_buffer_.pos = 0u;
        }
      }
    } while (remaining != 0u || in_buffer.pos < in_buffer.size);
    return Status::OK();
  }

  ZSTD_CCtx* cctx_{nullptr};
  bool init_ok_{false};
  std::vector<uint8_t> out_storage_;
  ZSTD_outBuffer out_buffer_{};
};

FileWriterZstd::FileWriterZstd(std::unique_ptr<FileWriterBase> file_writer, const Options& opt)
    : impl_(std::make_unique<Impl>(std::move(file_writer), opt)) {}

FileWriterZstd::~FileWriterZstd() = default;

size_t FileWriterZstd::MemoryUsage() const { return impl_->MemoryUsage(); }

Status FileWriterZstd::Open(const std::string& filename, const bool truncate, const size_t limit) {
  return impl_->Open(filename, truncate, limit);
}

Status FileWriterZstd::Write(const void* data, const size_t length) {
  return impl_->Write(data, length);
}

Status FileWriterZstd::Flush() { return impl_->Flush(); }

Status FileWriterZstd::Close() { return impl_->Close(); }

size_t FileWriterZstd::TellP() { return impl_->TellP(); }

}  // namespace ulog::file
