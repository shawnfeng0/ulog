#pragma once

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__cpp_exceptions)
#  include <exception>
#endif
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if !defined(__cpp_exceptions)
#  if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Wunused-parameter"
#  elif defined(__GNUC__)
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wunused-parameter"
#  endif
#endif
#include <zeroring/core/notifier.h>
#include <zeroring/core/types.h>
#include <zeroring/mpsc_ring.h>
#if !defined(__cpp_exceptions)
#  if defined(__clang__)
#    pragma clang diagnostic pop
#  elif defined(__GNUC__)
#    pragma GCC diagnostic pop
#  endif
#endif

#include "ulog/error_handler.h"
#include "ulog/file/sink_base.h"
#include "ulog/logger.h"
#include "ulog/platform.h"
#include "ulog/result.h"
#include "ulog/status.h"

namespace ulog {

enum class OverflowPolicy {
  kDrop,
  kBlock,
};

struct DeferredOptions {
  size_t ring_capacity = 256u * 1024u;
  size_t num_shards = 0u;
  size_t notify_watermark_bytes = 0u;
  std::chrono::milliseconds max_flush_period{1000};
  OverflowPolicy overflow_policy = OverflowPolicy::kDrop;
  std::chrono::milliseconds block_timeout{50};
  OutputCallback output_cb = TextBackend::default_output;
  void* user_data = nullptr;
  FlushCallback flush_cb = nullptr;
  ErrorHandler error_handler = nullptr;
};

namespace detail {

template <typename OptionsT, typename = void>
struct DeferredHasCapacityBytes : std::false_type {};
template <typename OptionsT>
struct DeferredHasCapacityBytes<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().capacity_bytes)>>
    : std::true_type {};

template <typename OptionsT, typename = void>
struct DeferredHasShardCapacity : std::false_type {};
template <typename OptionsT>
struct DeferredHasShardCapacity<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().shard_capacity)>>
    : std::true_type {};

template <typename OptionsT, typename = void>
struct DeferredHasNumShards : std::false_type {};
template <typename OptionsT>
struct DeferredHasNumShards<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().num_shards)>>
    : std::true_type {};

template <typename OptionsT, typename = void>
struct DeferredHasEnableShrinkOnCommit : std::false_type {};
template <typename OptionsT>
struct DeferredHasEnableShrinkOnCommit<
    OptionsT, std::void_t<decltype(std::declval<OptionsT&>().enable_shrink_on_commit)>> : std::true_type {};

template <typename Queue>
Result<std::shared_ptr<Queue>> CreateDeferredRingWithOptions(const DeferredOptions& def_opt) {
  typename Queue::Options opt{};
  if constexpr (DeferredHasCapacityBytes<typename Queue::Options>::value) {
    opt.capacity_bytes = def_opt.ring_capacity;
  } else if constexpr (DeferredHasShardCapacity<typename Queue::Options>::value) {
    opt.shard_capacity = def_opt.ring_capacity;
  } else {
    opt.capacity = def_opt.ring_capacity;
  }
  if constexpr (DeferredHasNumShards<typename Queue::Options>::value) {
    opt.num_shards = def_opt.num_shards;
  }
  if constexpr (DeferredHasEnableShrinkOnCommit<typename Queue::Options>::value) {
    // Frame total_bytes is slightly pessimistic only for non-trivial alignment padding (<64B).
    opt.enable_shrink_on_commit = true;
  }
  opt.notify_watermark_bytes = def_opt.notify_watermark_bytes;

  std::shared_ptr<Queue> ring;
#if defined(__cpp_exceptions)
  try {
    ring = Queue::Create(opt);
  } catch (const std::exception& e) {
    return Status::InvalidArgument("Failed to create deferred queue", e.what());
  }
#else
  ring = Queue::Create(opt);
#endif
  if (!ring) {
    return Status::Corruption("Queue::Create returned null");
  }
  return ring;
}

enum class DeferredFrameKind : uint8_t {
  kFormatted = 1,
  kRawBytes = 2,
};

struct DeferredFrameHeader {
  uint32_t total_bytes = 0u;
  uint8_t kind = 0u;
  uint8_t reserved[3]{};
};
static_assert(sizeof(DeferredFrameHeader) == 8u);

constexpr uint32_t kDeferredNullCStringLen = std::numeric_limits<uint32_t>::max();

template <typename RawArg>
struct IsCharArray : std::false_type {};

template <size_t N>
struct IsCharArray<char[N]> : std::true_type {};

template <size_t N>
struct IsCharArray<const char[N]> : std::true_type {};

template <typename T>
struct TrivialArgHolder {
  alignas(T) unsigned char storage[sizeof(T)];
  T& get() noexcept { return *std::launder(reinterpret_cast<T*>(storage)); }
};

template <typename T>
struct NonTrivialArgHolder {
  T* ptr = nullptr;
  NonTrivialArgHolder() noexcept = default;
  NonTrivialArgHolder(const NonTrivialArgHolder&) = delete;
  NonTrivialArgHolder& operator=(const NonTrivialArgHolder&) = delete;
  ~NonTrivialArgHolder() {
    if (ptr != nullptr) {
      ptr->~T();
      ptr = nullptr;
    }
  }
  T& get() noexcept { return *ptr; }
};

