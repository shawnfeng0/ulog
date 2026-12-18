//
// Created by fs on 2020-05-26.
//

#pragma once

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#if defined(__cpp_exceptions)
#  include <exception>
#endif
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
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
#include "ulog/platform.h"
#include "ulog/result.h"
#include "ulog/status.h"

namespace ulog::file {

struct AsyncOptions {
  size_t fifo_size = 64 * 1024;
  std::chrono::milliseconds max_flush_period{1000};
  size_t notify_watermark_bytes = 0;
  bool enable_shrink_on_commit = false;
  size_t num_shards = 0;
  ErrorHandler error_handler = nullptr;
};

namespace detail {

template <typename OptionsT, typename = void>
struct HasCapacityBytes : std::false_type {};

template <typename OptionsT>
struct HasCapacityBytes<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().capacity_bytes)>> : std::true_type {};

template <typename OptionsT, typename = void>
struct HasShardCapacity : std::false_type {};

template <typename OptionsT>
struct HasShardCapacity<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().shard_capacity)>> : std::true_type {};

template <typename OptionsT, typename = void>
struct HasEnableShrinkOnCommit : std::false_type {};

template <typename OptionsT>
struct HasEnableShrinkOnCommit<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().enable_shrink_on_commit)>>
    : std::true_type {};

template <typename OptionsT, typename = void>
struct HasNumShards : std::false_type {};

template <typename OptionsT>
struct HasNumShards<OptionsT, std::void_t<decltype(std::declval<OptionsT&>().num_shards)>> : std::true_type {};

template <typename Queue>
Result<std::shared_ptr<Queue>> CreateRingWithOptions(const AsyncOptions& async_opt) {
  typename Queue::Options opt{};
  if constexpr (HasCapacityBytes<typename Queue::Options>::value) {
    opt.capacity_bytes = async_opt.fifo_size;
  } else if constexpr (HasShardCapacity<typename Queue::Options>::value) {
    opt.shard_capacity = async_opt.fifo_size;
  } else {
    opt.capacity = async_opt.fifo_size;
  }
  if constexpr (HasEnableShrinkOnCommit<typename Queue::Options>::value) {
    opt.enable_shrink_on_commit = async_opt.enable_shrink_on_commit;
  }
  if constexpr (HasNumShards<typename Queue::Options>::value) {
    opt.num_shards = async_opt.num_shards;
  }
  opt.notify_watermark_bytes = async_opt.notify_watermark_bytes;

  std::shared_ptr<Queue> ring;
#if defined(__cpp_exceptions)
  try {
    ring = Queue::Create(opt);
  } catch (const std::exception& e) {
    return Status::InvalidArgument("Failed to create async queue", e.what());
  }
#else
  ring = Queue::Create(opt);
#endif
  if (!ring) {
    return Status::Corruption("Queue::Create returned null");
  }
  return ring;
}

}  // namespace detail

/**
 * Asynchronous sink wrapper backed by a `zeroring` lock-free ring and a single
 * dedicated background consumer thread.
 *
 * Design boundaries & recommendations:
 *  - All downstream sinks attached to a single `SinkAsyncWrapper` share its
 *    single background flush thread; compose separate `SinkAsyncWrapper`
 *    instances if independent I/O isolation across slow/fast disks is required.
 *  - For high-frequency multi-producer paths or `ShardedMpscRing`, prefer keeping
 *    a long-lived `CreateProducer()` handle per writing thread.
 *  - When `Queue` is `zeroring::SpscRing<std::byte>`, `SinkIt()` reuses a single
 *    long-lived `Producer` member (`cached_out_`) and checks single-thread
 *    affinity in non-NDEBUG builds.
 */
