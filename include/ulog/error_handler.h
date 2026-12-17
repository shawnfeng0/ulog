#pragma once

#include <cstdio>
#include <functional>
#include <string>

#include "ulog/status.h"

namespace ulog {

using ErrorHandler = std::function<void(const Status&)>;

inline void DefaultErrorHandler(const Status& status) {
  if (!status.ok()) {
    const std::string msg = status.ToString();
    std::fprintf(stderr, "ulog: %s\n", msg.c_str());
  }
}

inline void IgnoreErrorHandler(const Status&) noexcept {}

inline void ReportError(const ErrorHandler& handler, const Status& status) {
  if (status.ok()) {
    return;
  }
  if (handler) {
    handler(status);
  } else {
    DefaultErrorHandler(status);
  }
}

}  // namespace ulog
