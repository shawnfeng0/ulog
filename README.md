# ulog

![Tests](https://github.com/ShawnFeng0/ulog/actions/workflows/tests.yml/badge.svg)

A library written in C/C ++ for printing logs of lightweight embedded devices.

## Platforms and Dependent

* Current version only supports unix-like platforms.
* The C core builds as strict C11. `LOGGER_TOKEN` / `LOGGER_MULTI_TOKEN` need C++11 or a GNU-style compiler (GCC/Clang); the other macros are portable.
* The file sinks, compression writers and `logroller` are C++17 and use [zeroring](https://github.com/shawnfeng0/zeroring) for the async queue.

## Features

* Different log levels (`TRACE`, `DEBUG`, `INFO`, `WARN`, `ERROR`, `FATAL`, `RAW`)
* Log color identification
* Print token (any basic type is automatically recognized and printed)
* Hex dump (print the hexadecimal content in the specified address)
* Statistics code running time
* C++17 `{fmt}` / `std::format` frontend (`ulog::fmt` / `ulog/ulog_fmt.h`)
* File sinks and async `zeroring` wrapper (`ulog::async`) with optional `zstd` / `gzip` / `LZ4` compression

## Quick Demo

### Code

```C++
#include "ulog/ulog.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static int put_str(void *user_data, const char *str) {
  user_data = user_data; // unused
#if defined(WIN32) || defined(__unix__) || defined(__APPLE__)
  return printf("%s", str);
#else
  return 0;  // Need to implement a function to put string
#endif
}

int main() {
  // Initial logger
  logger_set_user_data(ULOG_GLOBAL, NULL);
  logger_set_output_callback(ULOG_GLOBAL, put_str);

  double pi = 3.14159265;
  // Different log levels
  LOGGER_TRACE("PI = %.3f", pi);
  LOGGER_DEBUG("PI = %.3f", pi);
  LOGGER_INFO("PI = %.3f", pi);
  LOGGER_WARN("PI = %.3f", pi);
  LOGGER_ERROR("PI = %.3f", pi);
  LOGGER_FATAL("PI = %.3f", pi);
  LOGGER_RAW("PI = %.3f\r\n", pi);

  // Output debugging expression
  LOGGER_TOKEN(pi);
  LOGGER_TOKEN(50 * pi / 180);
  LOGGER_TOKEN(&pi);  // print address of pi

  char *text = (char *)"Ulog is a micro log library.";
  LOGGER_TOKEN((char *)text);

  // Hex dump
  LOGGER_HEX_DUMP(text, strlen(text), 16);

  // Output multiple tokens to one line
  time_t now = 1577259816;
  struct tm lt;
  localtime_r(&now, &lt);

  LOGGER_MULTI_TOKEN(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
  LOGGER_MULTI_TOKEN(lt.tm_wday, lt.tm_hour, lt.tm_min, lt.tm_sec);

  // Output execution time of some statements
  LOGGER_TIME_CODE(

      uint32_t n = 1000 * 1000; while (n--);

  );

  return 0;
}

```

### Output

![example](doc/figures/example.png)

## Build and integration into the project

```bash
git submodule add https://github.com/ShawnFeng0/ulog.git
```

1. As a submodule or [Download](https://github.com/ShawnFeng0/ulog/archive/master.zip) the entire project.

If you use CMake (recommended):

2. Configure the following in the `CMakeLists.txt` of the main project:

```cmake
add_subdirectory(ulog)
target_link_libraries(${PROJECT_NAME} PUBLIC ulog::ulog) # Pure C11 core
# Optional C++17 targets (when enabled via -DULOG_BUILD_FMT=ON / -DULOG_BUILD_ASYNC=ON):
# target_link_libraries(${PROJECT_NAME} PUBLIC ulog::fmt ulog::async)
```

Available CMake options (when consumed via `add_subdirectory`, `ULOG_BUILD_FMT`, `ULOG_BUILD_ASYNC`, `ULOG_BUILD_TOOLS`, and `ULOG_INSTALL` default to `OFF`; top-level builds default them to `ON`):

* `ULOG_BUILD_FMT`: build the C++17 `{fmt}` / `std::format` header-only target (`ulog::fmt`)
* `ULOG_BUILD_ASYNC`: build the C++17 async sink wrapper target (`ulog::async`, backed by `zeroring`)
* `ULOG_BUILD_TOOLS`: build the `logroller` CLI tool
* `ULOG_BUILD_TESTS` / `ULOG_BUILD_EXAMPLES`: build unit tests / example programs (both default `OFF`)
* `ULOG_INSTALL`: generate CMake install & package export rules
* `ULOG_LZ4_MEMORY_USAGE`: override LZ4 stream memory exponent (`10..14`, e.g. `12` builds liblz4 from source for smaller memory footprints)

or without CMake (pure C core only):

2. Add **ulog/include** to the include path of your project
3. Add **ulog/src/ulog.c** to the project's source file list

## Install (Optional, Only in Unix)

If you want to install this library system-wide, configure and install via CMake:

```bash
cmake -S . -B build
cmake --build build -j
sudo cmake --install build
```

Then consume it from another CMake project:

```cmake
find_package(ulog CONFIG REQUIRED)
target_link_libraries(${PROJECT_NAME} PRIVATE ulog::ulog)
# If installed with async / fmt targets enabled: ulog::async, ulog::fmt
```

## Document

* [How to use ulog to print logs(API usage overview)](doc/api_usage_overview.md)
* [Using zeroring in ulog: performance tuning & parameter trade-offs](doc/zeroring_tuning_guide.md)

## Extension tools

### logroller

[logroller](tools/logroller) is a command-line tool for circularly writing the output of other programs to some files via a pipe ("|").

It is built on ulog's file sinks (`SinkRotatingFile`) and an asynchronous queue from [zeroring](https://github.com/shawnfeng0/zeroring) (`SinkAsyncWrapper`), with optional zstd / gzip / lz4 compression.

Usage:

```bash
your_program | logroller --file-path /tmp/example/log.txt --file-size=100000 --max-files=3
```

See [logroller/README.md](tools/logroller/README.md) for all options.