struct StringViewArgHolder {
  std::string_view sv;
  std::string_view& get() noexcept { return sv; }
};

template <typename Arg, typename Enable = void>
struct DeferredArgCodec {
  using Decayed = std::decay_t<Arg>;
  static_assert(std::is_trivially_copyable_v<Decayed> || std::is_constructible_v<Decayed, Arg&&>,
                "DeferredBackend requires arguments to be copyable or movable into the ring buffer");

  static constexpr bool kIsTrivial = std::is_trivially_copyable_v<Decayed>;

  static size_t EncodedSize(const Arg&) noexcept {
    if constexpr (kIsTrivial) {
      return sizeof(Decayed);
    } else {
      static_assert(alignof(Decayed) <= 64u, "DeferredBackend argument alignment exceeds 64 bytes");
      return 1u + (alignof(Decayed) - 1u) + sizeof(Decayed);
    }
  }

  static void Encode(uint8_t*& cur, Arg&& val) {
    if constexpr (kIsTrivial) {
      std::memcpy(cur, std::addressof(val), sizeof(Decayed));
      cur += sizeof(Decayed);
    } else {
      constexpr size_t kAlign = alignof(Decayed);
      const uintptr_t after_pad = reinterpret_cast<uintptr_t>(cur + 1u);
      const size_t mask = kAlign - 1u;
      const uintptr_t aligned = (after_pad + mask) & ~uintptr_t(mask);
      *cur = static_cast<uint8_t>(aligned - after_pad);
      ::new (reinterpret_cast<void*>(aligned)) Decayed(std::forward<Arg>(val));
      cur = reinterpret_cast<uint8_t*>(aligned + sizeof(Decayed));
    }
  }

  static void DestroyRaw(uint8_t* raw_start) noexcept {
    if constexpr (!kIsTrivial) {
      const uint8_t pad = *raw_start;
      auto* obj = std::launder(reinterpret_cast<Decayed*>(raw_start + 1u + pad));
      obj->~Decayed();
    } else {
      (void)raw_start;
    }
  }

  using Holder = std::conditional_t<kIsTrivial, TrivialArgHolder<Decayed>, NonTrivialArgHolder<Decayed>>;

  static bool Decode(const uint8_t*& cur, const uint8_t* end, Holder& out) noexcept {
    if constexpr (kIsTrivial) {
      if (static_cast<size_t>(end - cur) < sizeof(Decayed)) return false;
      std::memcpy(out.storage, cur, sizeof(Decayed));
      cur += sizeof(Decayed);
      return true;
    } else {
      if (cur >= end) return false;
      const uint8_t pad = *cur++;
      const size_t need = static_cast<size_t>(pad) + sizeof(Decayed);
      if (static_cast<size_t>(end - cur) < need) return false;
      const uintptr_t addr = reinterpret_cast<uintptr_t>(cur + pad);
      if ((addr % alignof(Decayed)) != 0u) return false;
      out.ptr = std::launder(reinterpret_cast<Decayed*>(addr));
      cur += need;
      return true;
    }
  }
};

// Category 1: fixed-size char arrays (must check BEFORE decay turns array into pointer)
template <typename Arg>
struct DeferredArgCodec<Arg, std::enable_if_t<IsCharArray<std::remove_reference_t<Arg>>::value>> {
  static constexpr size_t kArrN = std::extent_v<std::remove_reference_t<Arg>>;

  static size_t BoundedLen(const char* arr) noexcept {
    size_t len = 0u;
    while (len < kArrN && arr[len] != '\0') {
      ++len;
    }
    return len;
  }

  static size_t EncodedSize(const char (&arr)[kArrN]) noexcept {
    return sizeof(uint32_t) + BoundedLen(arr);
  }

  static void Encode(uint8_t*& cur, const char (&arr)[kArrN]) noexcept {
    const size_t len = BoundedLen(arr);
    const uint32_t ulen = len >= kDeferredNullCStringLen ? (kDeferredNullCStringLen - 1u) : static_cast<uint32_t>(len);
    std::memcpy(cur, &ulen, sizeof(ulen));
    cur += sizeof(ulen);
    if (ulen > 0u) {
      std::memcpy(cur, arr, ulen);
      cur += ulen;
    }
  }

  static void DestroyRaw(uint8_t*) noexcept {}

  using Holder = StringViewArgHolder;

  static bool Decode(const uint8_t*& cur, const uint8_t* end, Holder& out) noexcept {
    if (static_cast<size_t>(end - cur) < sizeof(uint32_t)) return false;
    uint32_t len = 0u;
    std::memcpy(&len, cur, sizeof(len));
    cur += sizeof(len);
    if (static_cast<size_t>(end - cur) < len) return false;
    out.sv = std::string_view(reinterpret_cast<const char*>(cur), len);
    cur += len;
    return true;
  }
};

