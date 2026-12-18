//
// Created by shawnfeng on 25-1-27.
//

#pragma once

#include <cstddef>

#include "ulog/status.h"

namespace ulog::file {

class SinkBase {
 public:
  SinkBase() = default;
  virtual ~SinkBase() = default;

  // Disable copy and assign.
  SinkBase(const SinkBase&) = delete;
  SinkBase& operator=(const SinkBase&) = delete;

  /**
   * Sink data synchronously to the underlying destination.
   * @param data The data to write.
   * @param len The length of the data in bytes.
   * @return Status::OK() on success, Status::Full() when bounded capacity is reached,
   *         or another error Status.
   */
  virtual Status SinkIt(const void* data, size_t len) = 0;

  /**
   * Flush buffered data to the underlying destination.
   * @return Status::OK() on success, or an error Status.
   */
  virtual Status Flush() = 0;
};

}  // namespace ulog::file
