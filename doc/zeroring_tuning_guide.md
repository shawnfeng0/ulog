# Zeroring Tuning Guide for ulog (`SinkAsyncWrapper` & `DeferredBackend`)

Both `ulog::file::SinkAsyncWrapper<Queue>` (`include/ulog/file/sink_async_wrapper.h`) and Stage 2 `ulog::DeferredBackend<Queue>` (`include/ulog/deferred_backend.h`) connect [`zeroring`](https://github.com/ShawnFeng0/zeroring) (`v0.1.3`) lock-free bip-buffer queues to downstream callbacks or `SinkBase` targets drained by a single dedicated background consumer thread.

Link target: `ulog::async` (enabled by `ULOG_BUILD_ASYNC`). Local checkouts can be pointed at via `-DULOG_USE_SIBLING_ZERORING=ON` or `-DULOG_ZERORING_LOCAL_PATH=<path>`.

---

## 1. Choosing the Right Ring Type

`SinkAsyncWrapper<Queue>` always runs a **single consumer** (its dedicated background worker thread). Choose `Queue` solely by your producer concurrency pattern:

| Ring Type | Header | Producers | When to Use |
| --- | --- | --- | --- |
| `zeroring::SpscRing<std::byte>` | `<zeroring/spsc_ring.h>` | Single producer thread | Dedicated ingestion / CLI pipelines (e.g., `logroller`) or when wrapping per-thread sinks. Highest single-stream throughput; zero CAS contention. |
| `zeroring::MpscRing<std::byte>` | `<zeroring/mpsc_ring.h>` | Multiple producer threads | **Default recommendation** for multi-threaded applications sharing one sink. Uses a single shared ring with one background consumer. |
| `zeroring::ShardedMpscRing<std::byte>` | `<zeroring/sharded_mpsc_ring.h>` | Many hot producer threads | Reduces atomic tail contention across many concurrent cores via sharded sub-rings (`AsyncOptions::num_shards`). Note that ordering across threads is approximate by shard flush order. |
| `zeroring::MpmcRing<std::byte>` | `<zeroring/mpmc_ring.h>` | Multiple producer threads | Drop-in MPSC-compatible option where MPMC ring semantics are preferred; same single consumer thread in `SinkAsyncWrapper`. |

### `SpscRing` Single-Producer Rule

`SinkAsyncWrapper<zeroring::SpscRing<std::byte>>` holds and reuses a persistent `SpscRing::Producer` member for `SinkIt(...)` calls and verifies single-thread usage in debug builds (`assert(expected == tid)`). Calling `CreateProducer()` still works for explicit `reserve()` / `commit()` / `cancel()` workflows, as long as only **one** thread produces into a given `SpscRing` instance at a time.

---

## 2. `AsyncOptions` Configuration

Construct `SinkAsyncWrapper` using `AsyncOptions` + `SinkAsyncWrapper<Queue>::Create(...)`:

```cpp
#include <zeroring/sharded_mpsc_ring.h>
#include "ulog/file/sink_async_wrapper.h"

ulog::file::AsyncOptions opt;
opt.fifo_size = 128 * 1024;
opt.max_flush_period = std::chrono::milliseconds(500);
opt.notify_watermark_bytes = 16 * 1024;
opt.enable_shrink_on_commit = false;
opt.num_shards = 4;                  // 0 = zeroring default shard count
opt.error_handler = [](const ulog::Status& st) {
  std::fprintf(stderr, "async log error: %s\n", st.ToString().c_str());
};

auto res = ulog::file::SinkAsyncWrapper<zeroring::ShardedMpscRing<std::byte>>::Create(
    opt, std::move(rotating_sink));
```

### Field Reference

- **`fifo_size`** (`size_t`, default `64 * 1024`): Ring capacity in bytes. `Create(...)` rejects `fifo_size == 0` with `Status::InvalidArgument`.
- **`max_flush_period`** (`std::chrono::milliseconds`, default `1000ms`): Maximum interval the background worker waits before draining partial batches and invoking downstream `Flush()`.
- **`notify_watermark_bytes`** (`size_t`, default `0`):
  - `0`: Immediate producer-to-consumer wakeup per committed record (lowest latency).
  - `> 0`: Suppresses extra futex/condition-variable wakes until at least `notify_watermark_bytes` are pending in the ring (higher throughput / lower syscall overhead at busy producers). `Flush()` always wakes and drains immediately regardless of watermark.
- **`enable_shrink_on_commit`** (`bool`, default `false`): When `true`, passes shrink-on-commit behavior so pessimistic reservations whose `written_len` is smaller than reserved space release the unused tail for subsequent records. Keep `false` when records match actual write length cleanly.
- **`num_shards`** (`size_t`, default `0`): Passed to `ShardedMpscOptions` when `Queue` is `zeroring::ShardedMpscRing<std::byte>` (`0` selects `zeroring`'s built-in default shard count). Ignored by non-sharded rings.
- **`error_handler`** (`ulog::ErrorHandler`, default `nullptr`): Invoked on background write errors, downstream flush errors, and sink removals. Passing `nullptr` falls back to `DefaultErrorHandler` (`stderr`); pass `ulog::IgnoreErrorHandler` to silence explicitly.

---

## 3. Zero-Copy `ulog::ReserveWriter` Integration

You can eliminate intermediate stack/heap formatting buffers by wiring `ulog::TextBackend` directly into a `SinkAsyncWrapper` producer via `CreateProducer()`:

- On `reserve(requested_len, slot)`: obtain `auto res = prod.reserve(requested_len);` (`ReserveSlot::data = res.raw_bytes().data`, `capacity = res.raw_bytes().size`), storing the reservation handle in `slot->storage` (64-byte aligned scratch storage).
- On `commit(slot, written_len)`: `res.commit(written_len)` publishes only the formatted byte range directly inside the shared ring.
- On `abort(slot)`: `res.cancel()` cancels an oversized first guess before re-reserving the exact formatted size (zero truncation).

---

## 4. Timeout, Backpressure, and Exhaustion Behavior

- `SinkIt(data, len)` returns immediately (`Status::Full`) if the ring lacks contiguous space for `len` bytes.
- `SinkIt(data, len, timeout)` uses `zeroring::RingNotifyBinding` to wait until space frees up or `timeout` elapses.
- When **every** downstream sink attached to `SinkAsyncWrapper` returns `Status::Full` and is flushed/removed:
  1. `IsExhausted()` becomes `true`.
  2. `error_handler` is notified with `Status::Full("All downstream sinks exhausted")`.
  3. All subsequent `SinkIt(...)` calls immediately return `Status::Full` without enqueuing stale bytes into the ring.
- `Flush()` waits up to the drain deadline for all currently queued records to reach downstream sinks, calls `Flush()` on every active downstream sink, and returns any downstream flush failure to the caller while also dispatching it to `error_handler`.

---

## 5. Stage 2 `DeferredBackend` Tuning & Benchmarking

`ulog::DeferredBackend<Queue>` (`include/ulog/deferred_backend.h`, target `ulog::async`) reuses the same `zeroring` queue family to move record formatting off the producer thread:

- **Queue sizing & notification**: `DeferredOptions::ring_capacity`, `num_shards`, and `notify_watermark_bytes` map directly to the underlying `zeroring::Options`. `enable_shrink_on_commit` is automatically enabled when supported by the queue so non-trivial argument alignment slack does not waste ring bytes.
- **Overflow control**:
  - `OverflowPolicy::kDrop` (default): non-blocking `try_reserve()`; dropped records from ring saturation or oversized frames increment the lock-free `backend().dropped_count()` counter (`DeferredOptions::error_handler` handles background consumer, sink write/flush/exhaustion, and frame decode/format errors).
  - `OverflowPolicy::kBlock`: waits up to `DeferredOptions::block_timeout` via `reserve_for()`, including retrying shard acquisition on `ShardedMpscRing` when all shards are temporarily occupied.
- **Benchmarking (`ULOG_BUILD_BENCHMARKS=ON`)**: Build and run `./build/bench/ulog_bench --suite=deferred --iters=50000` (or `--suite=all`) to compare Stage 1 (`TextBackend` + `SinkAsyncWrapper`) vs. Stage 2 (`DeferredLogger<Queue>`) latency and throughput across single- and multi-threaded producers.

