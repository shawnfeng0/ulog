#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <zeroring/core/notifier.h>
#include <zeroring/mpsc_ring.h>
#include <zeroring/sharded_mpsc_ring.h>
#include <zeroring/spsc_ring.h>

#include "ulog/deferred_backend.h"
#include "ulog/error_handler.h"
#include "ulog/file/file_writer_deflate.h"
#include "ulog/file/file_writer_lz4.h"
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/file_writer_zstd.h"
#include "ulog/file/sink_async_wrapper.h"
#include "ulog/file/sink_base.h"
#include "ulog/ulog.h"

namespace {

using SteadyClock = std::chrono::steady_clock;

uint64_t NsBetween(SteadyClock::time_point a, SteadyClock::time_point b) {
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
  return ns > 0 ? static_cast<uint64_t>(ns) : 0ULL;
}

uint64_t Percentile(const std::vector<uint64_t>& sorted, double p) {
  if (sorted.empty()) return 0;
  const double idx_f = p * static_cast<double>(sorted.size() - 1);
  const size_t idx = static_cast<size_t>(idx_f);
  return sorted[std::min(idx, sorted.size() - 1)];
}

void PrintLatencyRow(const char* name,
                     uint64_t ops,
                     uint64_t total_bytes,
                     double wall_sec,
                     std::vector<uint64_t>& samples) {
  std::sort(samples.begin(), samples.end());
  const double kops = wall_sec > 0.0 ? (static_cast<double>(ops) / 1000.0) / wall_sec : 0.0;
  const double mbs = wall_sec > 0.0 ? (static_cast<double>(total_bytes) / (1024.0 * 1024.0)) / wall_sec : 0.0;
  std::printf("  %-44s %8.1f K/s  %7.1f MB/s  P50=%5llu ns  P99=%6llu ns  P99.9=%7llu ns\n",
              name, kops, mbs,
              static_cast<unsigned long long>(Percentile(samples, 0.50)),
              static_cast<unsigned long long>(Percentile(samples, 0.99)),
              static_cast<unsigned long long>(Percentile(samples, 0.999)));
}

class NullCountingSink final : public ulog::file::SinkBase {
 public:
  explicit NullCountingSink(std::atomic<uint64_t>& bytes_counter) : bytes_(bytes_counter) {}

  ulog::Status SinkIt(const void* data, size_t len) override {
    if (!data && len > 0) return ulog::Status::InvalidArgument("null");
    bytes_.fetch_add(len, std::memory_order_relaxed);
    return ulog::Status::OK();
  }

  ulog::Status Flush() override { return ulog::Status::OK(); }

