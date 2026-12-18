#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "ulog/file/file.h"
#include "ulog/file/file_writer_base.h"

namespace ulog::file::detail {

/**
 * Shared CRTP state machine for framed streaming compression writers
 * (Zstd / Deflate / LZ4). Handles open/fault/limit state, frame rollover
 * retry on size limits, Flush(), Close(), and TellP().
 *
 * Concrete Impl destructors must call CloseIfOpen() BEFORE freeing their
 * codec state.
 */
template <typename Derived>
class FramedCompressWriterBase {
 public:
  FramedCompressWriterBase(std::unique_ptr<FileWriterBase> file_writer, size_t max_frame_in)
      : file_(std::move(file_writer)), max_frame_in_(max_frame_in) {}

  Status Open(const std::string& filename, const bool truncate, const size_t limit) {
    if (!file_) {
      return Status::InvalidArgument("Null underlying file writer");
    }
    if (!derived().IsCodecInitialized()) {
      return Status::Corruption(derived().CodecInitError());
    }
    if (is_open_) {
      return Status::Corruption("File already opened!", filename);
    }
    if (!create_dir(dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }
    if (const Status status = file_->Open(filename, truncate, limit); !status) {
      return status;
    }
    if (const Status status = derived().ResetCodec(); !status) {
      (void)file_->Close();
      return status;
    }

    frame_in_ = 0u;
    frame_start_pos_ = file_->TellP();
    file_limit_size_ = limit;
    is_open_ = true;
    faulted_ = false;
    return Status::OK();
  }

  Status Write(const void* data, const size_t length) {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }
    if (faulted_) {
      return Status::IOError("Writer is in faulted state");
    }
    if (length == 0u) {
      return Status::OK();
    }
    if (!data) {
      return Status::InvalidArgument("Null data pointer");
    }
    if (length > derived().MaxWriteChunk()) {
      return Status::InvalidArgument("write too large", std::to_string(length));
    }

    const size_t worst_add = derived().WorstCaseAdditionalBytes(length);
    if (worst_add == std::numeric_limits<size_t>::max() ||
        ExceedsLimit(derived().BudgetBasePos(), worst_add)) {
      if (derived().HasOpenFrame()) {
        if (const Status status = derived().EndFrame(); !status) {
          return status;
        }
        frame_in_ = 0u;
        frame_start_pos_ = file_->TellP();
        const size_t retry_add = derived().WorstCaseAdditionalBytes(length);
        if (retry_add == std::numeric_limits<size_t>::max() ||
            ExceedsLimit(derived().BudgetBasePos(), retry_add)) {
          return Status::Full();
        }
      } else {
        return Status::Full();
      }
    }

    return derived().CompressChunk(data, length);
  }

  Status Flush() {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }
    if (faulted_) {
      return Status::IOError("Writer is in faulted state");
    }

    if (derived().HasOpenFrame()) {
      if (const Status status = derived().EndFrame(); !status) {
        return status;
      }
      frame_in_ = 0u;
      frame_start_pos_ = file_->TellP();
    }

    if (const Status status = file_->Flush(); !status) {
      faulted_ = true;
      return status;
    }
    return Status::OK();
  }

  Status Close() {
    if (!is_open_) {
      return Status::Corruption("Not opened");
    }

    const Status f_result = faulted_ ? Status::OK() : Flush();
    const Status c_result = file_->Close();
    is_open_ = false;
    return f_result.ok() ? c_result : f_result;
  }

  size_t TellP() const { return file_ ? file_->TellP() : 0u; }

 protected:
  ~FramedCompressWriterBase() = default;

  void CloseIfOpen() noexcept {
    if (is_open_) {
      (void)Close();
    }
  }

  bool ExceedsLimit(const size_t base, const size_t need) const noexcept {
    return file_limit_size_ != FileWriterBase::kNoLimit &&
           (need > file_limit_size_ || base > file_limit_size_ - need);
  }

  Status WriteToFile(const void* data, const size_t len) {
    if (len == 0u) {
      return Status::OK();
    }
    if (const Status status = file_->Write(data, len); !status) {
      faulted_ = true;
      return status;
    }
    return Status::OK();
  }

  void MarkFaulted() noexcept { faulted_ = true; }

  std::unique_ptr<FileWriterBase> file_;
  size_t file_limit_size_{FileWriterBase::kNoLimit};
  const size_t max_frame_in_;
  size_t frame_in_{0u};
  size_t frame_start_pos_{0u};
  bool is_open_{false};
  bool faulted_{false};

 private:
  Derived& derived() noexcept { return static_cast<Derived&>(*this); }
  const Derived& derived() const noexcept { return static_cast<const Derived&>(*this); }
};

}  // namespace ulog::file::detail
