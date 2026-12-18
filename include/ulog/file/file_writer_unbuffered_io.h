//
// Created by shawn on 25-3-13.
//

#pragma once

#include "file_writer_posix.h"

namespace ulog::file {

class FileWriterUnbufferedIo final : public FileWriterPosix {
 public:
  explicit FileWriterUnbufferedIo(bool sync_on_flush = false)
      : FileWriterPosix(FileWriterPosixOptions::Unbuffered(sync_on_flush)) {}
};

}  // namespace ulog::file