 private:
  std::atomic<uint64_t>& bytes_;
};

// --- ReserveWriter helper over zeroring::MpscRing ---
using BenchRing = zeroring::MpscRing<std::byte>;
using BenchReservation = BenchRing::Reservation;

bool BenchReserve(void* ud, size_t requested_len, ulog::ReserveSlot* slot) {
  static_assert(sizeof(BenchReservation) <= sizeof(slot->storage) &&
                alignof(BenchReservation) <= alignof(std::max_align_t) &&
                offsetof(ulog::ReserveSlot, storage) % alignof(BenchReservation) == 0);
  auto* ring = static_cast<BenchRing*>(ud);
  auto res = BenchRing::Producer(*ring).reserve(requested_len);
  if (!res) return false;
  auto* placed = ::new (static_cast<void*>(slot->storage)) BenchReservation(std::move(res));
  const auto raw = placed->raw_bytes();
  slot->data = raw.data;
  slot->capacity = raw.size;
  return true;
}

void BenchCommit(void*, ulog::ReserveSlot* slot, size_t written_len) {
  auto* placed = std::launder(reinterpret_cast<BenchReservation*>(slot->storage));
  placed->commit(written_len);
  placed->~BenchReservation();
  slot->data = nullptr;
  slot->capacity = 0;
}

void BenchAbort(void*, ulog::ReserveSlot* slot) {
  auto* placed = std::launder(reinterpret_cast<BenchReservation*>(slot->storage));
  placed->cancel();
  placed->~BenchReservation();
  slot->data = nullptr;
  slot->capacity = 0;
}

// ============================================================================
// Suite 1: Frontend (OutputCallback vs ReserveWriter)
// ============================================================================
void RunFrontendSuite(size_t iters, size_t threads) {
  std::printf("\n[Suite: frontend] iters=%zu, threads=%zu\n", iters, threads);

  // 1) TextBackend + OutputCallback (1T)
  {
    std::atomic<uint64_t> bytes{0};
    ulog::Logger logger;
    logger.set_format(ulog::kFormatTime | ulog::kFormatLevel | ulog::kFormatFileLine | ulog::kFormatFunction);
    logger.set_output_callback(
        [](void* ud, const void*, size_t len) -> int {
          static_cast<std::atomic<uint64_t>*>(ud)->fetch_add(len, std::memory_order_relaxed);
          return static_cast<int>(len);
        },
        &bytes);

    std::vector<uint64_t> samples;
    samples.reserve(iters);
    const auto t0 = SteadyClock::now();
    for (size_t i = 0; i < iters; ++i) {
      const auto s0 = SteadyClock::now();
      logger.info("order={} px={:.2f} tag={} seq={}", 1001, 42.75, "BTCUSDT", i);
      const auto s1 = SteadyClock::now();
      samples.push_back(NsBetween(s0, s1));
    }
    const auto t1 = SteadyClock::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    PrintLatencyRow("TextBackend + OutputCallback (1T)", iters, bytes.load(), sec, samples);
  }

  // 2) TextBackend + ReserveWriter (MpscRing, 1T & MT)
  for (const size_t nthreads : {size_t{1}, threads}) {
    zeroring::RingNotifyBinding binding;
    zeroring::MpscOptions opt{};
    opt.capacity_bytes = 2u * 1024u * 1024u;
    opt.notify_hooks = binding.hooks();
    opt.notify_watermark_bytes = 4096u;
    auto ring = BenchRing::Create(opt);

    std::atomic<uint64_t> drained_bytes{0};
    std::thread consumer([&] {
      BenchRing::Consumer cons(*ring);
      auto wake_pred = [&]() noexcept { return ring->is_closed(); };
      while (!ring->is_closed()) {
        if (auto batch = cons.pop_batch_for(std::chrono::milliseconds(50), wake_pred)) {
          uint64_t b = 0;
          while (const auto c = batch.next()) b += c.size;
          batch.release();
          drained_bytes.fetch_add(b, std::memory_order_relaxed);
        }
      }
      while (auto batch = cons.try_read()) {
        uint64_t b = 0;
        while (const auto c = batch.next()) b += c.size;
        batch.release();
        drained_bytes.fetch_add(b, std::memory_order_relaxed);
      }
    });

    ulog::Logger logger;
    logger.set_format(ulog::kFormatTime | ulog::kFormatLevel | ulog::kFormatFileLine | ulog::kFormatFunction);
    ulog::ReserveWriter rw{};
    rw.reserve = BenchReserve;
    rw.commit = BenchCommit;
    rw.abort = BenchAbort;
    rw.initial_reserve_hint = 256u;
    logger.set_reserve_writer(rw, ring.get());

    const size_t per_t = std::max<size_t>(1, iters / nthreads);
    std::vector<std::vector<uint64_t>> thread_samples(nthreads);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);

    const auto t0 = SteadyClock::now();
    for (size_t t = 0; t < nthreads; ++t) {
      thread_samples[t].reserve(per_t);
      workers.emplace_back([&, t] {
        for (size_t i = 0; i < per_t; ++i) {
          const auto s0 = SteadyClock::now();
          logger.info("order={} px={:.2f} tag={} seq={}", 1001, 42.75, "BTCUSDT", i);
          const auto s1 = SteadyClock::now();
          thread_samples[t].push_back(NsBetween(s0, s1));
        }
      });
    }
    for (auto& w : workers) w.join();
    const auto t1 = SteadyClock::now();
    (void)ring->flush(std::chrono::seconds(5));
    ring->close();
    consumer.join();

    std::vector<uint64_t> all;
    all.reserve(per_t * nthreads);
    for (const auto& s : thread_samples) all.insert(all.end(), s.begin(), s.end());
    const std::string label = "TextBackend + ReserveWriter (" + std::to_string(nthreads) + "T)";
    PrintLatencyRow(label.c_str(), per_t * nthreads, drained_bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), all);
  }
}

