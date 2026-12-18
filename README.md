# ulog

[![build](https://github.com/ShawnFeng0/ulog/workflows/CI/badge.svg)](https://github.com/ShawnFeng0/ulog/actions)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

`ulog` is a modern C++17 logging library with an optional C11 bridge, zero-string-preprocessing dispatch, zero-copy async queue integration backed by [`zeroring`](https://github.com/ShawnFeng0/zeroring), orthogonal POSIX file writers, crash-resilient streaming compression, and a standalone [`logroller`](tools/logroller/README.md) CLI utility.

## Features

- **Zero-string-preprocessing C++17 core (`ulog::ulog`)**: Header-only `include/ulog/logger.h` (`include/ulog/ulog.h`) checks levels first, captures scalar `CallSite` and `RecordMeta` metadata, and formats with C++20 `std::format` when available or `{fmt}` (>= 9.0 system or fetched v11.1.4).
- **Binary-safe callbacks & zero-copy `ReserveWriter`**: Emits `(void* user_data, const void* data, size_t len)` directly, or writes formatted records straight into reserved queue slots via `ReserveWriter` with two-pass overflow handling.
- **Lock-free configuration hot-switching**: `set_level()`, `enable_output()`, `set_format()`, `enable_format()`, and `disable_format()` use `std::atomic` fields and can be updated safely while other threads log.
- **Optional thin C11 bridge (`ulog::c`)**: `src/ulog_c.cc` + `include/ulog/ulog_c.h` provide `logger_log`, `LOGGER_INFO`, `LOGGER_RAW`, `LOGGER_HEX_DUMP`, and `logger_create()` / `ULOG_GLOBAL`, forwarding into the C++ core.
- **Orthogonal file writers & crash-safe compression**:
  - `FileWriterPosix` (`FileWriterPosixOptions{buffer_size, sync_on_flush}`) plus compatibility wrappers `FileWriterBufferedIo` and `FileWriterUnbufferedIo`.
  - Pimpl-isolated compression writers (`ulog::file_zstd`, `ulog::file_deflate`, `ulog::file_lz4`) keep third-party headers private and flush bounded frames for partial recovery on sudden termination.
- **Result-based file sinks & explicit `ErrorHandler`**:
  - `SinkLimitSizeFile::Create(...)` and `SinkRotatingFile::Create(...)` return `ulog::Result<std::unique_ptr<...>>`.
  - `SinkRotatingFile` supports `kRename` (`log.1.txt`) and `kIncrement` (`log-1.txt` + `.latest`), file headers via `cb_file_head`, and `allow_split_oversized` (`true` by default) to split records exceeding `file_size`.
  - `SinkAsyncWrapper<Queue>::Create(AsyncOptions, ...)` binds [`zeroring`](https://github.com/ShawnFeng0/zeroring) queues (`SpscRing`, `MpscRing`, `ShardedMpscRing`, `MpmcRing`) with watermark batch wakeups, bounded `Flush()` / shutdown drain, explicit `ErrorHandler`, and `IsExhausted()` / `Status::Full` propagation when all downstream sinks exhaust.
- **`logroller` CLI tool**: Reads `stdin` into rotating logs with optional `--fsync`, `--zstd-compress`, `--gzip-compress`, and `--lz4-compress`.

## Quick Start

### C++17 Core

```cpp
#include <cstdio>
#include "ulog/ulog.h"

int main() {
  auto& log = ulog::get_default_logger();
  log.set_output_callback([](void* /*ud*/, const void* data, size_t len) -> int {
    return static_cast<int>(std::fwrite(data, 1, len, stdout));
  });

  ulog::info("Hello ulog {} + {}", "C++17", 2026);
  ulog::tokens(ulog::nv("pid", 42), ulog::nv("status", "ready"));

  const unsigned char payload[] = {0x48, 0x65, 0x6c, 0x6c, 0x6f};
  ulog::hex_dump(payload, sizeof(payload), 16, "payload");
  return 0;
}
```

### Rotating Async File Sink (`ulog::ulog` + `ulog::async`)

```cpp
#include <zeroring/mpsc_ring.h>
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/sink_async_wrapper.h"
#include "ulog/file/sink_rotating_file.h"
#include "ulog/ulog.h"

ulog::file::RotatingOptions rot_opt;
rot_opt.filename = "/var/log/app.log";
rot_opt.file_size = 1024 * 1024;
rot_opt.max_files = 8;

auto rot_res = ulog::file::SinkRotatingFile::Create(
    std::make_unique<ulog::file::FileWriterPosix>(
        ulog::file::FileWriterPosixOptions::Buffered(16 * 1024, /*sync_on_flush=*/false)),
    std::move(rot_opt));

ulog::file::AsyncOptions async_opt;
async_opt.fifo_size = 64 * 1024;
async_opt.max_flush_period = std::chrono::seconds(1);

auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
    async_opt, std::move(rot_res).value());
```

See [examples/unix/ulog_example_rotate_file.cc](examples/unix/ulog_example_rotate_file.cc) for a complete runnable setup.

### Stage 2 Deferred Logger (`ulog::async`)

```cpp
#include <zeroring/mpsc_ring.h>
#include "ulog/deferred_backend.h"

ulog::DeferredOptions def_opt;
def_opt.ring_capacity = 256 * 1024;
def_opt.max_flush_period = std::chrono::milliseconds(100);
def_opt.overflow_policy = ulog::OverflowPolicy::kBlock;

auto log_res = ulog::CreateDeferredLogger<zeroring::MpscRing<std::byte>>(
    def_opt, std::move(rot_res).value());
auto& log = *log_res.value();
log.info("deferred item={} value={:.2f}", 42, 3.14);
log.flush();
```

### Optional C11 Bridge (`ulog::c`)

```c
#include <stdio.h>
#include "ulog/ulog.h" /* In C translation units, includes ulog/ulog_c.h */

static int stdout_cb(void* user_data, const void* data, size_t len) {
  (void)user_data;
  return (int)fwrite(data, 1, len, stdout);
}

int main(void) {
  logger_set_output_callback(ULOG_GLOBAL, stdout_cb);
  LOGGER_INFO("Hello from C11: %d", 123);
  return 0;
}
```

## Build & Integration

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Run tests:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DULOG_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Run benchmarks:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DULOG_BUILD_BENCHMARKS=ON
cmake --build build -j --target ulog_bench
./build/bench/ulog_bench --iters=50000
```

### CMake Targets

| Target | Alias | Purpose |
| --- | --- | --- |
| `ulog` | `ulog::ulog` | Header-only C++17 logging core (`std::format` in C++20+ or `{fmt}`), file sinks, `FileWriterPosix`, `Status`/`Result`/`ErrorHandler` |
| `ulog_fmt` | `ulog::fmt` | Compatibility interface alias forwarding to `ulog::ulog` |
| `ulog_c` | `ulog::c` | Optional thin `extern "C"` bridge (`ULOG_BUILD_C_BRIDGE=ON`) |
| `ulog_async` | `ulog::async` | Header-only async sink wrapper (`SinkAsyncWrapper`) and Stage 2 deferred logger (`DeferredBackend`) backed by `zeroring::zeroring` + `Threads::Threads` |
| `ulog_file_zstd` | `ulog::file_zstd` | `FileWriterZstd` Pimpl target (`ULOG_WITH_ZSTD`) |
| `ulog_file_deflate` | `ulog::file_deflate` | `FileWriterDeflate` Pimpl gzip target (`ULOG_WITH_ZLIB`) |
| `ulog_file_lz4` | `ulog::file_lz4` | `FileWriterLz4` Pimpl LZ4 frame target (`ULOG_WITH_LZ4`) |

### CMake Options

| Option | Default | Description |
| --- | --- | --- |
| `ULOG_BUILD_C_BRIDGE` | `ON` | Build `ulog::c` thin C bridge |
| `ULOG_BUILD_ASYNC` | `ULOG_TOP_LEVEL` | Build `ulog::async` target (requires `zeroring`) |
| `ULOG_BUILD_TOOLS` | `ULOG_TOP_LEVEL` | Build CLI tools (`logroller`) |
| `ULOG_BUILD_TESTS` | `OFF` | Build unit and regression tests |
| `ULOG_BUILD_BENCHMARKS` | `OFF` | Build self-contained benchmark binary (`bench/ulog_bench`) |
| `ULOG_BUILD_EXAMPLES` | `OFF` | Build example binaries |
| `ULOG_WITH_ZSTD` | `ULOG_TOP_LEVEL` | Build `ulog::file_zstd` |
| `ULOG_WITH_ZLIB` | `ULOG_TOP_LEVEL` | Build `ulog::file_deflate` |
| `ULOG_WITH_LZ4` | `ULOG_TOP_LEVEL` | Build `ulog::file_lz4` |
| `ULOG_INSTALL` | `ULOG_TOP_LEVEL` | Generate CMake install/export rules (`find_package(ulog)`) |
| `ULOG_FMT_PREFER_STD_FORMAT` | `ON` | Prefer `<format>` when compiling as C++20 or newer |
| `ULOG_USE_SIBLING_ZERORING` | `OFF` | Use sibling `../zeroring` source checkout when present |
| `ULOG_ZERORING_LOCAL_PATH` | `""` | Explicit path to a local `zeroring` checkout |
| `ULOG_LZ4_MEMORY_USAGE` | `14` | LZ4 memory log2 exponent (`10..20`); values != `14` compile bundled LZ4 source |

## Documentation

- [API Usage Overview](doc/api_usage_overview.md)
- [Zeroring Tuning Guide](doc/zeroring_tuning_guide.md)
- [logroller CLI Manual](tools/logroller/README.md)
