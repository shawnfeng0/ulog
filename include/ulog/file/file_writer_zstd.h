#pragma once
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "file.h"
#include "file_writer_base.h"

namespace ulog::file {

/**
 * Compression parameters. A value of 0 for any `*_log`/`min_match`/`target_length`/`strategy` field means
 * "let zstd choose" for that field, based on `level`.
 *
 * zstd's own level defaults are memory hungry (level 3 -> ~3.6MB: 2MB window, 512KB hash tables). For log text,
 * a small window with a *lazy* strategy (strategy=5 btlazy2, min_match=4 for Min/Low, min_match=5 for Balanced) is
 * much better than a bigger window with a fast strategy at the same memory. Measured on the loghub Android logcat
 * sample (ZSTD_sizeof_CCtx + out buffer: 4KB Min/Low, 16KB Balanced, 32KB High; ratio = original/compressed):
 *
 *   preset     w/h/c      strategy  out    memory   ratio   (old defaults: dfast w16/h14/c14 = 600KB, 9.8; w13/h9/c11 = 95KB, 5.7)
 *   Min        11/9/8     btlazy2   4KB    ~47KB    5.2
 *   Low        13/11/10   btlazy2   4KB    ~97KB    7.7
 *   Balanced   14/11/11   btlazy2   16KB   ~160KB   9.6
 *   High       20/17/17   (L6)      32KB   ~2.5MB   14.6
 *
 * Memory is roughly 30KB fixed + ~6 * 2^window_log + tables (2^hash_log * 4 + 2^chain_log * 4 or * 8 for btlazy2).
 */
struct FileWriterZstdOptions {
  int level = 3;
  int window_log = 14;
  int hash_log = 11;
  int chain_log = 11;
  int search_log = 0;  // 0 = zstd default
  int min_match = 5;
  int target_length = 0;
  int strategy = 5;                  // ZSTD_btlazy2
  size_t max_frame_in = 1 << 20;     // Frame boundary: bounds loss on corruption / recovery granularity
  size_t out_buffer_size = 16 * 1024;

  /// Absolute minimum (~47KB CCtx + 4KB out). Ratio ~5.2.
  static FileWriterZstdOptions Min() { return {3, 11, 9, 8, 0, 4, 0, 5, 64 << 10, 4 << 10}; }
  /// Fits under 100KB. Ratio ~7.7.
  static FileWriterZstdOptions Low() { return {3, 13, 11, 10, 0, 4, 0, 5, 256 << 10, 4 << 10}; }
  /// Default: ~160KB, ratio ~9.6.
  static FileWriterZstdOptions Balanced() { return {}; }
  /// Better ratio, a few MB (level 6, 1MB window).
  static FileWriterZstdOptions High() { return {6, 20, 17, 17, 0, 0, 0, 0, 4 << 20, 32 << 10}; }
};

class FileWriterZstd final : public FileWriterBase {
 public:
  using Options = FileWriterZstdOptions;