// ============================================================================
// Suite 2: SinkAsyncWrapper Ring Comparison
// ============================================================================
void RunAsyncSuite(size_t iters, size_t threads) {
  std::printf("\n[Suite: async] iters=%zu, threads=%zu\n", iters, threads);
  const std::string kLine = "2026-12-18 06:00:00.123 1234-5678 I service: order=1001 px=42.75 tag=BTCUSDT ok\n";

  // 1) SpscRing (1T)
  {
    std::atomic<uint64_t> bytes{0};
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 1024u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.notify_watermark_bytes = 4096u;
    opt.error_handler = ulog::IgnoreErrorHandler;
    auto wrap = ulog::file::SinkAsyncWrapper<zeroring::SpscRing<std::byte>>::Create(
                    opt, std::make_unique<NullCountingSink>(bytes))
                    .value();

    std::vector<uint64_t> samples;
    samples.reserve(iters);
    const auto t0 = SteadyClock::now();
    for (size_t i = 0; i < iters; ++i) {
      const auto s0 = SteadyClock::now();
      (void)wrap->SinkIt(kLine.data(), kLine.size(), std::chrono::seconds(5));
      const auto s1 = SteadyClock::now();
      samples.push_back(NsBetween(s0, s1));
    }
    const auto t1 = SteadyClock::now();
    (void)wrap->Flush();
    PrintLatencyRow("SinkAsyncWrapper<SpscRing> (1T)", iters, bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), samples);
  }

  // 2) MpscRing (1T & MT)
  for (const size_t nthreads : {size_t{1}, threads}) {
    std::atomic<uint64_t> bytes{0};
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 2u * 1024u * 1024u;
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.notify_watermark_bytes = 4096u;
    opt.error_handler = ulog::IgnoreErrorHandler;
    auto wrap = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
                    opt, std::make_unique<NullCountingSink>(bytes))
                    .value();

    const size_t per_t = std::max<size_t>(1, iters / nthreads);
    std::vector<std::vector<uint64_t>> thread_samples(nthreads);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);

    const auto t0 = SteadyClock::now();
    for (size_t t = 0; t < nthreads; ++t) {
      thread_samples[t].reserve(per_t);
      workers.emplace_back([&, t] {
        for (size_t i = 0; i < per_t; ++i) {
          const auto s0 = SteadyClock::now();
          (void)wrap->SinkIt(kLine.data(), kLine.size(), std::chrono::seconds(5));
          const auto s1 = SteadyClock::now();
          thread_samples[t].push_back(NsBetween(s0, s1));
        }
      });
    }
    for (auto& w : workers) w.join();
    const auto t1 = SteadyClock::now();
    (void)wrap->Flush();

    std::vector<uint64_t> all;
    all.reserve(per_t * nthreads);
    for (const auto& s : thread_samples) all.insert(all.end(), s.begin(), s.end());
    const std::string label = "SinkAsyncWrapper<MpscRing> (" + std::to_string(nthreads) + "T)";
    PrintLatencyRow(label.c_str(), per_t * nthreads, bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), all);
  }

  // 3) ShardedMpscRing (MT with persistent per-thread Producer)
  {
    const size_t nthreads = std::min<size_t>(threads, 16u);
    std::atomic<uint64_t> bytes{0};
    ulog::file::AsyncOptions opt;
    opt.fifo_size = 256u * 1024u;
    opt.num_shards = std::max<size_t>(nthreads, 4u);
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.notify_watermark_bytes = 4096u;
    opt.error_handler = ulog::IgnoreErrorHandler;
    auto wrap = ulog::file::SinkAsyncWrapper<zeroring::ShardedMpscRing<std::byte>>::Create(
                    opt, std::make_unique<NullCountingSink>(bytes))
                    .value();

    const size_t per_t = std::max<size_t>(1, iters / nthreads);
    std::vector<std::vector<uint64_t>> thread_samples(nthreads);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);

    const auto t0 = SteadyClock::now();
    for (size_t t = 0; t < nthreads; ++t) {
      thread_samples[t].reserve(per_t);
      workers.emplace_back([&, t] {
        auto prod = wrap->CreateProducer();
        for (size_t i = 0; i < per_t; ++i) {
          const auto s0 = SteadyClock::now();
          if (prod.valid()) {
            prod.write_bytes(kLine.data(), kLine.size());
          } else {
            (void)wrap->SinkIt(kLine.data(), kLine.size(), std::chrono::seconds(5));
          }
          const auto s1 = SteadyClock::now();
          thread_samples[t].push_back(NsBetween(s0, s1));
        }
      });
    }
    for (auto& w : workers) w.join();
    const auto t1 = SteadyClock::now();
    (void)wrap->Flush();

    std::vector<uint64_t> all;
    all.reserve(per_t * nthreads);
    for (const auto& s : thread_samples) all.insert(all.end(), s.begin(), s.end());
    const std::string label = "SinkAsyncWrapper<ShardedMpscRing> (" + std::to_string(nthreads) + "T)";
    PrintLatencyRow(label.c_str(), per_t * nthreads, bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), all);
  }
}

