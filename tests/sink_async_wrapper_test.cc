#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <zeroring/mpmc_ring.h>
#include <zeroring/mpsc_ring.h>
#include <zeroring/sharded_mpsc_ring.h>
#include <zeroring/spsc_ring.h>

#include "ulog/error_handler.h"
#include "ulog/file/sink_async_wrapper.h"

namespace {

class MemoryCaptureSink final : public ulog::file::SinkBase {
 public:
  struct State {
    std::mutex mtx;
    std::string data;
    std::atomic<uint32_t> flush_count{0u};
  };

  explicit MemoryCaptureSink(std::shared_ptr<State> state) : state_(std::move(state)) {}

  ulog::Status SinkIt(const void* data, size_t len) override {
    std::lock_guard<std::mutex> lk(state_->mtx);
    state_->data.append(static_cast<const char*>(data), len);
    return ulog::Status::OK();
  }

  ulog::Status Flush() override {
    state_->flush_count.fetch_add(1u, std::memory_order_release);
    return ulog::Status::OK();
  }

 private:
  std::shared_ptr<State> state_;
};

TEST(SinkAsyncWrapperTest, MpscMultiProducerConcurrentSinkFlushAndDrain) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  constexpr uint32_t kThreads = 4u;
  constexpr uint32_t kPerThread = 200u;
  const std::string kLine = "hello-zeroring-ulog\n";

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 64u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(50);
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();

    std::vector<std::thread> writers;
    for (uint32_t t = 0u; t < kThreads; ++t) {
      writers.emplace_back([&]() {
        for (uint32_t i = 0u; i < kPerThread; ++i) {
          ASSERT_TRUE(async_sink->SinkIt(kLine.data(), kLine.size(), std::chrono::milliseconds(500)).ok());
        }
      });
    }
    for (auto& w : writers) w.join();

    ASSERT_TRUE(async_sink->Flush().ok());
    ASSERT_GE(state->flush_count.load(std::memory_order_acquire), 1u);
    {
      std::lock_guard<std::mutex> lk(state->mtx);
      ASSERT_EQ(state->data.size(), static_cast<size_t>(kThreads) * kPerThread * kLine.size());
    }
  }

  ASSERT_GE(state->flush_count.load(std::memory_order_acquire), 2u);
}

TEST(SinkAsyncWrapperTest, SpscCreateProducerReserveCommitAndCancel) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kPayload = "spsc-zeroring-chunk!";
  constexpr uint32_t kCount = 128u;

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 16u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::SpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();

    auto prod = async_sink->CreateProducer();
    // Cancelled reservation must not write anything.
    {
      auto cancelled = prod.reserve(64u);
      ASSERT_TRUE(static_cast<bool>(cancelled));
      cancelled.cancel();
    }

    for (uint32_t i = 0u; i < kCount; ++i) {
      auto res = prod.reserve(kPayload.size() + 16u);
      ASSERT_TRUE(static_cast<bool>(res));
      std::memcpy(res.raw_bytes().data, kPayload.data(), kPayload.size());
      res.commit(kPayload.size());
    }
    ASSERT_TRUE(async_sink->Flush().ok());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), static_cast<size_t>(kCount) * kPayload.size());
  ASSERT_EQ(state->data.substr(0u, kPayload.size()), kPayload);
}

TEST(SinkAsyncWrapperTest, MpmcRingBackendWorksWithDefaultCapacityHelper) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "mpmc-backed-log-entry\n";

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 16u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(30);
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpmcRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();
    for (uint32_t i = 0u; i < 50u; ++i) {
      ASSERT_TRUE(async_sink->SinkIt(kMsg.data(), kMsg.size(), std::chrono::milliseconds(200)).ok());
    }
    ASSERT_TRUE(async_sink->Flush().ok());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), 50u * kMsg.size());
}

TEST(SinkAsyncWrapperTest, OptionalNotifyWatermarkBatchWakeupDrainsCleanly) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "watermark-batched-log\n";

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 16u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.notify_watermark_bytes = 8u * 1024u;
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();
    // Write well below watermark and verify Flush() still drains immediately.
    for (uint32_t i = 0u; i < 10u; ++i) {
      ASSERT_TRUE(async_sink->SinkIt(kMsg.data(), kMsg.size(), std::chrono::milliseconds(200)).ok());
    }
    ASSERT_TRUE(async_sink->Flush().ok());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), 10u * kMsg.size());
}