// Category 2: C-string pointers (const char* / char*)
template <typename Arg>
struct DeferredArgCodec<
    Arg, std::enable_if_t<!IsCharArray<std::remove_reference_t<Arg>>::value &&
                          (std::is_same_v<std::decay_t<Arg>, const char*> ||
                           std::is_same_v<std::decay_t<Arg>, char*>)>> {
  static size_t EncodedSize(const char* s) noexcept {
    if (!s) return sizeof(uint32_t);
    const size_t len = std::strlen(s);
    const size_t clamped = len >= kDeferredNullCStringLen ? (kDeferredNullCStringLen - 1u) : len;
    return sizeof(uint32_t) + clamped;
  }

  static void Encode(uint8_t*& cur, const char* s) noexcept {
    if (!s) {
      const uint32_t null_len = kDeferredNullCStringLen;
      std::memcpy(cur, &null_len, sizeof(null_len));
      cur += sizeof(null_len);
      return;
    }
    const size_t len = std::strlen(s);
    const uint32_t ulen = len >= kDeferredNullCStringLen ? (kDeferredNullCStringLen - 1u) : static_cast<uint32_t>(len);
    std::memcpy(cur, &ulen, sizeof(ulen));
    cur += sizeof(ulen);
    if (ulen > 0u) {
      std::memcpy(cur, s, ulen);
      cur += ulen;
    }
  }

  static void DestroyRaw(uint8_t*) noexcept {}

  using Holder = StringViewArgHolder;

  static bool Decode(const uint8_t*& cur, const uint8_t* end, Holder& out) noexcept {
    if (static_cast<size_t>(end - cur) < sizeof(uint32_t)) return false;
    uint32_t len = 0u;
    std::memcpy(&len, cur, sizeof(len));
    cur += sizeof(len);
    if (len == kDeferredNullCStringLen) {
      out.sv = std::string_view("(null)");
      return true;
    }
    if (static_cast<size_t>(end - cur) < len) return false;
    out.sv = std::string_view(reinterpret_cast<const char*>(cur), len);
    cur += len;
    return true;
  }
};

// Category 3: std::string / std::string_view
template <typename Arg>
struct DeferredArgCodec<
    Arg, std::enable_if_t<std::is_same_v<std::decay_t<Arg>, std::string> ||
                          std::is_same_v<std::decay_t<Arg>, std::string_view>>> {
  static size_t EncodedSize(const std::decay_t<Arg>& val) noexcept {
    const std::string_view sv(val);
    const size_t clamped = sv.size() >= kDeferredNullCStringLen ? (kDeferredNullCStringLen - 1u) : sv.size();
    return sizeof(uint32_t) + clamped;
  }

  static void Encode(uint8_t*& cur, const std::decay_t<Arg>& val) noexcept {
    const std::string_view sv(val);
    const uint32_t ulen =
        sv.size() >= kDeferredNullCStringLen ? (kDeferredNullCStringLen - 1u) : static_cast<uint32_t>(sv.size());
    std::memcpy(cur, &ulen, sizeof(ulen));
    cur += sizeof(ulen);
    if (ulen > 0u) {
      std::memcpy(cur, sv.data(), ulen);
      cur += ulen;
    }
  }

  static void DestroyRaw(uint8_t*) noexcept {}

  using Holder = StringViewArgHolder;

  static bool Decode(const uint8_t*& cur, const uint8_t* end, Holder& out) noexcept {
    if (static_cast<size_t>(end - cur) < sizeof(uint32_t)) return false;
    uint32_t len = 0u;
    std::memcpy(&len, cur, sizeof(len));
    cur += sizeof(len);
    if (static_cast<size_t>(end - cur) < len) return false;
    out.sv = std::string_view(reinterpret_cast<const char*>(cur), len);
    cur += len;
    return true;
  }
};

inline size_t EncodedArgsSizeSum() noexcept { return 0u; }

template <typename First, typename... Rest>
inline size_t EncodedArgsSizeSum(const First& first, const Rest&... rest) noexcept {
  return DeferredArgCodec<First>::EncodedSize(first) + EncodedArgsSizeSum(rest...);
}

inline void EncodeArgsInOrder(uint8_t*&) noexcept {}

template <typename First, typename... Rest>
inline void EncodeArgsInOrder(uint8_t*& cur, First&& first, Rest&&... rest) {
  uint8_t* arg_start = cur;
  DeferredArgCodec<First>::Encode(cur, std::forward<First>(first));
  if constexpr (sizeof...(Rest) > 0u) {
    struct RollbackGuard {
      uint8_t* start;
      bool armed;
      ~RollbackGuard() {
        if (armed) {
          DeferredArgCodec<First>::DestroyRaw(start);
        }
      }
    } guard{arg_start, true};
    EncodeArgsInOrder(cur, std::forward<Rest>(rest)...);
    guard.armed = false;
  }
}

template <size_t Index, typename FirstCodec, typename... RestCodecs, typename HoldersTuple>
inline bool DecodeWithCodecs(const uint8_t*& cur, const uint8_t* end, HoldersTuple& holders) noexcept {
  if (!FirstCodec::Decode(cur, end, std::get<Index>(holders))) {
    return false;
  }
  if constexpr (sizeof...(RestCodecs) > 0u) {
    return DecodeWithCodecs<Index + 1u, RestCodecs...>(cur, end, holders);
  } else {
    return true;
  }
}

}  // namespace detail