template <typename Queue = zeroring::MpscRing<std::byte>>
class SinkAsyncWrapper final : public SinkBase {
 public:
  static Result<std::unique_ptr<SinkAsyncWrapper>> Create(const AsyncOptions& opt,
                                                          std::vector<std::unique_ptr<SinkBase>> sinks) {
    if (opt.fifo_size == 0u) {
      return Status::InvalidArgument("fifo_size must be > 0");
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

    auto ring_res = detail::CreateRingWithOptions<Queue>(opt);
    if (!ring_res.ok()) {
      return ring_res.status();
    }

    return std::unique_ptr<SinkAsyncWrapper>(
        new SinkAsyncWrapper(std::move(ring_res).value(), opt, std::move(sinks)));
  }

  template <typename... Sinks,
            typename = std::enable_if_t<
                (sizeof...(Sinks) >= 1u) &&
                (std::is_convertible_v<Sinks&&, std::unique_ptr<SinkBase>> && ...)>>
  static Result<std::unique_ptr<SinkAsyncWrapper>> Create(const AsyncOptions& opt, Sinks&&... sinks) {
    std::vector<std::unique_ptr<SinkBase>> list;
    list.reserve(sizeof...(Sinks));
    (list.emplace_back(std::forward<Sinks>(sinks)), ...);
    return Create(opt, std::move(list));
  }

  SinkAsyncWrapper(const SinkAsyncWrapper&) = delete;
  SinkAsyncWrapper& operator=(const SinkAsyncWrapper&) = delete;

  ~SinkAsyncWrapper() override {
    umq_->close();
    (void)umq_->flush(std::chrono::seconds(5));
    should_exit_.store(true, std::memory_order_release);
    umq_->notify_consumers();
    if (async_thread_ && async_thread_->joinable()) {
      async_thread_->join();
    }
  }

  [[nodiscard]] bool IsExhausted() const noexcept {
    return all_sinks_exhausted_.load(std::memory_order_acquire);
  }

  Status Flush() override {
    const uint64_t target = flush_req_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    umq_->notify_consumers();
    (void)umq_->flush();
    std::unique_lock<std::mutex> lk(flush_mtx_);
    flush_cv_.wait(lk, [&] {
      return flush_done_seq_.load(std::memory_order_acquire) >= target || exited_.load(std::memory_order_acquire);
    });
    return last_flush_status_;
  }

  typename Queue::Producer CreateProducer() const { return typename Queue::Producer(umq_); }

  Status SinkIt(const void* data, const size_t len, std::chrono::milliseconds timeout) {
    if (len == 0u) return Status::OK();
    if (data == nullptr) return Status::InvalidArgument("Null data");
    if (all_sinks_exhausted_.load(std::memory_order_acquire)) {
      return Status::Full("All downstream sinks exhausted");
    }
    if (umq_->is_closed()) return Status::IOError("Async sink is closed");
    if constexpr (kIsSpsc) {
      VerifySpscSingleProducerThread();
      return spsc_producer_->write_bytes_for(data, len, timeout) ? Status::OK() : Status::Full();
    } else {
      typename Queue::Producer writer(*umq_);
      return writer.write_bytes_for(data, len, timeout) ? Status::OK() : Status::Full();
    }
  }

  Status SinkIt(const void* data, const size_t len) override {
    if (len == 0u) return Status::OK();
    if (data == nullptr) return Status::InvalidArgument("Null data");
    if (all_sinks_exhausted_.load(std::memory_order_acquire)) {
      return Status::Full("All downstream sinks exhausted");
    }
    if (umq_->is_closed()) return Status::IOError("Async sink is closed");
    if constexpr (kIsSpsc) {
      VerifySpscSingleProducerThread();
      return spsc_producer_->try_write_bytes(data, len) ? Status::OK() : Status::Full();
    } else {
      typename Queue::Producer writer(*umq_);
      return writer.try_write_bytes(data, len) ? Status::OK() : Status::Full();
    }
  }

 private:
  static constexpr bool kIsSpsc = std::is_same_v<typename Queue::Options, zeroring::SpscOptions>;

  SinkAsyncWrapper(std::shared_ptr<Queue> ring, const AsyncOptions& opt,
                   std::vector<std::unique_ptr<SinkBase>> sinks)
      : umq_(std::move(ring)), error_handler_(opt.error_handler) {
    if constexpr (kIsSpsc) {
      spsc_producer_.emplace(*umq_);
    }
    // Attach blocking-wait hooks so the consumer parks instead of busy-polling when idle.
    umq_->set_notify_hooks(notify_binding_.hooks());
    for (auto& s : sinks) {
      sinks_.emplace_back(std::move(s));
    }

    const auto max_flush_period = opt.max_flush_period;
    async_thread_ = std::make_unique<std::thread>([max_flush_period, this] {
#if defined(__cpp_exceptions)
      try {
#endif
        auto last_flush_time = std::chrono::steady_clock::now();
        bool need_wait_flush = false;
        uint64_t handled_flush_seq = 0u;
        typename Queue::Consumer reader(umq_);

        auto drain_batch = [&](auto& batch) {
          bool wrote_any = false;
          while (const auto chunk = batch.next()) {
            if (chunk.size > 0u) {
              wrote_any = true;
              if (const auto status = SinkAll(chunk.data, chunk.size); !status) {
                ulog::ReportError(error_handler_, status);
              }
            }
          }
          batch.release();
          return wrote_any;
        };

        auto wake_pred = [&]() noexcept {
          return flush_req_seq_.load(std::memory_order_acquire) > handled_flush_seq ||
                 should_exit_.load(std::memory_order_acquire);
        };

        while (!should_exit_.load(std::memory_order_acquire)) {
          bool flush_now = false;
          uint64_t flushed_seq = 0u;
          bool wrote_any = false;

          if (flush_req_seq_.load(std::memory_order_acquire) > handled_flush_seq) {
            flush_now = true;
            flushed_seq = flush_req_seq_.load(std::memory_order_acquire);
            handled_flush_seq = flushed_seq;
            while (auto batch = reader.try_read()) {
              wrote_any |= drain_batch(batch);
            }
          } else {
            const auto wait_time =
                need_wait_flush ? std::chrono::duration_cast<std::chrono::nanoseconds>(max_flush_period)
                                : std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::hours(24));
            if (auto batch = reader.pop_batch_for(wait_time, wake_pred)) {
              wrote_any |= drain_batch(batch);
            }
            if (flush_req_seq_.load(std::memory_order_acquire) > handled_flush_seq) {
              flush_now = true;
              flushed_seq = flush_req_seq_.load(std::memory_order_acquire);
              handled_flush_seq = flushed_seq;
              while (auto batch = reader.try_read()) {
                wrote_any |= drain_batch(batch);
              }
            }
          }

          if (wrote_any) {
            need_wait_flush = true;
          }

          const auto cur_time = std::chrono::steady_clock::now();
          if (flush_now || (need_wait_flush && cur_time - last_flush_time >= max_flush_period)) {
            last_flush_time = cur_time;  // back off even on error so failing Flush() cannot spin at 100% CPU
            auto status = FlushAllSink();
            if (!status) {
              ulog::ReportError(error_handler_, status);
            } else {
              need_wait_flush = false;
            }
            if (flush_now) {
              std::lock_guard<std::mutex> lk(flush_mtx_);
              last_flush_status_ = std::move(status);
            }
          }

          if (flush_now) {
            {
              std::lock_guard<std::mutex> lk(flush_mtx_);
              if (flushed_seq > flush_done_seq_.load(std::memory_order_relaxed)) {
                flush_done_seq_.store(flushed_seq, std::memory_order_release);
              }
            }
            flush_cv_.notify_all();
          }
        }

        // Final drain and flush on shutdown.
        while (auto batch = reader.try_read()) {
          (void)drain_batch(batch);
        }
        if (const auto status = FlushAllSink(); !status) {
          ulog::ReportError(error_handler_, status);
        }
#if defined(__cpp_exceptions)
      } catch (const std::exception& e) {
        const auto err = Status::IOError("Async sink thread exception", e.what());
        ulog::ReportError(error_handler_, err);
        std::lock_guard<std::mutex> lk(flush_mtx_);
        last_flush_status_ = err;
      } catch (...) {
        const auto err = Status::IOError("Async sink thread unknown exception");
        ulog::ReportError(error_handler_, err);
        std::lock_guard<std::mutex> lk(flush_mtx_);
        last_flush_status_ = err;
      }
#endif
      {
        std::lock_guard<std::mutex> lk(flush_mtx_);
        exited_.store(true, std::memory_order_release);
      }
      flush_cv_.notify_all();
    });
  }