TEST(SinkAsyncWrapperTest, ShardedMpscRingBackendCompilesAndDrains) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "sharded-mpsc-log-entry\n";
  constexpr size_t kCount = 32;

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 8u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::ShardedMpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();
    for (size_t i = 0; i < kCount; ++i) {
      ASSERT_TRUE(async_sink->SinkIt(kMsg.data(), kMsg.size(), std::chrono::milliseconds(200)).ok());
    }
    ASSERT_TRUE(async_sink->Flush().ok());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), kCount * kMsg.size());
}

class FullAfterOneSink final : public ulog::file::SinkBase {
public:
  struct State {
    std::mutex mtx;
    size_t writes{0};
    bool saw_full{false};
    size_t flushes_after_full{0};
  };

  explicit FullAfterOneSink(std::shared_ptr<State> state) : state_(std::move(state)) {}

  ulog::Status SinkIt(const void*, size_t) override {
    std::lock_guard<std::mutex> lk(state_->mtx);
    if (state_->writes == 0) {
      ++state_->writes;
      return ulog::Status::OK();
    }
    state_->saw_full = true;
    return ulog::Status::Full();
  }

  ulog::Status Flush() override {
    std::lock_guard<std::mutex> lk(state_->mtx);
    if (state_->saw_full) {
      ++state_->flushes_after_full;
    }
    return ulog::Status::OK();
  }

private:
  std::shared_ptr<State> state_;
};

TEST(SinkAsyncWrapperTest, FullSinkIsFlushedBeforeRemovalAndNullDataRejected) {
  auto full_state = std::make_shared<FullAfterOneSink::State>();
  auto keep_state = std::make_shared<MemoryCaptureSink::State>();

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 16u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.error_handler = ulog::IgnoreErrorHandler;
    auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
        opt, std::make_unique<FullAfterOneSink>(full_state), std::make_unique<MemoryCaptureSink>(keep_state));
    ASSERT_TRUE(async_res.ok());
    auto async_sink = std::move(async_res).value();

    ASSERT_TRUE(async_sink->SinkIt(nullptr, 4).IsInvalidArgument());
    ASSERT_TRUE(async_sink->SinkIt(nullptr, 4, std::chrono::milliseconds(20)).IsInvalidArgument());

    ASSERT_TRUE(async_sink->SinkIt("first\n", 6, std::chrono::milliseconds(200)).ok());
    ASSERT_TRUE(async_sink->Flush().ok());

    ASSERT_TRUE(async_sink->SinkIt("second\n", 7, std::chrono::milliseconds(200)).ok());
    (void)async_sink->Flush();

    ASSERT_TRUE(async_sink->SinkIt("third\n", 6, std::chrono::milliseconds(200)).ok());
    ASSERT_TRUE(async_sink->Flush().ok());
  }

  {
    std::lock_guard<std::mutex> lk(full_state->mtx);
    ASSERT_EQ(full_state->writes, 1u);
    ASSERT_EQ(full_state->flushes_after_full, 1u);
  }
  {
    std::lock_guard<std::mutex> lk(keep_state->mtx);
    ASSERT_EQ(keep_state->data, "first\nsecond\nthird\n");
  }
}

TEST(SinkAsyncWrapperTest, CreateValidatesArgumentsAndShardedNumShards) {
  auto state = std::make_shared<MemoryCaptureSink::State>();

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 0u;
    auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_FALSE(res.ok());
  }
  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 8u * 1024u;
    std::vector<std::unique_ptr<ulog::file::SinkBase>> empty_sinks;
    auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(opt, std::move(empty_sinks));
    ASSERT_FALSE(res.ok());
  }
  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 8u * 1024u;
    std::unique_ptr<ulog::file::SinkBase> null_sink;
    auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(opt, std::move(null_sink));
    ASSERT_FALSE(res.ok());
  }

  {
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 16u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(20);
    opt.num_shards = 4u;
    auto res = ulog::file::SinkAsyncWrapper<zeroring::ShardedMpscRing<std::byte>>::Create(
        opt, std::make_unique<MemoryCaptureSink>(state));
    ASSERT_TRUE(res.ok());
    auto async_sink = std::move(res).value();

    const std::string kLine = "sharded-4-line\n";
    constexpr size_t kThreads = 4;
    constexpr size_t kPerThread = 16;
    std::vector<std::thread> ts;
    for (size_t t = 0; t < kThreads; ++t) {
      ts.emplace_back([&] {
        for (size_t i = 0; i < kPerThread; ++i) {
          ASSERT_TRUE(async_sink->SinkIt(kLine.data(), kLine.size(), std::chrono::milliseconds(200)).ok());
        }
      });
    }
    for (auto& t : ts) t.join();
    ASSERT_TRUE(async_sink->Flush().ok());
    std::lock_guard<std::mutex> lk(state->mtx);
    ASSERT_EQ(state->data.size(), kThreads * kPerThread * kLine.size());
  }
}