// ============================================================================
// Suite 3: File Writers & Streaming Compressors
// ============================================================================
std::vector<std::string> BuildLogLines() {
  static const char* kTags[] = {"ActivityManager", "WifiService", "kernel", "SurfaceFlinger", "bt_hci"};
  std::vector<std::string> lines;
  lines.reserve(64);
  for (size_t i = 0; i < 64; ++i) {
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "12-18 06:00:%02zu.%03zu %5u %5u %c %-15s: event=%zu value=0x%08llx state=%s\n",
                  (i / 10) % 60, (i * 37) % 1000,
                  1000u + static_cast<unsigned>(i % 7), 1000u + static_cast<unsigned>(i % 13),
                  "VDIWE"[i % 5], kTags[i % 5], i, static_cast<unsigned long long>(i) * 2654435761ULL,
                  (i % 3) ? "idle" : "busy");
    lines.emplace_back(buf);
  }
  return lines;
}

void RunFileBench(const char* label,
                  const std::string& path,
                  ulog::file::FileWriterBase& writer,
                  const std::vector<std::string>& corpus,
                  size_t iters,
                  size_t flush_every,
                  size_t mem_bytes) {
  if (!writer.Open(path, true, ulog::file::FileWriterBase::kNoLimit).ok()) {
    std::printf("  %-36s FAILED to open %s\n", label, path.c_str());
    return;
  }
  uint64_t raw_bytes = 0;
  const auto t0 = SteadyClock::now();
  for (size_t i = 0; i < iters; ++i) {
    const auto& line = corpus[i % corpus.size()];
    (void)writer.Write(line.data(), line.size());
    raw_bytes += line.size();
    if (flush_every > 0 && ((i + 1) % flush_every) == 0) {
      (void)writer.Flush();
    }
  }
  (void)writer.Close();
  const auto t1 = SteadyClock::now();
  const size_t disk_bytes = writer.TellP();
  const double sec = std::chrono::duration<double>(t1 - t0).count();
  const double mbs = sec > 0.0 ? (static_cast<double>(raw_bytes) / (1024.0 * 1024.0)) / sec : 0.0;
  const double ratio = disk_bytes > 0 ? static_cast<double>(raw_bytes) / static_cast<double>(disk_bytes) : 0.0;
  std::printf("  %-38s %7.1f MB/s  raw=%6.1f KiB  disk=%6.1f KiB  ratio=%5.2fx  mem=%5.1f KiB\n",
              label, mbs, static_cast<double>(raw_bytes) / 1024.0,
              static_cast<double>(disk_bytes) / 1024.0, ratio, static_cast<double>(mem_bytes) / 1024.0);
  std::remove(path.c_str());
}

