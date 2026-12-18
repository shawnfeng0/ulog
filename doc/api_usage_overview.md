# ulog API Usage Overview

## 1. Headers & Layering

| Header | Role |
| --- | --- |
| `ulog/ulog.h` | Public entry point: includes `ulog/logger.h` in C++, `ulog/ulog_c.h` in C |
| `ulog/logger.h` | C++17 `BasicLogger<Backend>`, `TextBackend`, `ReserveWriter`, free helpers (`ulog::info`, `ulog::tokens`, `ulog::hex_dump`, `ulog::time_code`) |
| `ulog/deferred_backend.h` | Stage 2 `DeferredBackend<Queue>`, `DeferredLogger<Queue>`, `DeferredOptions`, `OverflowPolicy`, `CreateDeferredLogger` (target `ulog::async`) |
| `ulog/ulog_c.h` | Optional `extern "C"` bridge (`ULOG_GLOBAL`, `logger_create`, `logger_log`, `LOGGER_*` macros) |
| `ulog/platform.h` | Time, PID/TID, and `localtime_safe()` hooks (`ULOG_CUSTOM_PLATFORM` overrideable) |
| `ulog/status.h` | Value-type error/state class (`Status::OK`, `IOError`, `Full`, `InvalidArgument`, `Corruption`, ...) |
| `ulog/result.h` | Move-aware `Result<T>` holding either `T` or non-OK `Status` |
| `ulog/error_handler.h` | `ErrorHandler` callback (`std::function<void(const Status&)>`), `DefaultErrorHandler`, `IgnoreErrorHandler`, `ReportError` |
| `ulog/file/file_writer_*.h` | `FileWriterPosix` (+ `FileWriterBufferedIo`/`FileWriterUnbufferedIo` aliases) and Pimpl compressors (`FileWriterZstd`, `FileWriterDeflate`, `FileWriterLz4`) |
| `ulog/file/sink_*.h` | `SinkBase`, `SinkLimitSizeFile`, `SinkRotatingFile`, and `SinkAsyncWrapper<Queue>` |

---

## 2. C++17 Core (`ulog::ulog`)

### Free Logging Functions & `Logger`

The global instance is accessed via `ulog::get_default_logger()`, and free functions forward directly to it:

- `ulog::trace(...)`, `ulog::debug(...)`, `ulog::info(...)`, `ulog::warn(...)`, `ulog::error(...)`, `ulog::fatal(...)`
  - Uses `{fmt}` or C++20 `std::format` format-string compile-time checks (`ULOG_FMT_USE_STD`).
  - Automatically captures source location (`__builtin_FILE()`, `__builtin_LINE()`, `__builtin_FUNCTION()`).
  - Performs **zero string formatting** when disabled by level or output state (`is_enabled(lvl)` checks atomics first).
- `ulog::raw(level, fmt_str, args...)` and `ulog::raw_bytes(level, data, len)` / `ulog::raw_bytes(level, sv)` emit unprefixed text or binary payloads.
- Structured debugging helpers:
  - `ulog::token("name", value)`
  - `ulog::tokens(ulog::nv("a", a), ulog::nv("b", b), ...)`
  - `ulog::hex_dump(data, len, width = 16, label = "data")` / `ulog::hex_dump_raw(...)`
  - `ulog::time_code("label", [&] { ... })`

### Output Callbacks & Zero-Copy `ReserveWriter`

Every formatted record or raw payload goes to either:

1. **Binary-safe callback**:
   ```cpp
   using OutputCallback = int (*)(void* user_data, const void* data, size_t len);
   using FlushCallback  = void (*)(void* user_data);

   log.set_output_callback(my_write_cb, my_user_data);
   log.set_flush_callback(my_flush_cb);
   ```
   Returning `> 0` indicates success; returning `<= 0` aborts multi-line `hex_dump_raw()` output (`"hex dump is break!\n"`).

2. **Zero-copy `ReserveWriter`**:
   ```cpp
   ulog::ReserveWriter rw{};
   rw.reserve = [](void* ud, size_t req, ulog::ReserveSlot* slot) -> bool { ... };
   rw.commit  = [](void* ud, ulog::ReserveSlot* slot, size_t len) { ... };
   rw.abort   = [](void* ud, ulog::ReserveSlot* slot) { ... };
   rw.initial_reserve_hint = 256;

   log.set_reserve_writer(rw, my_user_data);
   ```
   `TextBackend` reserves `initial_reserve_hint`, formats directly into `slot.data`, commits if `needed <= slot.capacity`, or aborts and re-reserves exact `needed` bytes with zero truncation.

---

## 3. Thread-Safety Contract