  explicit FileWriterZstd(std::unique_ptr<FileWriterBase>&& file_writer, const Options& opt = Options())
      : config_file_limit_size_(kNoLimit), config_zstd_max_frame_in_(opt.max_frame_in), file_(std::move(file_writer)) {
    zstd_out_buffer_.resize(opt.out_buffer_size > 0 ? opt.out_buffer_size : ZSTD_CStreamOutSize());
    out_buffer_ = {zstd_out_buffer_.data(), zstd_out_buffer_.size(), 0};

    zstd_cctx_ = ZSTD_createCCtx();
    if (zstd_cctx_ != nullptr) {
      init_ok_ = true;
      // Set explicit params first, level last-wins semantics do not apply: explicit values override level tables.
      SetParam(ZSTD_c_compressionLevel, opt.level);
      SetParam(ZSTD_c_nbWorkers, 0);  // single thread, no worker pool memory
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

  /// Current memory held by the compression context (bytes), including the output buffer.
  size_t MemoryUsage() const {
    const size_t sz = zstd_cctx_ ? ZSTD_sizeof_CCtx(zstd_cctx_) : 0;
    return (ZSTD_isError(sz) ? 0 : sz) + zstd_out_buffer_.capacity();
  }

  ~FileWriterZstd() override {
    if (is_open_) {
      (void)FileWriterZstd::Close();
    }
    if (zstd_cctx_) {
      ZSTD_freeCCtx(zstd_cctx_);
    }
  }

  Status Open(const std::string& filename, const bool truncate, const size_t limit) override {
    if (!zstd_cctx_ || !init_ok_) {
      return Status::Corruption("Error creating ZSTD context");
    }
    if (is_open_) {
      return Status::Corruption("File already opened!", filename);
    }

    // create containing folder if not exists already.
    if (!create_dir(dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }

    if (const auto status = file_->Open(filename, truncate, limit); !status) {
      return status;
    }

    const size_t reset_rc = ZSTD_CCtx_reset(zstd_cctx_, ZSTD_reset_session_only);
    if (ZSTD_isError(reset_rc)) {
      (void)file_->Close();
      return Status::Corruption(ZSTD_getErrorName(reset_rc));
    }

    out_buffer_.pos = 0;
    zstd_frame_in_ = 0;
    frame_start_pos_ = file_->TellP();
    config_file_limit_size_ = limit;
    is_open_ = true;
    faulted_ = false;
    return Status::OK();
  }

  Status Write(const void* data, const size_t length) override {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }
    if (faulted_) {
      return Status::IOError("Writer is in faulted state");
    }
    if (length == 0) {
      return Status::OK();
    }
    if (length >= ZSTD_MAX_INPUT_SIZE) {
      return Status::InvalidArgument("write too large", std::to_string(length));
    }

    const bool exceeds =
        (length > std::numeric_limits<size_t>::max() - zstd_frame_in_) ||
        ExceedsBound(frame_start_pos_, zstd_frame_in_ + length);
    if (exceeds) {
      if (zstd_frame_in_ > 0) {
        // Close current frame first so already-compressed gains reclaim budget via true file_->TellP().
        if (const auto status = WriteCompressData(nullptr, 0, ZSTD_e_end); !status) {
          return status;
        }
        zstd_frame_in_ = 0;
        frame_start_pos_ = file_->TellP();
        if (ExceedsBound(frame_start_pos_, length)) {
          return Status::Full();
        }
      } else {
        return Status::Full();
      }
    }

    const ZSTD_EndDirective mode =
        (zstd_frame_in_ + length >= config_zstd_max_frame_in_) ? ZSTD_e_end : ZSTD_e_continue;
    auto status = WriteCompressData(data, length, mode);
    if (status) {
      if (mode == ZSTD_e_end) {
        zstd_frame_in_ = 0;
        frame_start_pos_ = file_->TellP();
      } else {
        zstd_frame_in_ += length;
      }
    }
    return status;
  }

  Status Flush() override {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }
    if (faulted_) {
      return Status::IOError("Writer is in faulted state");
    }

    if (zstd_frame_in_ > 0) {
      if (const auto status = WriteCompressData(nullptr, 0, ZSTD_e_end); !status) {
        return status;
      }
      zstd_frame_in_ = 0;
      frame_start_pos_ = file_->TellP();
    }

    return file_->Flush();
  }

  Status Close() override {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }

    Status f_result = faulted_ ? Status::OK() : Flush();
    Status c_result = file_->Close();
    is_open_ = false;
    return f_result.ok() ? c_result : f_result;
  }

  size_t TellP() override { return file_->TellP(); }

 private:
  static constexpr size_t kSlack = 64;

  void SetParam(const ZSTD_cParameter param, const int value) {
    if (ZSTD_isError(ZSTD_CCtx_setParameter(zstd_cctx_, param, value))) {
      init_ok_ = false;
    }
  }

  void SetIfNonZero(const ZSTD_cParameter param, const int value) {
    if (value != 0) SetParam(param, value);
  }

  bool ExceedsLimit(const size_t base, const size_t need) const {
    return config_file_limit_size_ != kNoLimit &&
           (need > config_file_limit_size_ || base > config_file_limit_size_ - need);
  }

  bool ExceedsBound(const size_t base, const size_t input_len) const {
    if (config_file_limit_size_ == kNoLimit) return false;
    if (input_len >= ZSTD_MAX_INPUT_SIZE) return true;
    const size_t bound = ZSTD_compressBound(input_len);
    if (ZSTD_isError(bound) || bound > std::numeric_limits<size_t>::max() - kSlack) {
      return true;
    }
    return ExceedsLimit(base, bound + kSlack);
  }

  /* Compress until the input buffer is empty, each time flushing the output. */
  Status WriteCompressData(const void* data, const size_t length, const ZSTD_EndDirective mode) {
    size_t remaining = 0;
    ZSTD_inBuffer in_buffer = {data, length, 0};
    do {
      remaining = ZSTD_compressStream2(zstd_cctx_, &out_buffer_, &in_buffer, mode);
      if (ZSTD_isError(remaining)) {
        faulted_ = true;
        return Status::Corruption(ZSTD_getErrorName(remaining));
      }

      if (mode == ZSTD_e_end || out_buffer_.size == out_buffer_.pos) {
        if (out_buffer_.pos > 0) {
          if (const auto status = file_->Write(out_buffer_.dst, out_buffer_.pos); !status) {
            faulted_ = true;
            return status;
          }
          out_buffer_.pos = 0;
        }
      }

    } while (remaining != 0 || in_buffer.pos < in_buffer.size);

    return Status::OK();
  }

  // config
  size_t config_file_limit_size_;
  const size_t config_zstd_max_frame_in_;

  std::unique_ptr<FileWriterBase> file_;
  ZSTD_CCtx* zstd_cctx_ = nullptr;
  bool init_ok_{false};
  bool is_open_{false};
  bool faulted_{false};
  size_t zstd_frame_in_{0};
  size_t frame_start_pos_{0};
  std::vector<uint8_t> zstd_out_buffer_;
  ZSTD_outBuffer out_buffer_{};
};

}  // namespace ulog::file
