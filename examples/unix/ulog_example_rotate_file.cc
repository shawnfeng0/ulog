#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

#include <zeroring/mpsc_ring.h>

#include "ulog/file/file_writer_posix.h"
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
  auto file_writer = std::make_unique<ulog::file::FileWriterPosix>();

  ulog::file::RotatingOptions rot_opt{};
  rot_opt.filename = "/tmp/ulog/test.txt";
  rot_opt.file_size = 100 * 1024;
  rot_opt.max_files = 5;
  rot_opt.rotate_on_open = true;
  rot_opt.rotation_strategy = ulog::file::kRename;
  rot_opt.cb_file_head = [] {
    std::string file_head = "This is ulog lib file head.\n";
    return std::vector(file_head.begin(), file_head.end());
  };

  auto rot_res = ulog::file::SinkRotatingFile::Create(std::move(file_writer), std::move(rot_opt));
  if (!rot_res) {
    std::fprintf(stderr, "Failed to create rotating file sink: %s\n", rot_res.status().ToString().c_str());
    return 1;
  }

  const auto [basename, ext] = ulog::file::SplitByExtension("/tmp/ulog/test.txt");
  auto limit_res = ulog::file::SinkLimitSizeFile::Create(
      std::make_unique<ulog::file::FileWriterPosix>(), basename + "-head" + ext, 10 * 1024);
  if (!limit_res) {
    std::fprintf(stderr, "Failed to create limit-size file sink: %s\n", limit_res.status().ToString().c_str());
    return 1;
  }

  ulog::file::AsyncOptions async_opt{};
  async_opt.fifo_size = 65536 * 2;
  async_opt.max_flush_period = std::chrono::seconds{1};
  auto async_res = ulog::file::SinkAsyncWrapper<zeroring::MpscRing<std::byte>>::Create(
      async_opt, std::move(rot_res).value(), std::move(limit_res).value());
  if (!async_res) {
    std::fprintf(stderr, "Failed to create async sink wrapper: %s\n", async_res.status().ToString().c_str());
    return 1;
  }
  auto async_rotate = std::move(async_res).value();

  auto &logger = ulog::get_default_logger();
  logger.enable_format(ulog::kFormatNumber);
  logger.set_output_callback(
      [](void *user_data, const void *data, size_t len) -> int {
        std::fwrite(data, 1u, len, stdout);
        auto *async = static_cast<decltype(async_rotate.get())>(user_data);
        return async->SinkIt(data, len) ? static_cast<int>(len) : 0;
      },
      async_rotate.get());
  logger.set_flush_callback([](void *user_data) {
    auto *async = static_cast<decltype(async_rotate.get())>(user_data);
    const auto status = async->Flush();
    if (!status) {
      std::fprintf(stderr, "Failed to flush file: %s\n", status.ToString().c_str());
    }
  });

  std::vector<std::thread> threads;
  uint32_t num_threads = 10;
  while (num_threads--) threads.emplace_back(OutputFunc);
  for (auto &thread : threads) thread.join();

  logger.set_output_callback(ulog::TextBackend::default_output, nullptr);
  logger.set_flush_callback(nullptr);
  return 0;
}
