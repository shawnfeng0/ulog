#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

#include <zeroring/mpsc_ring.h>

#include "ulog/error.h"
#include "ulog/file/file_writer_buffered_io.h"
#include "ulog/file/sink_async_wrapper.h"
#include "ulog/file/sink_limit_size_file.h"
#include "ulog/file/sink_rotating_file.h"
#include "ulog/ulog.h"

static void OutputFunc() {
  ulog::time_code("log_batch", []() {
    for (int i = 0; i < 10; ++i) {
      const double pi = 3.14159265;
      ulog::debug("PI = {:.3f}", pi);
      ulog::error("Error log test");

      ulog::token("pi", pi);
      ulog::token("deg", 50.0 * pi / 180.0);
      ulog::token("&pi", &pi);

      const char *text = "Ulog is a micro log library.";
      ulog::token("text", text);
      ulog::hex_dump(text, std::strlen(text), 16, "text");

      const std::time_t now = 1577259816;
      std::tm lt{};
      ulog::platform::localtime_safe(now, &lt);

      ulog::tokens(ulog::nv("year", lt.tm_year + 1900),
                   ulog::nv("mon", lt.tm_mon + 1),
                   ulog::nv("mday", lt.tm_mday));
      ulog::tokens(ulog::nv("wday", lt.tm_wday),
                   ulog::nv("hour", lt.tm_hour),
                   ulog::nv("min", lt.tm_min),
                   ulog::nv("sec", lt.tm_sec));
    }
  });
}

int main() {
  std::unique_ptr<ulog::file::FileWriterBase> file_writer = std::make_unique<ulog::file::FileWriterBufferedIo>();
  std::unique_ptr<ulog::file::SinkBase> rotating_file = std::make_unique<ulog::file::SinkRotatingFile>(
      std::move(file_writer), "/tmp/ulog/test.txt", 100 * 1024, 5, true, ulog::file::kRename, [] {
        std::string file_head = "This is ulog lib file head.\n";
        return std::vector(file_head.begin(), file_head.end());
      });

  const auto [basename, ext] = ulog::file::SplitByExtension("/tmp/ulog/test.txt");
  std::unique_ptr<ulog::file::SinkBase> limit_size_file = std::make_unique<ulog::file::SinkLimitSizeFile>(
      std::make_unique<ulog::file::FileWriterBufferedIo>(), basename + "-head" + ext, 10 * 1024);
  ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>> async_rotate(65536 * 2, std::chrono::seconds{1},
                                                                           std::move(rotating_file),
                                                                           std::move(limit_size_file));

  auto &logger = ulog::get_default_logger();
  logger.enable_format(ulog::kFormatNumber);
  logger.set_output_callback(
      [](void *user_data, const void *data, size_t len) -> int {
        std::fwrite(data, 1u, len, stdout);
        auto &async = *static_cast<decltype(&async_rotate)>(user_data);
        return async.SinkIt(data, len) ? static_cast<int>(len) : 0;
      },
      &async_rotate);
  logger.set_flush_callback([](void *user_data) {
    auto &async = *static_cast<decltype(&async_rotate)>(user_data);
    const auto status = async.Flush();
    if (!status) {
      ULOG_ERROR("Failed to flush file: %s", status.ToString().c_str());
    }
  });

  std::vector<std::thread> threads;
  uint32_t num_threads = 10;
  while (num_threads--) threads.emplace_back(OutputFunc);
  for (auto &thread : threads) thread.join();

  return 0;
}
