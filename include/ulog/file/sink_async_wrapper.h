//
// Created by fs on 2020-05-26.
//

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <exception>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

#include <zeroring/core/notifier.h>
#include <zeroring/mpsc_ring.h>

#include "ulog/error.h"
#include "ulog/file/sink_base.h"
#include "ulog/status.h"

namespace ulog::file {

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

template <typename Queue>
std::shared_ptr<Queue> CreateRingWithCapacity(size_t fifo_size, size_t notify_watermark_bytes) {
  typename Queue::Options opt{};
  if constexpr (HasCapacityBytes<typename Queue::Options>::value) {
    opt.capacity_bytes = fifo_size;
  } else if constexpr (HasShardCapacity<typename Queue::Options>::value) {
    opt.shard_capacity = fifo_size;
  } else {
    opt.capacity = fifo_size;
  }
  if constexpr (HasEnableShrinkOnCommit<typename Queue::Options>::value) {
    opt.enable_shrink_on_commit = false;
  }
  opt.notify_watermark_bytes = notify_watermark_bytes;
  return Queue::Create(opt);
}

}  // namespace detail

template <typename Queue = zeroring::MpscRing<std::byte>>
class SinkAsyncWrapper final : public SinkBase {
 public:
  /**
   * Build a logger that asynchronously outputs data to one or more downstream sinks.
   * @param fifo_size Asynchronous ring buffer size in bytes
   * @param max_flush_period Maximum file flush period (some file systems flush every 60s by default)
   * @param next_sink Downstream sink
   * @param args Additional downstream sinks
   */
  template <typename... Args>
  SinkAsyncWrapper(size_t fifo_size, std::chrono::milliseconds max_flush_period, std::unique_ptr<SinkBase>&& next_sink,
                   Args&&... args)
      : SinkAsyncWrapper(fifo_size, max_flush_period, /*notify_watermark_bytes=*/0u, std::move(next_sink),
                         std::forward<Args>(args)...) {}

  /**
   * Build an asynchronous sink wrapper with an optional consumer wakeup watermark.
   * @param fifo_size Asynchronous ring buffer size in bytes
   * @param max_flush_period Maximum file flush period
   * @param notify_watermark_bytes Consumer wakeup batch threshold in bytes (0 = wake on every write)
   * @param next_sink Downstream sink
   * @param args Additional downstream sinks
   */
  template <typename... Args>
  SinkAsyncWrapper(size_t fifo_size, std::chrono::milliseconds max_flush_period, size_t notify_watermark_bytes,
                   std::unique_ptr<SinkBase>&& next_sink, Args&&... args)
      : umq_(detail::CreateRingWithCapacity<Queue>(fifo_size, notify_watermark_bytes)) {
    // Attach blocking-wait hooks so the consumer parks instead of busy-polling when idle.
    umq_->set_notify_hooks(notify_binding_.hooks());
    sinks_.emplace_back(std::move(next_sink));
    (sinks_.emplace_back(std::forward<Args>(args)), ...);

    auto async_thread_function = [max_flush_period, this] {
      try {
        auto last_flush_time = std::chrono::steady_clock::now();
        bool need_wait_flush = false;
        uint64_t handled_flush_seq = 0u;
        typename Queue::Consumer reader(umq_);

        auto drain_batch = [&](auto& batch) {
          bool wrote_any = false;
          while (const auto chunk = batch.next()) {
            if (chunk.size > 0u) {
              wrote_any = true;
              auto status = SinkAll(chunk.data, chunk.size);
              if (!status) {
                ULOG_ERROR("Failed to sink: %s", status.ToString().c_str());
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
              ULOG_ERROR("Failed to flush file: %s", status.ToString().c_str());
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
        if (auto status = FlushAllSink(); !status) {
          ULOG_ERROR("Failed to flush file on exit: %s", status.ToString().c_str());
        }
      } catch (const std::exception& e) {
        ULOG_ERROR("Async sink thread exception: %s", e.what());
        std::lock_guard<std::mutex> lk(flush_mtx_);
        last_flush_status_ = Status::IOError("Async sink thread exception", e.what());
      } catch (...) {
        ULOG_ERROR("Async sink thread unknown exception");
        std::lock_guard<std::mutex> lk(flush_mtx_);
        last_flush_status_ = Status::IOError("Async sink thread unknown exception");
      }
      {
        std::lock_guard<std::mutex> lk(flush_mtx_);
        exited_.store(true, std::memory_order_release);
      }
      flush_cv_.notify_all();
    };
    async_thread_ = std::make_unique<std::thread>(async_thread_function);
  }

  SinkAsyncWrapper(const SinkAsyncWrapper&) = delete;
  SinkAsyncWrapper& operator=(const SinkAsyncWrapper&) = delete;

  ~SinkAsyncWrapper() override {
    umq_->close();
    (void)umq_->flush(std::chrono::seconds(5));
    should_exit_.store(true, std::memory_order_release);
    umq_->notify_consumers();
    if (async_thread_ && async_thread_->joinable()) async_thread_->join();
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

  Status SinkIt(const void* data, const size_t len, std::chrono::milliseconds timeout) override {
    if (len == 0u) return Status::OK();
    if (data == nullptr) return Status::InvalidArgument("Null data");
    if (umq_->is_closed()) return Status::IOError("Async sink is closed");
    typename Queue::Producer writer(*umq_);
    return writer.write_bytes_for(data, len, timeout) ? Status::OK() : Status::Full();
  }

  Status SinkIt(const void* data, const size_t len) override {
    if (len == 0u) return Status::OK();
    if (data == nullptr) return Status::InvalidArgument("Null data");
    if (umq_->is_closed()) return Status::IOError("Async sink is closed");
    typename Queue::Producer writer(*umq_);
    return writer.try_write_bytes(data, len) ? Status::OK() : Status::Full();
  }

 private:
  [[nodiscard]] Status SinkAll(const void* data, const size_t len) {
    Status result = Status::OK();
    for (auto sink = sinks_.begin(); sink != sinks_.end();) {
      if (const auto status = (*sink)->SinkIt(data, len); !status) {
        if (status.IsFull()) {
          (void)(*sink)->Flush();
          sink = sinks_.erase(sink);
          continue;
        }
        if (result.ok()) result = status;
      }

      ++sink;
    }
    return result;
  }

  [[nodiscard]] Status FlushAllSink() const {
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
  std::list<std::unique_ptr<SinkBase>> sinks_;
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
