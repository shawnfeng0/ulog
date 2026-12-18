#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "file.h"
#include "file_writer_base.h"

namespace ulog::file {

struct FileWriterPosixOptions {
  size_t buffer_size = 16 * 1024;  // 0 = direct ::write(); > 0 = user-space byte buffer
  bool sync_on_flush = false;      // false = flush to OS page cache; true = also ::fsync(fd) on Flush()

  static FileWriterPosixOptions Buffered(size_t buf_size = 16 * 1024, bool sync_on_flush = false) noexcept {
    return {buf_size, sync_on_flush};
  }

  static FileWriterPosixOptions Unbuffered(bool sync_on_flush = false) noexcept {
    return {0u, sync_on_flush};
  }
};

class FileWriterPosix : public FileWriterBase {
 public:
  using Options = FileWriterPosixOptions;

  explicit FileWriterPosix(const Options& opt = Options()) : opt_(opt) {
    if (opt_.buffer_size > 0u) {
      buf_.resize(opt_.buffer_size);
    }
  }

  ~FileWriterPosix() override {
    if (fd_ != -1) {
      (void)FileWriterPosix::Close();
    }
  }

  Status Open(const std::string& filename, const bool truncate, const size_t limit) override {
    if (fd_ != -1) {
      return Status::Corruption("File already opened!", filename);
    }

    if (!create_dir(dir_name(filename))) {
      return Status::Corruption("Error creating directory", filename);
    }

    int flags = O_WRONLY | O_CREAT | (truncate ? O_TRUNC : O_APPEND);
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    fd_ = ::open(filename.c_str(), flags, 0644);
    if (fd_ == -1) {
      return Status::IOError("Error opening file", filename);
    }

    const off_t end = ::lseek(fd_, 0, SEEK_END);
    if (end < 0) {
      ::close(fd_);
      fd_ = -1;
      return Status::IOError("Error seeking file", filename);
    }

    buf_pos_ = 0u;
    file_write_size_ = static_cast<size_t>(end);
    file_limit_size_ = limit;
    return Status::OK();
  }

  Status Write(const void* data, const size_t length) override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }
    if (length == 0u) {
      return Status::OK();
    }
    if (!data) {
      return Status::InvalidArgument("Null data pointer");
    }

    if (file_limit_size_ != kNoLimit &&
        (length > file_limit_size_ || file_write_size_ > file_limit_size_ - length)) {
      return Status::Full();
    }

    if (buf_.empty()) {
      size_t done = 0u;
      const Status st = WriteAllToFd(data, length, &done);
      file_write_size_ += done;
      return st;
    }

    const size_t avail = buf_.size() - buf_pos_;
    if (length <= avail) {
      std::memcpy(buf_.data() + buf_pos_, data, length);
      buf_pos_ += length;
      file_write_size_ += length;
      if (buf_pos_ == buf_.size()) {
        return FlushBuffer();
      }
      return Status::OK();
    }

    if (const Status st = FlushBuffer(); !st) {
      return st;
    }

    if (length >= buf_.size()) {
      size_t done = 0u;
      const Status st = WriteAllToFd(data, length, &done);
      file_write_size_ += done;
      return st;
    }

    std::memcpy(buf_.data(), data, length);
    buf_pos_ = length;
    file_write_size_ += length;
    return Status::OK();
  }

  Status Flush() override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }

    if (const Status st = FlushBuffer(); !st) {
      return st;
    }

    if (opt_.sync_on_flush) {
      while (::fsync(fd_) == -1) {
        if (errno == EINTR) continue;
        return Status::IOError("Error flushing file", std::strerror(errno));
      }
    }
    return Status::OK();
  }

  Status Close() override {
    if (fd_ == -1) {
      return Status::Corruption("Not opened");
    }

    const Status f_status = Flush();
    buf_pos_ = 0u;

    // The descriptor is released even if close() reports an error (POSIX: do not retry).
    const int rc = ::close(fd_);
    fd_ = -1;
    if (!f_status.ok()) {
      return f_status;
    }
    if (rc == -1) {
      return Status::IOError("Error closing file", std::strerror(errno));
    }
    return Status::OK();
  }

  size_t TellP() override { return file_write_size_; }

  [[nodiscard]] const Options& options() const noexcept { return opt_; }
  [[nodiscard]] size_t buffer_size() const noexcept { return opt_.buffer_size; }
  [[nodiscard]] bool sync_on_flush() const noexcept { return opt_.sync_on_flush; }

 private:
  Status WriteAllToFd(const void* data, size_t length, size_t* written_out) {
    *written_out = 0u;
    const char* p = static_cast<const char*>(data);
    size_t remaining = length;
    while (remaining > 0u) {
      const ssize_t n = ::write(fd_, p, remaining);
      if (n < 0) {
        if (errno == EINTR) continue;
        return Status::IOError("Error writing to file", std::strerror(errno));
      }
      if (n == 0) {
        return Status::IOError("Error writing to file: no progress");
      }
      p += n;
      remaining -= static_cast<size_t>(n);
      *written_out += static_cast<size_t>(n);
    }
    return Status::OK();
  }

  Status FlushBuffer() {
    if (buf_pos_ == 0u) {
      return Status::OK();
    }
    size_t written = 0u;
    const Status st = WriteAllToFd(buf_.data(), buf_pos_, &written);
    if (written > 0u) {
      if (written < buf_pos_) {
        std::memmove(buf_.data(), buf_.data() + written, buf_pos_ - written);
      }
      buf_pos_ -= written;
    }
    return st;
  }

  Options opt_{};
  std::vector<uint8_t> buf_;
  size_t buf_pos_{0u};
  size_t file_limit_size_{kNoLimit};
  int fd_{-1};
  size_t file_write_size_{0u};
};

}  // namespace ulog::file