TEST(SinkAsyncWrapperTest, SpscMemberProducerReuseWorks) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "spsc-member-reuse\n";
  constexpr size_t kCount = 200;

  ulog::file::AsyncOptions opt;
  opt.fifo_size = 16u * 1024u;
  opt.max_flush_period = std::chrono::milliseconds(20);
  auto res = ulog::file::SinkAsyncWrapper<zeroring::SpscRing<std::byte>>::Create(
      opt, std::make_unique<MemoryCaptureSink>(state));
  ASSERT_TRUE(res.ok());
  auto async_sink = std::move(res).value();

  for (size_t i = 0; i < kCount; ++i) {
    ASSERT_TRUE(async_sink->SinkIt(kMsg.data(), kMsg.size()).ok());
  }
  ASSERT_TRUE(async_sink->Flush().ok());

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), kCount * kMsg.size());
}

TEST(SinkAsyncWrapperTest, AllSinksExhaustedReportsErrorAndReturnsFull) {
  auto full_state = std::make_shared<FullAfterOneSink::State>();
  std::mutex err_mtx;
  std::vector<ulog::Status> errs;

  ulog::file::AsyncOptions opt;
  opt.fifo_size = 16u * 1024u;
  opt.max_flush_period = std::chrono::milliseconds(20);
  opt.error_handler = [&](const ulog::Status& st) {
    std::lock_guard<std::mutex> lk(err_mtx);
    errs.push_back(st);
  };

  auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
      opt, std::make_unique<FullAfterOneSink>(full_state));
  ASSERT_TRUE(res.ok());
  auto async_sink = std::move(res).value();

  ASSERT_FALSE(async_sink->IsExhausted());
  ASSERT_TRUE(async_sink->SinkIt("one\n", 4).ok());
  ASSERT_TRUE(async_sink->Flush().ok());
  ASSERT_FALSE(async_sink->IsExhausted());

  // Second write triggers Full on the only downstream sink and removes it.
  ASSERT_TRUE(async_sink->SinkIt("two\n", 4).ok());
  (void)async_sink->Flush();

  ASSERT_TRUE(async_sink->IsExhausted());
  const auto st_nowait = async_sink->SinkIt("three\n", 6);
  ASSERT_FALSE(st_nowait.ok());
  ASSERT_TRUE(st_nowait.IsFull());

  const auto st_wait = async_sink->SinkIt("four\n", 5, std::chrono::milliseconds(50));
  ASSERT_FALSE(st_wait.ok());
  ASSERT_TRUE(st_wait.IsFull());

  std::lock_guard<std::mutex> lk(err_mtx);
  ASSERT_FALSE(errs.empty());
}

class FailingWriteSink final : public ulog::file::SinkBase {
 public:
  ulog::Status SinkIt(const void*, size_t) override {
    return ulog::Status::IOError("bg write boom", "disk_io");
  }
  ulog::Status Flush() override { return ulog::Status::OK(); }
};

TEST(SinkAsyncWrapperTest, BackgroundErrorDispatchedToErrorHandler) {
  std::mutex err_mtx;
  std::vector<ulog::Status> errs;

  ulog::file::AsyncOptions opt;
  opt.fifo_size = 16u * 1024u;
  opt.max_flush_period = std::chrono::milliseconds(20);
  opt.error_handler = [&](const ulog::Status& st) {
    std::lock_guard<std::mutex> lk(err_mtx);
    errs.push_back(st);
  };

  auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
      opt, std::make_unique<FailingWriteSink>());
  ASSERT_TRUE(res.ok());
  auto async_sink = std::move(res).value();

  ASSERT_TRUE(async_sink->SinkIt("payload", 7).ok());
  ASSERT_TRUE(async_sink->Flush().ok());

  std::lock_guard<std::mutex> lk(err_mtx);
  ASSERT_GE(errs.size(), 1u);
  ASSERT_TRUE(errs[0].IsIOError());
  ASSERT_NE(errs[0].ToString().find("bg write boom"), std::string::npos);
}

}  // namespace
