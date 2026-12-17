#pragma once

#include <cassert>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "ulog/status.h"

namespace ulog {

template <typename T>
class [[nodiscard]] Result {
 public:
  Result(Status status)
      : status_(status.ok() ? Status::Corruption("Result requires a value for OK status")
                            : std::move(status)),
        value_(std::nullopt) {}

  template <typename U = T,
            std::enable_if_t<std::is_constructible_v<T, U&&> &&
                                 !std::is_same_v<std::decay_t<U>, Status> &&
                                 !std::is_same_v<std::decay_t<U>, Result>,
                             int> = 0>
  Result(U&& value) : status_(Status::OK()), value_(std::in_place, std::forward<U>(value)) {}

  Result(const Result&) = default;
  Result(Result&&) noexcept(std::is_nothrow_move_constructible_v<T>) = default;
  Result& operator=(const Result&) = default;
  Result& operator=(Result&&) noexcept(std::is_nothrow_move_assignable_v<T> &&
                                       std::is_nothrow_move_constructible_v<T>) = default;
  ~Result() = default;

  [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }

  [[nodiscard]] const Status& status() const noexcept { return status_; }

  T& value() & noexcept {
    assert(ok());
    return *value_;
  }
  const T& value() const& noexcept {
    assert(ok());
    return *value_;
  }
  T&& value() && noexcept {
    assert(ok());
    return std::move(*value_);
  }

  T& operator*() & noexcept { return value(); }
  const T& operator*() const& noexcept { return value(); }
  T&& operator*() && noexcept { return std::move(*this).value(); }

  T* operator->() noexcept {
    assert(ok());
    return std::addressof(*value_);
  }
  const T* operator->() const noexcept {
    assert(ok());
    return std::addressof(*value_);
  }

  template <typename U>
  T value_or(U&& fallback) const& {
    return ok() ? *value_ : static_cast<T>(std::forward<U>(fallback));
  }

  template <typename U>
  T value_or(U&& fallback) && {
    return ok() ? std::move(*value_) : static_cast<T>(std::forward<U>(fallback));
  }

 private:
  Status status_;
  std::optional<T> value_;
};

}  // namespace ulog