  void VerifySpscSingleProducerThread() const noexcept {
#ifndef NDEBUG
    if constexpr (kIsSpsc) {
      const int64_t tid = ulog::platform::get_tid();
      int64_t expected = std::numeric_limits<int64_t>::min();
      if (!spsc_owner_tid_.compare_exchange_strong(expected, tid, std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
        assert(expected == tid && "SinkAsyncWrapper<SpscRing>::SinkIt called from multiple threads");
      }
    }
#endif
  }

  [[nodiscard]] Status SinkAll(const void* data, const size_t len) {
    Status result = Status::OK();
    for (auto sink = sinks_.begin(); sink != sinks_.end();) {
      if (const auto status = (*sink)->SinkIt(data, len); !status) {
        if (status.IsFull()) {
          if (const auto fst = (*sink)->Flush(); !fst) {
            ulog::ReportError(error_handler_, fst);
          }
          sink = sinks_.erase(sink);
          continue;
        }
        if (result.ok()) result = status;
      }
      ++sink;
    }
    if (sinks_.empty() && !all_sinks_exhausted_.exchange(true, std::memory_order_acq_rel)) {
      ulog::ReportError(error_handler_, Status::Full("All downstream sinks exhausted"));
    }
    return result;
  }

  [[nodiscard]] Status FlushAllSink() {
    Status result = Status::OK();
    for (auto& sink : sinks_) {
      if (const auto status = sink->Flush(); !status) {
        result = status;
      }
    }
    return result;
  }

  // Must outlive umq_ (declared first, destroyed last): the ring keeps a pointer to its hooks.
  zeroring::RingNotifyBinding notify_binding_;
  std::shared_ptr<Queue> umq_;
  std::optional<typename Queue::Producer> spsc_producer_;
  std::list<std::unique_ptr<SinkBase>> sinks_;
  ErrorHandler error_handler_;
  std::atomic<bool> all_sinks_exhausted_{false};
#ifndef NDEBUG
  mutable std::atomic<int64_t> spsc_owner_tid_{std::numeric_limits<int64_t>::min()};
#endif
  std::unique_ptr<std::thread> async_thread_;

  std::atomic_bool should_exit_{false};
  std::atomic<uint64_t> flush_req_seq_{0u};
  std::atomic<uint64_t> flush_done_seq_{0u};
  std::atomic_bool exited_{false};
  Status last_flush_status_;  // guarded by flush_mtx_
  std::mutex flush_mtx_;
  std::condition_variable flush_cv_;
};

}  // namespace ulog::file