template <typename Queue = zeroring::MpscRing<std::byte>>
class DeferredBackend {
 public:
  static Result<DeferredBackend> Create(const DeferredOptions& opt) {
    if (opt.ring_capacity == 0u) {
      return Status::InvalidArgument("ring_capacity must be > 0");
    }
    if (opt.max_flush_period <= std::chrono::milliseconds::zero()) {
      return Status::InvalidArgument("max_flush_period must be > 0");
    }
    auto ring_res = detail::CreateDeferredRingWithOptions<Queue>(opt);
    if (!ring_res.ok()) {
      return ring_res.status();
    }
    std::vector<std::unique_ptr<file::SinkBase>> empty_sinks;
    auto state = std::unique_ptr<State>(new State(std::move(ring_res).value(), opt, std::move(empty_sinks)));
    return DeferredBackend(std::move(state));
  }

  static Result<DeferredBackend> Create(const DeferredOptions& opt,
                                        std::vector<std::unique_ptr<file::SinkBase>> sinks) {
    if (opt.ring_capacity == 0u) {
      return Status::InvalidArgument("ring_capacity must be > 0");
    }
    if (opt.max_flush_period <= std::chrono::milliseconds::zero()) {
      return Status::InvalidArgument("max_flush_period must be > 0");
    }
    if (sinks.empty()) {
      return Status::InvalidArgument("At least one downstream sink is required");
    }
    for (const auto& s : sinks) {
      if (!s) {
        return Status::InvalidArgument("Null downstream sink");
      }
    }
    auto ring_res = detail::CreateDeferredRingWithOptions<Queue>(opt);
    if (!ring_res.ok()) {
      return ring_res.status();
    }
    auto state = std::unique_ptr<State>(new State(std::move(ring_res).value(), opt, std::move(sinks)));
    return DeferredBackend(std::move(state));
  }

  template <typename... Sinks,
            typename = std::enable_if_t<
                (sizeof...(Sinks) >= 1u) &&
                (std::is_convertible_v<Sinks&&, std::unique_ptr<file::SinkBase>> && ...)>>
  static Result<DeferredBackend> Create(const DeferredOptions& opt, Sinks&&... sinks) {
    std::vector<std::unique_ptr<file::SinkBase>> list;
    list.reserve(sizeof...(Sinks));
    (list.emplace_back(std::forward<Sinks>(sinks)), ...);
    return Create(opt, std::move(list));
  }

  DeferredBackend(DeferredBackend&&) noexcept = default;
  DeferredBackend& operator=(DeferredBackend&&) noexcept = default;
  DeferredBackend(const DeferredBackend&) = delete;
  DeferredBackend& operator=(const DeferredBackend&) = delete;
  ~DeferredBackend() = default;

  void set_user_data(void* user_data) noexcept {
    if (!state_) return;
    std::lock_guard<std::mutex> lk(state_->cb_mtx);
    state_->user_data = user_data;
  }

  [[nodiscard]] void* user_data() const noexcept {
    if (!state_) return nullptr;
    std::lock_guard<std::mutex> lk(state_->cb_mtx);
    return state_->user_data;
  }

  void set_output_callback(OutputCallback cb) noexcept {
    if (!state_) return;
    {
      std::lock_guard<std::mutex> lk(state_->cb_mtx);
      state_->output_cb = cb;
      state_->ready.store(state_->has_sinks || cb != nullptr, std::memory_order_release);
    }
  }

  void set_output_callback(OutputCallback cb, void* user_data) noexcept {
    if (!state_) return;
    {
      std::lock_guard<std::mutex> lk(state_->cb_mtx);
      state_->output_cb = cb;
      state_->user_data = user_data;
      state_->ready.store(state_->has_sinks || cb != nullptr, std::memory_order_release);
    }
  }

  void set_flush_callback(FlushCallback cb) noexcept {
    if (!state_) return;
    std::lock_guard<std::mutex> lk(state_->cb_mtx);
    state_->flush_cb = cb;
  }

  // Retained for BasicLogger backend concept compatibility (Stage 2 writes directly to its ring).
  void set_reserve_writer(ReserveWriter) noexcept {}
  void set_reserve_writer(ReserveWriter, void*) noexcept {}

  [[nodiscard]] bool is_ready() const noexcept {
    return state_ && state_->ready.load(std::memory_order_acquire) &&
           !state_->all_sinks_exhausted.load(std::memory_order_acquire);
  }

  [[nodiscard]] uint64_t dropped_count() const noexcept {
    return state_ ? state_->dropped_count.load(std::memory_order_relaxed) : 0u;
  }

  [[nodiscard]] bool IsExhausted() const noexcept {
    return state_ && state_->all_sinks_exhausted.load(std::memory_order_acquire);
  }

  void flush() const noexcept { (void)Flush(); }

  [[nodiscard]] Status Flush() const {
    if (!state_) return Status::IOError("DeferredBackend moved from");
    const uint64_t target = state_->flush_req_seq.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    state_->ring->notify_consumers();
    (void)state_->ring->flush();
    std::unique_lock<std::mutex> lk(state_->flush_mtx);
    state_->flush_cv.wait(lk, [&] {
      return state_->flush_done_seq.load(std::memory_order_acquire) >= target ||
             state_->exited.load(std::memory_order_acquire);
    });
    return state_->last_flush_status;
  }

