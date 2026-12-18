//
// Created by fs on 2020-05-25.
//

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "file.h"
#include "file_writer_base.h"
#include "rotation_strategy_incremental.h"
#include "rotation_strategy_rename.h"
#include "sink_base.h"
#include "ulog/result.h"

namespace ulog::file {

enum RotationStrategy {
  kRename = 1,
  kIncrement = 0,
};

struct RotatingOptions {
  std::string filename;
  std::size_t file_size = 1024 * 1024;
  std::size_t max_files = 8;
  bool rotate_on_open = false;
  RotationStrategy rotation_strategy = kRename;
  std::function<std::vector<char>()> cb_file_head = nullptr;
  bool allow_split_oversized = true;
};

class SinkRotatingFile final : public SinkBase {
 public:
  /**
   * Create and open a rotating file sink. Guarantees a valid, open destination
   * file on success.
   */
  static Result<std::unique_ptr<SinkRotatingFile>> Create(std::unique_ptr<FileWriterBase> writer,
                                                          RotatingOptions opt) {
    if (!writer) {
      return Status::InvalidArgument("Null file writer");
    }
    if (opt.filename.empty()) {
      return Status::InvalidArgument("Empty filename");
    }
    if (opt.file_size == 0u) {
      return Status::InvalidArgument("file_size must be > 0");
    }
    if (opt.max_files == 0u) {
      return Status::InvalidArgument("max_files must be > 0");
    }

    auto [basename, ext] = SplitByExtension(opt.filename);
    std::unique_ptr<RotationStrategyBase> rotator;
    if (opt.rotation_strategy == kIncrement) {
      rotator = std::make_unique<RotationStrategyIncremental>(basename, ext, opt.max_files);
    } else {
      rotator = std::make_unique<RotationStrategyRename>(basename, ext, opt.max_files);
    }

    if (!create_dir(dir_name(opt.filename))) {
      return Status::Corruption("Failed to create directory", opt.filename);
    }

    if (opt.rotate_on_open) {
      if (const Status status = rotator->Rotate(); !status) {
        return status;
      }
    }

    if (const Status status = writer->Open(rotator->LatestFilename(), opt.rotate_on_open, opt.file_size); !status) {
      return status;
    }

    const bool had_existing_data = writer->TellP() > 0u;
    if (opt.cb_file_head && !had_existing_data) {
      if (const Status hst = WriteHeaderIfAny(*writer, opt.file_size, opt.cb_file_head); !hst) {
        (void)writer->Close();
        return hst;
      }
    }

    return std::unique_ptr<SinkRotatingFile>(
        new SinkRotatingFile(std::move(writer), std::move(rotator), std::move(opt), had_existing_data));
  }

  Status SinkIt(const void* data, const size_t len) override {
    if (len == 0u) {
      return Status::OK();
    }
    if (!data) {
      return Status::InvalidArgument("Null data pointer");
    }

    Status status = writer_->Write(data, len);
    if (!status.IsFull()) {
      if (status.ok()) {
        current_file_has_data_ = true;
      }
      return status;
    }

    if (current_file_has_data_) {
      if (const Status rot = RotateAndOpenFreshFile(); !rot) {
        return rot;
      }

      status = writer_->Write(data, len);
      if (!status.IsFull()) {
        if (status.ok()) {
          current_file_has_data_ = true;
        }
        return status;
      }
    }

    if (!allow_split_oversized_) {
      return Status::InvalidArgument("Record exceeds file size limit", std::to_string(len));
    }

    const auto* p = static_cast<const uint8_t*>(data);
    size_t remaining = len;
    bool fresh_file_tried_empty = true;
    while (remaining > 0u) {
      const size_t tell = writer_->TellP();
      const size_t raw_avail = (file_size_ > tell) ? (file_size_ - tell) : 0u;
      if (raw_avail == 0u) {
        if (const Status rot = RotateAndOpenFreshFile(); !rot) {
          return rot;
        }
        fresh_file_tried_empty = true;
        continue;
      }

      size_t chunk = std::min(remaining, raw_avail);
      Status wst = writer_->Write(p, chunk);
      while (wst.IsFull() && chunk > 1u) {
        chunk /= 2u;
        wst = writer_->Write(p, chunk);
      }

      if (wst.IsFull()) {
        if (!fresh_file_tried_empty) {
          if (const Status rot = RotateAndOpenFreshFile(); !rot) {
            return rot;
          }
          fresh_file_tried_empty = true;
          continue;
        }
        return Status::InvalidArgument("file_size is too small to store record", std::to_string(file_size_));
      }

      if (!wst) {
        return wst;
      }

      p += chunk;
      remaining -= chunk;
      fresh_file_tried_empty = false;
      current_file_has_data_ = true;
    }
    return Status::OK();
  }

  [[nodiscard]] Status Flush() override { return writer_->Flush(); }

 private:
  SinkRotatingFile(std::unique_ptr<FileWriterBase> writer,
                   std::unique_ptr<RotationStrategyBase> rotator,
                   RotatingOptions opt,
                   const bool current_file_has_data)
      : file_size_(opt.file_size),
        allow_split_oversized_(opt.allow_split_oversized),
        current_file_has_data_(current_file_has_data),
        writer_(std::move(writer)),
        rotator_(std::move(rotator)),
        cb_file_head_(std::move(opt.cb_file_head)) {}

  static Status WriteHeaderIfAny(FileWriterBase& writer,
                                 const std::size_t file_size,
                                 const std::function<std::vector<char>()>& cb_file_head) {
    if (!cb_file_head) {
      return Status::OK();
    }
    const auto head_data = cb_file_head();
    if (head_data.size() >= file_size) {
      return Status::InvalidArgument("File header size must be smaller than file_size",
                                     std::to_string(head_data.size()));
    }
    if (!head_data.empty()) {
      const Status status = writer.Write(head_data.data(), head_data.size());
      if (status.IsFull()) {
        return Status::InvalidArgument("File header does not fit within file_size",
                                       std::to_string(head_data.size()));
      }
      if (!status) {
        return status;
      }
      if (writer.TellP() >= file_size) {
        return Status::InvalidArgument("File header leaves zero capacity for records",
                                       std::to_string(head_data.size()));
      }
    }
    return Status::OK();
  }

  Status RotateAndOpenFreshFile() {
    if (const Status close_status = writer_->Close(); !close_status) {
      return close_status;
    }
    if (const Status rot_status = rotator_->Rotate(); !rot_status) {
      return rot_status;
    }
    if (const Status open_status = writer_->Open(rotator_->LatestFilename(), true, file_size_); !open_status) {
      return open_status;
    }
    if (const Status hst = WriteHeaderIfAny(*writer_, file_size_, cb_file_head_); !hst) {
      return hst;
    }
    current_file_has_data_ = false;
    return Status::OK();
  }

  const std::size_t file_size_;
  const bool allow_split_oversized_;
  bool current_file_has_data_;
  std::unique_ptr<FileWriterBase> writer_;

  std::unique_ptr<RotationStrategyBase> rotator_;
  std::function<std::vector<char>()> cb_file_head_;
};

}  // namespace ulog::file