void RunFileSuite(size_t iters) {
  char tmpl[] = "/tmp/ulog_bench_XXXXXX";
  const char* d = ::mkdtemp(tmpl);
  if (!d) return;
  const std::string dir(d);
  const auto corpus = BuildLogLines();

  std::printf("\n[Suite: file] iters=%zu\n", iters);
  {
    ulog::file::FileWriterPosix w(ulog::file::FileWriterPosixOptions::Buffered(16 * 1024, false));
    RunFileBench("FileWriterPosix Buffered(16K)", dir + "/buf.log", w, corpus, iters, 0, 16 * 1024);
  }
  {
    const size_t unbuf_iters = std::min<size_t>(iters, 15000u);
    ulog::file::FileWriterPosix w(ulog::file::FileWriterPosixOptions::Unbuffered(false));
    RunFileBench("FileWriterPosix Unbuffered", dir + "/unbuf.log", w, corpus, unbuf_iters, 0, 0);
  }
  {
    const size_t fsync_iters = std::min<size_t>(iters, 4000u);
    ulog::file::FileWriterPosix w(ulog::file::FileWriterPosixOptions::Buffered(16 * 1024, true));
    RunFileBench("FileWriterPosix Buffered+fsync(1/100)", dir + "/fsync.log", w, corpus, fsync_iters, 100, 16 * 1024);
  }
  {
    ulog::file::FileWriterZstd w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterZstdOptions::Min());
    RunFileBench("FileWriterZstd (Min)", dir + "/min.zst", w, corpus, iters, 0, w.MemoryUsage());
  }
  {
    ulog::file::FileWriterZstd w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterZstdOptions::Balanced());
    RunFileBench("FileWriterZstd (Balanced)", dir + "/bal.zst", w, corpus, iters, 0, w.MemoryUsage());
  }
  {
    ulog::file::FileWriterDeflate w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterDeflateOptions::Tiny());
    RunFileBench("FileWriterDeflate (Tiny)", dir + "/tiny.gz", w, corpus, iters, 0, w.MemoryUsage());
  }
  {
    ulog::file::FileWriterDeflate w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterDeflateOptions::Balanced());
    RunFileBench("FileWriterDeflate (Balanced)", dir + "/bal.gz", w, corpus, iters, 0, w.MemoryUsage());
  }
  {
    ulog::file::FileWriterLz4 w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterLz4Options::Tiny());
    RunFileBench("FileWriterLz4 (Tiny)", dir + "/tiny.lz4", w, corpus, iters, 0, w.MemoryUsage());
  }
  {
    ulog::file::FileWriterLz4 w(
        std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
        ulog::file::FileWriterLz4Options::Balanced());
    RunFileBench("FileWriterLz4 (Balanced)", dir + "/bal.lz4", w, corpus, iters, 0, w.MemoryUsage());
  }

  ::rmdir(dir.c_str());
}