1. **Hot-path atomic controls (thread-safe across concurrent loggers)**:
   - `set_level()`, `get_level()`, `enable_output()`, `is_output_enabled()`, `set_format()`, `format()`, `enable_format()`, `disable_format()`, `check_format()`, `is_enabled()`, and log sequence numbering (`log_num_`) use lock-free `std::atomic` operations.
2. **Backend wiring & callbacks (configure during initialization)**:
   - `set_user_data()`, `set_output_callback()`, `set_reserve_writer()`, and `set_flush_callback()` are **not** mutex-protected against concurrent logging. Install callbacks before spawning worker threads, and ensure your callback/writer itself is thread-safe if multiple threads log concurrently.
3. **Platform hooks (`ULOG_CUSTOM_PLATFORM`)**:
   - POSIX builds use `clock_gettime`, `getpid()`, kernel TID (`syscall(SYS_gettid)` / `pthread_mach_thread_np`), and `localtime_r`. Defining `ULOG_CUSTOM_PLATFORM` delegates to five `extern "C"` hooks declared in `include/ulog/platform.h`.

---

## 4. Optional C11 Bridge (`ulog::c`)

Include `ulog/ulog.h` in `.c` files (or `ulog/ulog_c.h` in `.cc` files) and link `ulog::c`:

- Global logger handle: `ULOG_GLOBAL` (`ulog_default_logger()`, shared with `ulog::get_default_logger()`).
- Dynamic loggers: `logger_create()`, `logger_destroy(&logger)`.
- Callbacks: `typedef int (*ulog_output_callback)(void* user_data, const void* data, size_t len);` and `logger_set_output_callback(logger, cb)`.
- Format flags: `ULOG_F_COLOR`, `ULOG_F_NUMBER`, `ULOG_F_TIME`, `ULOG_F_PROCESS_ID`, `ULOG_F_LEVEL`, `ULOG_F_FILE_LINE`, `ULOG_F_FUNCTION`.
- Macros: `LOGGER_TRACE`, `LOGGER_DEBUG`, `LOGGER_INFO`, `LOGGER_WARN`, `LOGGER_ERROR`, `LOGGER_FATAL`, `LOGGER_RAW`, `LOGGER_HEX_DUMP` (and `LOGGER_LOCAL_*` variants).

---

## 5. `Status`, `Result<T>`, and `ErrorHandler`

- `ulog::Result<T>` (`include/ulog/result.h`) wraps factory results without exceptions: check `.ok()` / `static_cast<bool>(res)`, read error via `.status()`, or move value via `std::move(res).value()`.
- `ulog::ErrorHandler` (`include/ulog/error_handler.h`) handles asynchronous errors where no caller stack exists:
  - `nullptr` falls back to `DefaultErrorHandler` (logs to `stderr`).
  - `ulog::IgnoreErrorHandler` silences asynchronous diagnostics explicitly.
  - Any callable `void(const Status&)` receives background write/flush/removal errors from `SinkAsyncWrapper`.

---

## 6. File Writers & Compression

### `FileWriterPosix` (Orthogonal Buffering + Sync)

`FileWriterPosix` (`include/ulog/file/file_writer_posix.h`) replaces separate buffered/unbuffered implementations with two orthogonal options:

```cpp
struct FileWriterPosixOptions {
  size_t buffer_size = 16 * 1024;  // 0 = unbuffered POSIX ::write()
  bool sync_on_flush = false;      // true = call ::fsync(fd) on Flush()
};
```

Helpers: `FileWriterPosixOptions::Buffered(buf_size, sync_on_flush)` and `FileWriterPosixOptions::Unbuffered(sync_on_flush)`.  
`FileWriterBufferedIo` and `FileWriterUnbufferedIo` remain as thin forwarding wrappers for compatibility.

### Pimpl Streaming Compressors

All three compressors wrap an underlying `std::unique_ptr<FileWriterBase>` (typically `FileWriterPosix`):

- `FileWriterZstd` (`ulog::file_zstd`, presets `Min`, `Low`, `Balanced`, `High`): `ZSTD_btlazy2` small-window compression with frame boundary recovery (`max_frame_in`).
- `FileWriterDeflate` (`ulog::file_deflate`, presets `Tiny`, `Min`, `Low`, `Balanced`, `High`): gzip member stream (`zcat` compatible).
- `FileWriterLz4` (`ulog::file_lz4`, presets `Tiny`, `Low`, `Balanced`, `High`): linked-block `.lz4` frame (`lz4 -d` / `lz4cat` compatible); lowest RAM option (`~11KB+` with `-DULOG_LZ4_MEMORY_USAGE=12`).

---

## 7. File Sinks

`SinkBase` (`include/ulog/file/sink_base.h`) defines two pure virtual methods:
```cpp
virtual Status SinkIt(const void* data, size_t len) = 0;
virtual Status Flush() = 0;
```

### `SinkLimitSizeFile`