  int emit_raw(const void* data, size_t len) noexcept {
    if (!data || len == 0u || !is_ready() || state_->ring->is_closed()) {
      return 0;
    }
    const size_t total = sizeof(detail::DeferredFrameHeader) + sizeof(uint32_t) + len;
    if (len >= detail::kDeferredNullCStringLen || total > std::numeric_limits<uint32_t>::max()) {
      state_->dropped_count.fetch_add(1u, std::memory_order_relaxed);
      return 0;
    }

    auto res = ReserveFrame(total);
    if (!res) {
      state_->dropped_count.fetch_add(1u, std::memory_order_relaxed);
      return 0;
    }

    auto* dst = reinterpret_cast<uint8_t*>(res.raw_bytes().data);
    detail::DeferredFrameHeader hdr{};
    hdr.total_bytes = static_cast<uint32_t>(total);
    hdr.kind = static_cast<uint8_t>(detail::DeferredFrameKind::kRawBytes);
    std::memcpy(dst, &hdr, sizeof(hdr));
    dst += sizeof(hdr);

    const uint32_t ulen = static_cast<uint32_t>(len);
    std::memcpy(dst, &ulen, sizeof(ulen));
    dst += sizeof(ulen);
    std::memcpy(dst, data, len);

    res.commit(total);
    return len > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(len);
  }

  template <typename... Args>
  void log(const CallSite& site, const RecordMeta& meta, detail::format_string<Args...>, Args&&... args) {
    if (!is_ready() || state_->ring->is_closed()) return;

    const size_t fmt_len = site.fmt.size();
    const size_t payload_args_max = detail::EncodedArgsSizeSum(args...);
    const size_t header_part = sizeof(detail::DeferredFrameHeader) + sizeof(DecodeFn) + sizeof(RecordMeta) +
                               sizeof(const char*) * 2u + sizeof(uint32_t) * 2u + fmt_len;

    if (fmt_len >= detail::kDeferredNullCStringLen ||
        payload_args_max > std::numeric_limits<uint32_t>::max() - header_part) {
      state_->dropped_count.fetch_add(1u, std::memory_order_relaxed);
      return;
    }
    const size_t max_total = header_part + payload_args_max;

    auto res = ReserveFrame(max_total);
    if (!res) {
      state_->dropped_count.fetch_add(1u, std::memory_order_relaxed);
      return;
    }

    uint8_t* const base = reinterpret_cast<uint8_t*>(res.raw_bytes().data);
    uint8_t* cur = base + sizeof(detail::DeferredFrameHeader);

    const DecodeFn decode_fn = &DecodeAndRender<Args...>;
    std::memcpy(cur, &decode_fn, sizeof(decode_fn));
    cur += sizeof(decode_fn);

    static_assert(std::is_trivially_copyable_v<RecordMeta>);
    std::memcpy(cur, &meta, sizeof(meta));
    cur += sizeof(meta);

    const char* safe_file = site.file ? site.file : "";
    const char* safe_func = site.func ? site.func : "";
    std::memcpy(cur, &safe_file, sizeof(safe_file));
    cur += sizeof(safe_file);
    std::memcpy(cur, &safe_func, sizeof(safe_func));
    cur += sizeof(safe_func);

    const uint32_t line = site.line;
    const uint32_t ufmt_len = static_cast<uint32_t>(fmt_len);
    std::memcpy(cur, &line, sizeof(line));
    cur += sizeof(line);
    std::memcpy(cur, &ufmt_len, sizeof(ufmt_len));
    cur += sizeof(ufmt_len);
    if (ufmt_len > 0u) {
      std::memcpy(cur, site.fmt.data(), ufmt_len);
      cur += ufmt_len;
    }

#if defined(__cpp_exceptions)
    try {
      detail::EncodeArgsInOrder(cur, std::forward<Args>(args)...);
    } catch (...) {
      res.cancel();
      throw;
    }
#else
    detail::EncodeArgsInOrder(cur, std::forward<Args>(args)...);
#endif

    const size_t actual_total = static_cast<size_t>(cur - base);
    detail::DeferredFrameHeader hdr{};
    hdr.total_bytes = static_cast<uint32_t>(actual_total);
    hdr.kind = static_cast<uint8_t>(detail::DeferredFrameKind::kFormatted);
    std::memcpy(base, &hdr, sizeof(hdr));

    res.commit(actual_total);
  }

 private:
  struct State;
  using DecodeFn = void (*)(const uint8_t* payload, const uint8_t* end, State& state, bool render);