void RunDeferredSuite(size_t iters, size_t threads) {
  std::printf("\n[Suite: deferred] Stage 1 vs Stage 2 (iters=%zu, threads=%zu)\n", iters, threads);
  const int kFmt = ulog::kFormatTime | ulog::kFormatLevel | ulog::kFormatFileLine | ulog::kFormatFunction;

  // Stage 1 baseline: TextBackend -> SinkAsyncWrapper<MpscRing> (1T & MT)
  for (const size_t nthreads : {size_t{1}, threads}) {
    std::atomic<uint64_t> bytes{0};
    ulog::file::AsyncOptions aopt;
    aopt.fifo_size = 2u * 1024u * 1024u;
    aopt.max_flush_period = std::chrono::milliseconds(100);
    aopt.notify_watermark_bytes = 4096u;
    aopt.error_handler = ulog::IgnoreErrorHandler;
    auto wrap = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
                    aopt, std::make_unique<NullCountingSink>(bytes))
                    .value();

    ulog::Logger logger;
    logger.set_format(kFmt);
    logger.set_output_callback(
        [](void* ud, const void* d, size_t len) -> int {
          auto* w = static_cast<decltype(wrap.get())>(ud);
          return w->SinkIt(d, len, std::chrono::seconds(5)).ok() ? static_cast<int>(len) : 0;
        },
        wrap.get());

    const size_t per_t = std::max<size_t>(1, iters / nthreads);
    std::vector<std::vector<uint64_t>> ts_samples(nthreads);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    const auto t0 = SteadyClock::now();
    for (size_t t = 0; t < nthreads; ++t) {
      ts_samples[t].reserve(per_t);
      workers.emplace_back([&, t] {
        for (size_t i = 0; i < per_t; ++i) {
          const auto s0 = SteadyClock::now();
          logger.info("order={} px={:.2f} tag={} seq={}", 1001, 42.75, "BTCUSDT", i);
          const auto s1 = SteadyClock::now();
          ts_samples[t].push_back(NsBetween(s0, s1));
        }
      });
    }
    for (auto& w : workers) w.join();
    const auto t1 = SteadyClock::now();
    (void)wrap->Flush();

    std::vector<uint64_t> all;
    all.reserve(per_t * nthreads);
    for (const auto& s : ts_samples) all.insert(all.end(), s.begin(), s.end());
    const std::string label = "Stage1 TextBackend+AsyncMpsc (" + std::to_string(nthreads) + "T)";
    PrintLatencyRow(label.c_str(), per_t * nthreads, bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), all);
  }

  auto bench_deferred = [&](const char* label, auto logger_res, size_t nthreads,
                            std::atomic<uint64_t>& bytes) {
    if (!logger_res.ok()) {
      std::printf("  %-44s FAILED: %s\n", label, logger_res.status().ToString().c_str());
      return;
    }
    auto logger = std::move(logger_res).value();
    logger->set_format(kFmt);

    const size_t per_t = std::max<size_t>(1, iters / nthreads);
    std::vector<std::vector<uint64_t>> ts_samples(nthreads);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);

    const auto t0 = SteadyClock::now();
    for (size_t t = 0; t < nthreads; ++t) {
      ts_samples[t].reserve(per_t);
      workers.emplace_back([&, t] {
        for (size_t i = 0; i < per_t; ++i) {
          const auto s0 = SteadyClock::now();
          logger->info("order={} px={:.2f} tag={} seq={}", 1001, 42.75, "BTCUSDT", i);
          const auto s1 = SteadyClock::now();
          ts_samples[t].push_back(NsBetween(s0, s1));
        }
      });
    }
    for (auto& w : workers) w.join();
    const auto t1 = SteadyClock::now();
    logger->flush();

    std::vector<uint64_t> all;
    all.reserve(per_t * nthreads);
    for (const auto& s : ts_samples) all.insert(all.end(), s.begin(), s.end());
    PrintLatencyRow(label, per_t * nthreads, bytes.load(),
                    std::chrono::duration<double>(t1 - t0).count(), all);
    if (logger->backend().dropped_count() > 0u) {
      std::printf("    (note: dropped=%llu)\n", static_cast<unsigned long long>(logger->backend().dropped_count()));
    }
  };

  // Stage 2: DeferredLogger<SpscRing> (1T)
  {
    std::atomic<uint64_t> bytes{0};
    ulog::DeferredOptions opt;
    opt.ring_capacity = 2u * 1024u * 1024u;
    opt.notify_watermark_bytes = 4096u;
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(5);
    opt.error_handler = ulog::IgnoreErrorHandler;
    bench_deferred("Stage2 DeferredLogger<SpscRing> (1T)",
                   ulog::CreateDeferredLogger<zeroring::SpscRing<std::byte>>(
                       opt, std::make_unique<NullCountingSink>(bytes)),
                   1u, bytes);
  }

  // Stage 2: DeferredLogger<MpscRing> (1T & MT)
  for (const size_t nthreads : {size_t{1}, threads}) {
    std::atomic<uint64_t> bytes{0};
    ulog::DeferredOptions opt;
    opt.ring_capacity = 2u * 1024u * 1024u;
    opt.notify_watermark_bytes = 4096u;
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(5);
    opt.error_handler = ulog::IgnoreErrorHandler;
    const std::string label = "Stage2 DeferredLogger<MpscRing> (" + std::to_string(nthreads) + "T)";
    bench_deferred(label.c_str(),
                   ulog::CreateDeferredLogger<zeroring::MpscRing<std::byte>>(
                       opt, std::make_unique<NullCountingSink>(bytes)),
                   nthreads, bytes);
  }

  // Stage 2: DeferredLogger<ShardedMpscRing> (MT)
  {
    const size_t nthreads = std::min<size_t>(threads, 16u);
    std::atomic<uint64_t> bytes{0};
    ulog::DeferredOptions opt;
    opt.ring_capacity = 256u * 1024u;
    opt.num_shards = std::max<size_t>(nthreads, 4u);
    opt.notify_watermark_bytes = 4096u;
    opt.max_flush_period = std::chrono::milliseconds(100);
    opt.overflow_policy = ulog::OverflowPolicy::kBlock;
    opt.block_timeout = std::chrono::seconds(5);
    opt.error_handler = ulog::IgnoreErrorHandler;
    const std::string label = "Stage2 DeferredLogger<ShardedMpsc> (" + std::to_string(nthreads) + "T)";
    bench_deferred(label.c_str(),
                   ulog::CreateDeferredLogger<zeroring::ShardedMpscRing<std::byte>>(
                       opt, std::make_unique<NullCountingSink>(bytes)),
                   nthreads, bytes);
  }
}

}  // namespace

