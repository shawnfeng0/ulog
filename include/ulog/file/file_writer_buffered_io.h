//
// Created by fs on 2020-05-25.
//

#pragma once

#include "file_writer_posix.h"

namespace ulog::file {

class FileWriterBufferedIo final : public FileWriterPosix {
 public:
  explicit FileWriterBufferedIo(size_t buffer_size = 16 * 1024, bool sync_on_flush = false)
      : FileWriterPosix(FileWriterPosixOptions::Buffered(buffer_size, sync_on_flush)) {}
};

}  // namespace ulog::file
