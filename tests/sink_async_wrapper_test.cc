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
#include <zeroring/spsc_ring.h>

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

  ulog::Status SinkIt(const void* data, size_t len, std::chrono::milliseconds) override { return SinkIt(data, len); }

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
    ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>> async_sink(
        64u * 1024u, std::chrono::milliseconds(50), std::make_unique<MemoryCaptureSink>(state));

    std::vector<std::thread> writers;
    for (uint32_t t = 0u; t < kThreads; ++t) {
      writers.emplace_back([&]() {
        for (uint32_t i = 0u; i < kPerThread; ++i) {
          ASSERT_TRUE(async_sink.SinkIt(kLine.data(), kLine.size(), std::chrono::milliseconds(500)));
        }
      });
    }
    for (auto& w : writers) w.join();

    ASSERT_TRUE(async_sink.Flush());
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
    ulog::file::SinkAsyncWrapper<zeroring::SpscRing<std::byte>> async_sink(
        16u * 1024u, std::chrono::milliseconds(20), std::make_unique<MemoryCaptureSink>(state));

    auto prod = async_sink.CreateProducer();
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
    ASSERT_TRUE(async_sink.Flush());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), static_cast<size_t>(kCount) * kPayload.size());
  ASSERT_EQ(state->data.substr(0u, kPayload.size()), kPayload);
}

TEST(SinkAsyncWrapperTest, MpmcRingBackendWorksWithDefaultCapacityHelper) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "mpmc-backed-log-entry\n";

  {
    ulog::file::SinkAsyncWrapper<zeroring::MpmcRing<std::byte>> async_sink(
        16u * 1024u, std::chrono::milliseconds(30), std::make_unique<MemoryCaptureSink>(state));
    for (uint32_t i = 0u; i < 50u; ++i) {
      ASSERT_TRUE(async_sink.SinkIt(kMsg.data(), kMsg.size(), std::chrono::milliseconds(200)));
    }
    ASSERT_TRUE(async_sink.Flush());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), 50u * kMsg.size());
}

TEST(SinkAsyncWrapperTest, OptionalNotifyWatermarkBatchWakeupDrainsCleanly) {
  auto state = std::make_shared<MemoryCaptureSink::State>();
  const std::string kMsg = "watermark-batched-log\n";

  {
    ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>> async_sink(
        16u * 1024u, std::chrono::milliseconds(20), /*notify_watermark_bytes=*/8u * 1024u,
        std::make_unique<MemoryCaptureSink>(state));
    // Write well below watermark and verify Flush() still drains immediately.
    for (uint32_t i = 0u; i < 10u; ++i) {
      ASSERT_TRUE(async_sink.SinkIt(kMsg.data(), kMsg.size(), std::chrono::milliseconds(200)));
    }
    ASSERT_TRUE(async_sink.Flush());
  }

  std::lock_guard<std::mutex> lk(state->mtx);
  ASSERT_EQ(state->data.size(), 10u * kMsg.size());
}

}  // namespace