int main(int argc, char* argv[]) {
  std::string suite = "all";
  size_t iters = 50000u;
  size_t threads = 4u;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.rfind("--suite=", 0) == 0) {
      suite = std::string(arg.substr(8));
    } else if (arg.rfind("--iters=", 0) == 0) {
      const long v = std::strtol(arg.substr(8).data(), nullptr, 10);
      if (v > 0) iters = static_cast<size_t>(v);
    } else if (arg.rfind("--threads=", 0) == 0) {
      const long v = std::strtol(arg.substr(10).data(), nullptr, 10);
      if (v > 0) threads = static_cast<size_t>(v);
    } else if (arg == "--help" || arg == "-h") {
      std::printf("Usage: %s [--suite=all|frontend|async|file|deferred] [--iters=N] [--threads=T]\n", argv[0]);
      return 0;
    } else {
      std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
      return 1;
    }
  }

  std::printf("ulog benchmark (suite=%s, iters=%zu, threads=%zu)\n", suite.c_str(), iters, threads);
  if (suite == "all" || suite == "frontend") RunFrontendSuite(iters, threads);
  if (suite == "all" || suite == "async") RunAsyncSuite(iters, threads);
  if (suite == "all" || suite == "file") RunFileSuite(iters);
  if (suite == "all" || suite == "deferred") RunDeferredSuite(iters, threads);
  return 0;
}
