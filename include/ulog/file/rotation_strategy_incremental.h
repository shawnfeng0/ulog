#pragma once

#include <cstddef>
#include <cstdio>
#include <fstream>
#include <string>
#include <utility>

#include "ulog/file/file.h"
#include "rotation_strategy_base.h"
#include "ulog/status.h"

namespace ulog::file {

class RotationStrategyIncremental final : public RotationStrategyBase {
 public:
  RotationStrategyIncremental(std::string basename, std::string ext, const size_t max_files)
      : basename_(std::move(basename)), ext_(std::move(ext)), max_files_(max_files == 0 ? 1 : max_files) {
    if (const auto status = ReadNumberFile(get_number_filename(), &final_number_); !status.ok()) {
      // Maybe first write
      final_number_ = 0;
    }
  }

  // Example:
  // max_files == 10;
  // final_num == 29 + 1;
  // remove file: log-20.txt
  // remain files: log-21.txt log-22.txt ... log-29.txt
  // Next, call LatestFilename() to get log-30.txt for writing
  Status Rotate() override {
    ++final_number_;

    if (final_number_ >= max_files_) {
      // Clear expired files (including when max_files_ was reduced previously).
      size_t not_exists = 0;
      for (size_t i = final_number_ - max_files_ + 1; i-- > 0;) {
        const std::string filename = get_filename(i);
        if (!path_exists(filename)) {
          if (++not_exists == 2) break;
          continue;
        }
        not_exists = 0;
        std::remove(filename.c_str());
      }
    }
    return WriteNumberFile(get_number_filename(), final_number_);
  }

  std::string LatestFilename() override { return basename_ + "-" + std::to_string(final_number_) + ext_; }

 private:
  [[nodiscard]] std::string get_number_filename() const { return basename_ + ext_ + ".latest"; }
  [[nodiscard]] std::string get_filename(const size_t index) const {
    return basename_ + "-" + std::to_string(index) + ext_;
  }

  static Status ReadNumberFile(const std::string& filename, size_t* const final_number) {
    std::ifstream input_file(filename);
    if (!input_file.is_open()) {
      *final_number = 0;
      return Status::IOError("Failed to open file: " + filename);
    }

    size_t val = 0;
    if (!(input_file >> val)) {
      *final_number = 0;
      return Status::Corruption("Invalid number file", filename);
    }
    *final_number = val;
    return Status::OK();
  }

  // Atomically writes the latest number via a temporary file and rename.
  static Status WriteNumberFile(const std::string& filename, const size_t number) {
    const std::string tmp = filename + ".tmp";
    {
      std::ofstream output_file(tmp, std::ios::binary | std::ios::trunc);
      if (!output_file.is_open()) {
        return Status::IOError("Failed to write number to: " + tmp);
      }
      output_file << number;
      output_file.flush();
      if (!output_file.good()) {
        std::remove(tmp.c_str());
        return Status::IOError("Failed to write number to: " + tmp);
      }
    }
    if (!RenameFile(tmp, filename)) {
      std::remove(tmp.c_str());
      return Status::IOError("Failed to update number file", filename);
    }
    return Status::OK();
  }

  // config
  const std::string basename_;
  const std::string ext_;
  const size_t max_files_;

  size_t final_number_ = 0;
};

}  // namespace ulog::file