  template <typename... Args>
  static void DecodeAndRender(const uint8_t* cur, const uint8_t* end, State& state, bool render) {
    const size_t fixed_len =
        sizeof(DecodeFn) + sizeof(RecordMeta) + sizeof(const char*) * 2u + sizeof(uint32_t) * 2u;
    if (static_cast<size_t>(end - cur) < fixed_len) {
      ulog::ReportError(state.error_handler, Status::Corruption("Truncated deferred frame header"));
      return;
    }
    cur += sizeof(DecodeFn);

    RecordMeta meta{};
    std::memcpy(&meta, cur, sizeof(meta));
    cur += sizeof(meta);

    const char* file = "";
    const char* func = "";
    std::memcpy(&file, cur, sizeof(file));
    cur += sizeof(file);
    std::memcpy(&func, cur, sizeof(func));
    cur += sizeof(func);

    uint32_t line = 0u;
    uint32_t fmt_len = 0u;
    std::memcpy(&line, cur, sizeof(line));
    cur += sizeof(line);
    std::memcpy(&fmt_len, cur, sizeof(fmt_len));
    cur += sizeof(fmt_len);

    if (static_cast<size_t>(end - cur) < fmt_len) {
      ulog::ReportError(state.error_handler, Status::Corruption("Truncated deferred format string"));
      return;
    }
    const std::string_view fmt_sv(reinterpret_cast<const char*>(cur), fmt_len);
    cur += fmt_len;

    const CallSite site{file, line, func, fmt_sv};

    std::tuple<typename detail::DeferredArgCodec<Args>::Holder...> holders;
    if constexpr (sizeof...(Args) > 0u) {
      if (!detail::DecodeWithCodecs<0u, detail::DeferredArgCodec<Args>...>(cur, end, holders)) {
        ulog::ReportError(state.error_handler, Status::Corruption("Truncated deferred frame arguments"));
        return;
      }
    }

    if (!render) {
      return;
    }

    state.render_buf.clear();
#if defined(__cpp_exceptions)
    try {
      std::apply(
          [&](auto&... hs) { detail::append_formatted_record(state.render_buf, site, meta, hs.get()...); },
          holders);
    } catch (const std::exception& e) {
      ulog::ReportError(state.error_handler, Status::Corruption("Deferred format failed", e.what()));
      return;
    }
#else
    std::apply(
        [&](auto&... hs) { detail::append_formatted_record(state.render_buf, site, meta, hs.get()...); },
        holders);
#endif
    if (!state.render_buf.empty()) {
      state.EmitBytes(state.render_buf.data(), state.render_buf.size());
    }
  }

  static constexpr bool kIsSpsc = std::is_same_v<typename Queue::Options, zeroring::SpscOptions>;
  static constexpr bool kIsSharded = std::is_same_v<typename Queue::Options, zeroring::ShardedMpscOptions>;

  struct State {
    State(std::shared_ptr<Queue> r, const DeferredOptions& opt, std::vector<std::unique_ptr<file::SinkBase>> in_sinks)
        : ring(std::move(r)),
          has_sinks(!in_sinks.empty()),
          overflow_policy(opt.overflow_policy),
          block_timeout(opt.block_timeout),
          max_flush_period(opt.max_flush_period),
          error_handler(opt.error_handler),
          output_cb(opt.output_cb),
          user_data(opt.user_data),
          flush_cb(opt.flush_cb),
          ready(has_sinks || opt.output_cb != nullptr) {
      render_buf.reserve(512u);
      if constexpr (kIsSpsc) {
        spsc_producer.emplace(*ring);
      }
      ring->set_notify_hooks(notify_binding.hooks());
      for (auto& s : in_sinks) {
        sinks.emplace_back(std::move(s));
      }

      worker = std::make_unique<std::thread>([this] { RunConsumer(); });
    }

    ~State() {
      ring->close();
      (void)ring->flush(std::chrono::seconds(5));
      should_exit.store(true, std::memory_order_release);
      ring->notify_consumers();
      if (worker && worker->joinable()) {
        worker->join();
      }
    }

    void VerifySpscSingleProducerThread() const noexcept {
#ifndef NDEBUG
      if constexpr (kIsSpsc) {
        const int64_t tid = ulog::platform::get_tid();
        int64_t expected = std::numeric_limits<int64_t>::min();
        if (!spsc_owner_tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
          assert(expected == tid && "DeferredBackend<SpscRing> logged from multiple threads");
        }
      }
#endif
    }

    void EmitBytes(const void* data, size_t len) {
      if (len == 0u) return;
      if (has_sinks) {
        if (const Status st = SinkAll(data, len); !st) {
          ulog::ReportError(error_handler, st);
        }
        return;
      }
      OutputCallback cb = nullptr;
      void* ud = nullptr;
      {
        std::lock_guard<std::mutex> lk(cb_mtx);
        cb = output_cb;
        ud = user_data;
      }
      if (cb) {
        (void)cb(ud, data, len);
      }
    }

    Status SinkAll(const void* data, size_t len) {
      Status result = Status::OK();
      for (auto it = sinks.begin(); it != sinks.end();) {
        if (const Status st = (*it)->SinkIt(data, len); !st) {
          if (st.IsFull()) {
            if (const Status fst = (*it)->Flush(); !fst) {
              ulog::ReportError(error_handler, fst);
            }
            it = sinks.erase(it);
            continue;
          }
          if (result.ok()) result = st;
        }
        ++it;
      }
      if (sinks.empty() && !all_sinks_exhausted.exchange(true, std::memory_order_acq_rel)) {
        ulog::ReportError(error_handler, Status::Full("All downstream sinks exhausted"));
      }
      return result;
    }

    Status FlushDownstream() {
      if (has_sinks) {
        Status result = Status::OK();
        for (auto& s : sinks) {
          if (const Status st = s->Flush(); !st) {
            result = st;
          }
        }
        return result;
      }
      FlushCallback fcb = nullptr;
      void* ud = nullptr;
      {
        std::lock_guard<std::mutex> lk(cb_mtx);
        fcb = flush_cb;
        ud = user_data;
      }
      if (fcb) {
        fcb(ud);
      }
      return Status::OK();
    }

