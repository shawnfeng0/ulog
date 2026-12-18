#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "ulog/error_handler.h"
#include "ulog/file/file.h"
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/sink_limit_size_file.h"
#include "ulog/file/sink_rotating_file.h"
#include "ulog/result.h"
#include "ulog/ulog.h"

#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wunused-parameter"
#elif defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include <zeroring/mpsc_ring.h>
#include "ulog/deferred_backend.h"
#include "ulog/file/sink_async_wrapper.h"
#if defined(__clang__)
#  pragma clang diagnostic pop
#elif defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#  error "no_exceptions_test.cc must be compiled with exceptions disabled"
#endif
#if defined(__GXX_RTTI) || defined(__cpp_rtti)
#  error "no_exceptions_test.cc must be compiled with RTTI disabled"
#endif

namespace {

int RemoveDirTree(const std::string& dir) {
  return std::system(("rm -rf \"" + dir + "\"").c_str());
}

}  // namespace

int main() {
  char tmpl[] = "/tmp/ulog_noexc_XXXXXX";
  const char* tmp = ::mkdtemp(tmpl);
  if (!tmp) return 1;
  const std::string dir(tmp);

  // 1. Core C++17 Logger + OutputCallback
  std::string captured;
  ulog::Logger logger;
  logger.set_format(ulog::kFormatLevel);
  logger.set_output_callback(
      [](void* ud, const void* data, size_t len) -> int {
        static_cast<std::string*>(ud)->append(static_cast<const char*>(data), len);
        return static_cast<int>(len);
      },
      &captured);
  logger.info("noexc {}", 123);
  if (captured != "I noexc 123\n") {
    RemoveDirTree(dir);
    return 2;
  }

  // 2. Result<T> value + error propagation
  auto bad_lim = ulog::file::SinkLimitSizeFile::Create(nullptr, dir + "/bad.log", 16);
  if (bad_lim.ok() || !bad_lim.status().IsInvalidArgument()) {
    RemoveDirTree(dir);
    return 3;
  }

  auto lim_res = ulog::file::SinkLimitSizeFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Unbuffered()),
      dir + "/lim.log", 5);
  if (!lim_res.ok()) {
    RemoveDirTree(dir);
    return 4;
  }
  auto lim = std::move(lim_res).value();
  if (!lim->SinkIt("12345", 5).ok() || !lim->SinkIt("x", 1).IsFull() || !lim->Flush().ok()) {
    RemoveDirTree(dir);
    return 5;
  }

  // 3. SinkRotatingFile + SinkAsyncWrapper
  ulog::file::RotatingOptions rot_opt;
  rot_opt.filename = dir + "/rot.log";
  rot_opt.file_size = 64;
  rot_opt.max_files = 3;
  rot_opt.rotation_strategy = ulog::file::kIncrement;
  auto rot_res = ulog::file::SinkRotatingFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(ulog::file::FileWriterPosixOptions::Buffered(256, false)),
      std::move(rot_opt));
  if (!rot_res.ok()) {
    RemoveDirTree(dir);
    return 6;
  }

  ulog::file::AsyncOptions async_opt;
  async_opt.fifo_size = 8 * 1024;
  async_opt.max_flush_period = std::chrono::milliseconds(20);
  async_opt.error_handler = ulog::IgnoreErrorHandler;
  auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
      async_opt, std::move(rot_res).value());
  if (!async_res.ok()) {
    RemoveDirTree(dir);
    return 7;
  }
  auto async_sink = std::move(async_res).value();
  if (!async_sink->SinkIt("hello async\n", 12).ok() || !async_sink->Flush().ok()) {
    RemoveDirTree(dir);
    return 8;
  }
  async_sink.reset();

  // 4. Stage 2 DeferredBackend under -fno-exceptions -fno-rtti
  {
    std::string def_out;
    ulog::DeferredOptions def_opt;
    def_opt.ring_capacity = 16u * 1024u;
    def_opt.max_flush_period = std::chrono::milliseconds(20);
    def_opt.error_handler = ulog::IgnoreErrorHandler;
    def_opt.user_data = &def_out;
    def_opt.output_cb = [](void* ud, const void* d, size_t len) -> int {
      static_cast<std::string*>(ud)->append(static_cast<const char*>(d), len);
      return static_cast<int>(len);
    };
    auto def_res = ulog::CreateDeferredLogger<zeroring::MpscRing<std::byte>>(def_opt);
    if (!def_res.ok()) {
      RemoveDirTree(dir);
      return 9;
    }
    auto def_log = std::move(def_res).value();
    def_log->set_format(ulog::kFormatLevel);
    def_log->info("noexc deferred {}", 456);
    def_log->flush();
    if (def_out != "I noexc deferred 456\n") {
      RemoveDirTree(dir);
      return 10;
    }
  }

  RemoveDirTree(dir);
  return 0;
}
