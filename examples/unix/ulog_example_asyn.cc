#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <thread>
#include <vector>

#include <zeroring/core/notifier.h>
#include <zeroring/mpsc_ring.h>

#include "ulog/ulog.h"

int main() {
  zeroring::RingNotifyBinding notify_binding;
  zeroring::MpscOptions opt{};
  opt.capacity_bytes = 32768u;
  opt.notify_hooks = notify_binding.hooks();
  opt.telemetry = zeroring::TelemetryLevel::kDetailed;
  auto ring = zeroring::MpscRing<std::byte>::Create(opt);

  // Initial logger
  logger_set_user_data(ULOG_GLOBAL, ring.get());
  logger_set_output_callback(ULOG_GLOBAL, [](void *user_data, const char *str) {
    auto *r = static_cast<zeroring::MpscRing<std::byte> *>(user_data);
    zeroring::MpscRing<std::byte>::Producer prod(*r);
    const size_t len = std::strlen(str);
    return prod.try_write_bytes(str, len) ? static_cast<int>(len) : 0;
  });
  logger_set_flush_callback(ULOG_GLOBAL, [](void *user_data) {
    auto *r = static_cast<zeroring::MpscRing<std::byte> *>(user_data);
    (void)r->flush();
  });

  std::thread consumer_thread([ring]() {
    zeroring::MpscRing<std::byte>::Consumer cons(ring);
    while (!ring->is_closed()) {
      if (auto batch = cons.read_for(std::chrono::milliseconds(100))) {
        while (const auto chunk = batch.next()) {
          std::fwrite(chunk.data, 1u, chunk.size, stdout);
        }
        batch.release();
      }
    }
    // Drain any remaining messages after close().
    while (auto batch = cons.try_read()) {
      while (const auto chunk = batch.next()) {
        std::fwrite(chunk.data, 1u, chunk.size, stdout);
      }
      batch.release();
    }
    const auto st = ring->stats();
    std::printf("zeroring stats: committed=%llu, dropped=%llu\n",
                static_cast<unsigned long long>(st.commit_count),
                static_cast<unsigned long long>(st.reserve_fail));
  });

  std::vector<std::thread> producers;
  for (uint32_t i = 0u; i < 20u; ++i) {
    producers.emplace_back([]() {
      double pi = 3.14159265;
      LOGGER_DEBUG("PI = %.3f", pi);
      LOGGER_RAW("PI = %.3f\r\n", pi);

      // Output debugging expression
      LOGGER_TOKEN(pi);
      LOGGER_TOKEN(50 * pi / 180);
      LOGGER_TOKEN(&pi);  // print address of pi

      const char *text = "Ulog is a micro log library.";
      LOGGER_TOKEN(text);

      // Hex dump
      LOGGER_HEX_DUMP(text, std::strlen(text), 16);

      // Output multiple tokens to one line
      time_t now = 1577259816;
      struct tm lt{};
      localtime_r(&now, &lt);

      LOGGER_MULTI_TOKEN(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
      LOGGER_MULTI_TOKEN(lt.tm_wday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    });
  }

  for (auto &t : producers) t.join();
  (void)ring->flush(std::chrono::seconds(2));
  ring->close();
  consumer_thread.join();
  return 0;
}