```cpp
auto res = ulog::file::SinkLimitSizeFile::Create(
    std::make_unique<ulog::file::FileWriterPosix>(), "/tmp/out.log", 1024 * 1024);
```
Rejects `writer == nullptr`, empty `filename`, or `file_size == 0` via `Result`. Writes up to `file_size` and returns `Status::Full` once capacity is reached.

### `SinkRotatingFile`

```cpp
ulog::file::RotatingOptions opt;
opt.filename = "/var/log/service.log";
opt.file_size = 1024 * 1024;
opt.max_files = 8;
opt.rotate_on_open = false;
opt.rotation_strategy = ulog::file::kRename;  // or ulog::file::kIncrement
opt.cb_file_head = nullptr;
opt.allow_split_oversized = true;             // splits oversized records across rotated files

auto res = ulog::file::SinkRotatingFile::Create(std::move(writer), std::move(opt));
```
- Rejects `cb_file_head` outputs whose byte size `>= file_size` at `Create()` time.
- When `allow_split_oversized == true` (default), records larger than `file_size` are split across fresh rotated files (including compressed writers via adaptive size halving); when `false`, `SinkIt` returns a non-`Full` error without poisoning subsequent smaller records.

### `SinkAsyncWrapper<Queue>`

```cpp
ulog::file::AsyncOptions opt;
opt.fifo_size = 64 * 1024;
opt.max_flush_period = std::chrono::seconds(1);
opt.notify_watermark_bytes = 0;
opt.enable_shrink_on_commit = false;
opt.num_shards = 0;                  // forwarded to zeroring::ShardedMpscRing when supported
opt.error_handler = my_handler;      // defaults to stderr when nullptr

auto res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
    opt, std::move(sink1), std::move(sink2));
```
- Exposes both `SinkIt(data, len)` (inherit override, non-blocking fail with `Status::Full` on ring saturation) and `SinkIt(data, len, timeout)` (waits for queue space up to `timeout` using `zeroring::RingNotifyBinding`).
- `CreateProducer()` returns a queue producer handle (`zeroring::MpscRing::Producer`, `zeroring::SpscRing::Producer`, etc.) for zero-copy `reserve()`/`commit()`/`cancel()` workflows.
- If every attached downstream sink reports `Status::Full`, each full sink is flushed and removed; once none remain, `IsExhausted()` returns `true` and future `SinkIt(...)` calls immediately return `Status::Full("All downstream sinks exhausted")`.

---

## 8. Stage 2 Deferred Formatting (`DeferredBackend<Queue>`, `ulog::async`)

`include/ulog/deferred_backend.h` defines `ulog::DeferredBackend<Queue>`, the alias `ulog::DeferredLogger<Queue> = ulog::BasicLogger<ulog::DeferredBackend<Queue>>`, `ulog::OverflowPolicy` (`kDrop` / `kBlock`), `ulog::DeferredOptions`, and factory overloads `ulog::CreateDeferredLogger<Queue>(...)`.

Unlike Stage 1 (`TextBackend` + `SinkAsyncWrapper`), `log(...)` (`trace`/`debug`/`info`/`warn`/`error`/`fatal`/`raw`) copies format string bytes, `RecordMeta` (timestamp/level/flags), `SourceLocation`, and deep-copied arguments into a reserved `zeroring` slot on the producer thread so the single dedicated consumer thread executes `{fmt}`/`std::format`, `localtime_r`, and ANSI formatting identically to `TextBackend`, while `hex_dump`/`tokens`/`raw_bytes` enqueue pre-formatted or raw bytes via `emit_raw` off the sink I/O path.

```cpp
#include <zeroring/mpsc_ring.h>
#include "ulog/deferred_backend.h"

ulog::DeferredOptions opt;
opt.ring_capacity = 256 * 1024;
opt.max_flush_period = std::chrono::milliseconds(100);
opt.overflow_policy = ulog::OverflowPolicy::kBlock;
opt.block_timeout = std::chrono::milliseconds(50);
opt.error_handler = ulog::IgnoreErrorHandler;

auto log_res = ulog::CreateDeferredLogger<zeroring::MpscRing<std::byte>>(
    opt, std::move(rotating_sink));
auto& log = *log_res.value();
log.info("sensor={} temp={:.2f}", sensor_name, celsius);
log.flush();
```

- Compiles cleanly under `-fno-exceptions -fno-rtti`, `zeroring::SpscRing`, `zeroring::MpscRing`, `zeroring::ShardedMpscRing`, and `zeroring::MpmcRing`.
- `level::fatal` automatically drains via `flush()` before returning so crash-adjacent logs reach downstream callbacks/sinks.
- Drops caused by ring saturation or oversized frames increment `backend().dropped_count()` (lock-free atomic counter), while background sink write/flush/exhaustion and deferred-frame decode/format errors are reported via `opt.error_handler`.

