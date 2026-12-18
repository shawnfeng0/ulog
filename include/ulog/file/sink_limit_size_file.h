//
// Created by fs on 2020-05-25.
//

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "ulog/file/file_writer_base.h"
#include "ulog/file/sink_base.h"
#include "ulog/result.h"

namespace ulog::file {

class SinkLimitSizeFile final : public SinkBase {
 public:
  /**
   * Create and open a single size-capped file sink (without rotation).
   */
  static Result<std::unique_ptr<SinkLimitSizeFile>> Create(std::unique_ptr<FileWriterBase> writer,
                                                           std::string filename,
                                                           const std::size_t file_size) {
    if (!writer) {
      return Status::InvalidArgument("Null file writer");
    }
    if (filename.empty()) {
      return Status::InvalidArgument("Empty filename");
    }
    if (file_size == 0u) {
      return Status::InvalidArgument("file_size must be > 0");
    }
    if (const Status status = writer->Open(filename, true, file_size); !status) {
      return status;
    }
    return std::unique_ptr<SinkLimitSizeFile>(
        new SinkLimitSizeFile(std::move(writer), std::move(filename), file_size));
  }

  Status SinkIt(const void* data, const size_t len) override {
    if (len == 0u) {
      return Status::OK();
    }
    if (!data) {
      return Status::InvalidArgument("Null data pointer");
    }
    return writer_->Write(data, len);
  }

  [[nodiscard]] Status Flush() override { return writer_->Flush(); }

 private:
  SinkLimitSizeFile(std::unique_ptr<FileWriterBase> writer, std::string filename, const std::size_t file_size)
      : file_size_(file_size), writer_(std::move(writer)), filename_(std::move(filename)) {}

  const std::size_t file_size_;
  std::unique_ptr<FileWriterBase> writer_;
  std::string filename_;
};

}  // namespace ulog::file
