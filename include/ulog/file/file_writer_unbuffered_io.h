//
// Created by shawn on 25-3-13.
//

#pragma once

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include "file.h"
#include "file_writer_base.h"

namespace ulog::file {

class FileWriterUnbufferedIo final : public FileWriterBase {
public:
  explicit FileWriterUnbufferedIo() : file_limit_size_(kNoLimit) {}
  ~FileWriterUnbufferedIo() override {
    if (fd_ != -1) {
      (void)FileWriterUnbufferedIo::Close();
    }
  }

  Status Open(const std::string &filename, const bool truncate, const size_t limit) override {
    if (fd_ != -1) {
      return Status::Corruption("File already opened!", filename);
    }

    // create containing folder if not exists already.
    if (!create_dir(file::dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }

    int flags = O_WRONLY | O_CREAT | (truncate ? O_TRUNC : O_APPEND);
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    fd_ = open(filename.c_str(), flags, 0644);
    if (fd_ == -1) {
      return Status::IOError("Error opening file", filename);
    }

    const off_t end = lseek(fd_, 0, SEEK_END);
    if (end < 0) {
      ::close(fd_);
      fd_ = -1;
      return Status::IOError("Error seeking file", filename);
    }
    file_write_size_ = static_cast<size_t>(end);
    file_limit_size_ = limit;
    return Status::OK();
  }

  Status Write(const void *data, const size_t length) override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }

    if (file_limit_size_ != kNoLimit &&
        (length > file_limit_size_ || file_write_size_ > file_limit_size_ - length)) {
      return Status::Full();
    }

    // Retry on EINTR and short writes; account for bytes actually written.
    const char *p = static_cast<const char *>(data);
    size_t remaining = length;
    while (remaining > 0) {
      const ssize_t written = ::write(fd_, p, remaining);
      if (written < 0) {
        if (errno == EINTR) continue;
        return Status::IOError("Error writing to file");
      }
      if (written == 0) return Status::IOError("Error writing to file: no progress");
      p += written;
      remaining -= static_cast<size_t>(written);
      file_write_size_ += static_cast<size_t>(written);
    }
    return Status::OK();
  }

  Status Flush() override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }

    while (fsync(fd_) == -1) {
      if (errno == EINTR) continue;
      return Status::IOError("Error flushing file");
    }
    return Status::OK();
  }

  Status Close() override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }

    // The descriptor is released even if close() reports an error (POSIX: do not retry).
    const int rc = ::close(fd_);
    fd_ = -1;
    if (rc == -1) {
      return Status::IOError("Error closing file");
    }

    return Status::OK();
  }

  size_t TellP() override { return file_write_size_; }

private:
  // config
  size_t file_limit_size_;

  int fd_{-1};
  size_t file_write_size_{0};
};
}  // namespace ulog::file