    bool DrainChunk(const uint8_t* ptr, size_t sz) {
      bool any = false;
      size_t off = 0u;
      while (off + sizeof(detail::DeferredFrameHeader) <= sz) {
        detail::DeferredFrameHeader hdr{};
        std::memcpy(&hdr, ptr + off, sizeof(hdr));
        if (hdr.total_bytes < sizeof(detail::DeferredFrameHeader) || off + hdr.total_bytes > sz) {
          ulog::ReportError(error_handler, Status::Corruption("Invalid deferred frame size"));
          break;
        }

        const uint8_t* frame_begin = ptr + off;
        const uint8_t* frame_end = frame_begin + hdr.total_bytes;
        const bool render = !has_sinks || !all_sinks_exhausted.load(std::memory_order_acquire);

        if (hdr.kind == static_cast<uint8_t>(detail::DeferredFrameKind::kFormatted)) {
          const uint8_t* payload = frame_begin + sizeof(detail::DeferredFrameHeader);
          if (static_cast<size_t>(frame_end - payload) >= sizeof(DecodeFn)) {
            DecodeFn fn = nullptr;
            std::memcpy(&fn, payload, sizeof(fn));
            if (fn) {
              fn(payload, frame_end, *this, render);
              any = true;
            }
          }
        } else if (hdr.kind == static_cast<uint8_t>(detail::DeferredFrameKind::kRawBytes)) {
          const uint8_t* payload = frame_begin + sizeof(detail::DeferredFrameHeader);
          if (static_cast<size_t>(frame_end - payload) >= sizeof(uint32_t)) {
            uint32_t rlen = 0u;
            std::memcpy(&rlen, payload, sizeof(rlen));
            payload += sizeof(rlen);
            if (static_cast<size_t>(frame_end - payload) >= rlen) {
              if (render && rlen > 0u) {
                EmitBytes(payload, rlen);
              }
              any = true;
            }
          }
        }
        off += hdr.total_bytes;
      }
      return any;
    }

    template <typename Batch>
    bool DrainBatch(Batch& batch) {
      bool any = false;
      while (const auto chunk = batch.next()) {
        if (chunk.size > 0u) {
          any |= DrainChunk(reinterpret_cast<const uint8_t*>(chunk.data), chunk.size);
        }
      }
      batch.release();
      return any;
    }

    void RunConsumer() {
#if defined(__cpp_exceptions)
      try {
#endif
        auto last_flush_time = std::chrono::steady_clock::now();
        bool need_wait_flush = false;
        uint64_t handled_flush_seq = 0u;
        typename Queue::Consumer reader(ring);

        auto wake_pred = [&]() noexcept {
          return flush_req_seq.load(std::memory_order_acquire) > handled_flush_seq ||
                 should_exit.load(std::memory_order_acquire);
        };

        while (!should_exit.load(std::memory_order_acquire)) {
          bool flush_now = false;
          uint64_t flushed_seq = 0u;
          bool wrote_any = false;

          if (flush_req_seq.load(std::memory_order_acquire) > handled_flush_seq) {
            flush_now = true;
            flushed_seq = flush_req_seq.load(std::memory_order_acquire);
            handled_flush_seq = flushed_seq;
            while (auto batch = reader.try_read()) {
              wrote_any |= DrainBatch(batch);
            }
          } else {
            const auto wait_time =
                need_wait_flush ? std::chrono::duration_cast<std::chrono::nanoseconds>(max_flush_period)
                                : std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::hours(24));
            if (auto batch = reader.pop_batch_for(wait_time, wake_pred)) {
              wrote_any |= DrainBatch(batch);
            }
            if (flush_req_seq.load(std::memory_order_acquire) > handled_flush_seq) {
              flush_now = true;
              flushed_seq = flush_req_seq.load(std::memory_order_acquire);
              handled_flush_seq = flushed_seq;
              while (auto batch = reader.try_read()) {
                wrote_any |= DrainBatch(batch);
              }
            }
          }

          if (wrote_any) {
            need_wait_flush = true;
          }

          const auto cur_time = std::chrono::steady_clock::now();
          if (flush_now || (need_wait_flush && cur_time - last_flush_time >= max_flush_period)) {
            last_flush_time = cur_time;
            Status fst = FlushDownstream();
            if (!fst) {
              ulog::ReportError(error_handler, fst);
            } else {
              need_wait_flush = false;
            }
            if (flush_now) {
              std::lock_guard<std::mutex> lk(flush_mtx);
              last_flush_status = std::move(fst);
            }
          }

          if (flush_now) {
            {
              std::lock_guard<std::mutex> lk(flush_mtx);
              if (flushed_seq > flush_done_seq.load(std::memory_order_relaxed)) {
                flush_done_seq.store(flushed_seq, std::memory_order_release);
              }
            }
            flush_cv.notify_all();
          }
        }

        while (auto batch = reader.try_read()) {
          (void)DrainBatch(batch);
        }
        if (const Status fst = FlushDownstream(); !fst) {
          ulog::ReportError(error_handler, fst);
        }
#if defined(__cpp_exceptions)
      } catch (const std::exception& e) {
        const Status err = Status::IOError("Deferred consumer thread exception", e.what());
        ulog::ReportError(error_handler, err);
        std::lock_guard<std::mutex> lk(flush_mtx);
        last_flush_status = err;
      } catch (...) {
        const Status err = Status::IOError("Deferred consumer thread unknown exception");
        ulog::ReportError(error_handler, err);
        std::lock_guard<std::mutex> lk(flush_mtx);
        last_flush_status = err;
      }
#endif
      {
        std::lock_guard<std::mutex> lk(flush_mtx);
        exited.store(true, std::memory_order_release);
      }
      flush_cv.notify_all();
    }

    // Must outlive ring (declared first, destroyed last).
    zeroring::RingNotifyBinding notify_binding;
    std::shared_ptr<Queue> ring;
    std::optional<typename Queue::Producer> spsc_producer;
    const bool has_sinks;
    const OverflowPolicy overflow_policy;
    const std::chrono::milliseconds block_timeout;
    const std::chrono::milliseconds max_flush_period;
    ErrorHandler error_handler;

    std::list<std::unique_ptr<file::SinkBase>> sinks;
    std::string render_buf;

    mutable std::mutex cb_mtx;
    OutputCallback output_cb;
    void* user_data;
    FlushCallback flush_cb;
    std::atomic<bool> ready;

    std::atomic<uint64_t> dropped_count{0u};
    std::atomic<bool> all_sinks_exhausted{false};
#ifndef NDEBUG
    mutable std::atomic<int64_t> spsc_owner_tid{std::numeric_limits<int64_t>::min()};
#endif

    std::atomic<bool> should_exit{false};
    std::atomic<uint64_t> flush_req_seq{0u};
    std::atomic<uint64_t> flush_done_seq{0u};
    std::atomic<bool> exited{false};
    Status last_flush_status;
    std::mutex flush_mtx;
    std::condition_variable flush_cv;
    std::unique_ptr<std::thread> worker;
  };

  explicit DeferredBackend(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}

  auto ReserveFrame(size_t bytes) noexcept {
    if constexpr (kIsSpsc) {
      state_->VerifySpscSingleProducerThread();
      return state_->overflow_policy == OverflowPolicy::kBlock
                 ? state_->spsc_producer->reserve_for(bytes, state_->block_timeout)
                 : state_->spsc_producer->try_reserve(bytes);
    } else if constexpr (kIsSharded) {
      if (state_->overflow_policy == OverflowPolicy::kBlock) {
        const auto deadline = std::chrono::steady_clock::now() + state_->block_timeout;
        while (!state_->ring->is_closed()) {
          typename Queue::Producer prod(*state_->ring);
          if (prod.valid()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
              return prod.try_reserve(bytes);
            }
            const auto rem = deadline - now;
            return prod.reserve_for(bytes, rem);
          }
          if (std::chrono::steady_clock::now() >= deadline) {
            break;
          }
          std::this_thread::yield();
        }
        return typename Queue::Reservation{};
      }
      typename Queue::Producer prod(*state_->ring);
      return prod.try_reserve(bytes);
    } else {
      typename Queue::Producer prod(*state_->ring);
      return state_->overflow_policy == OverflowPolicy::kBlock ? prod.reserve_for(bytes, state_->block_timeout)
                                                               : prod.try_reserve(bytes);
    }
  }

  std::unique_ptr<State> state_;
};

template <typename Queue = zeroring::MpscRing<std::byte>>
using DeferredLogger = BasicLogger<DeferredBackend<Queue>>;

template <typename Queue = zeroring::MpscRing<std::byte>>
Result<std::unique_ptr<DeferredLogger<Queue>>> CreateDeferredLogger(const DeferredOptions& opt) {
  auto be_res = DeferredBackend<Queue>::Create(opt);
  if (!be_res.ok()) {
    return be_res.status();
  }
  return std::make_unique<DeferredLogger<Queue>>(std::move(be_res).value());
}

template <typename Queue = zeroring::MpscRing<std::byte>>
Result<std::unique_ptr<DeferredLogger<Queue>>> CreateDeferredLogger(
    const DeferredOptions& opt, std::vector<std::unique_ptr<file::SinkBase>> sinks) {
  auto be_res = DeferredBackend<Queue>::Create(opt, std::move(sinks));
  if (!be_res.ok()) {
    return be_res.status();
  }
  return std::make_unique<DeferredLogger<Queue>>(std::move(be_res).value());
}

template <typename Queue = zeroring::MpscRing<std::byte>, typename... Sinks,
          typename = std::enable_if_t<
              (sizeof...(Sinks) >= 1u) &&
              (std::is_convertible_v<Sinks&&, std::unique_ptr<file::SinkBase>> && ...)>>
Result<std::unique_ptr<DeferredLogger<Queue>>> CreateDeferredLogger(const DeferredOptions& opt, Sinks&&... sinks) {
  auto be_res = DeferredBackend<Queue>::Create(opt, std::forward<Sinks>(sinks)...);
  if (!be_res.ok()) {
    return be_res.status();
  }
  return std::make_unique<DeferredLogger<Queue>>(std::move(be_res).value());
}

}  // namespace ulog
