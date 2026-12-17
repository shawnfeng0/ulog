#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include <thread>
#include <vector>

#include <zeroring/core/notifier.h>
#include <zeroring/mpsc_ring.h>

#include "ulog/ulog.h"

namespace {

using Ring        = zeroring::MpscRing<std::byte>;
using Reservation = Ring::Reservation;

bool RingReserve(void *user_data, size_t requested_len, ulog::ReserveSlot *slot) {
  static_assert(sizeof(Reservation) <= sizeof(slot->storage) &&
                alignof(Reservation) <= alignof(std::max_align_t) &&
                offsetof(ulog::ReserveSlot, storage) % alignof(Reservation) == 0);
  auto *ring = static_cast<Ring *>(user_data);
  auto res   = Ring::Producer(*ring).try_reserve(requested_len);
  if (!res) {
    return false;
  }
  auto *placed = ::new (static_cast<void *>(slot->storage)) Reservation(std::move(res));
  const auto raw = placed->raw_bytes();
  slot->data     = raw.data;
  slot->capacity = raw.size;
  return true;
}

void RingCommit(void *, ulog::ReserveSlot *slot, size_t written_len) {
  auto *placed = std::launder(reinterpret_cast<Reservation *>(slot->storage));
  placed->commit(written_len);
  placed->~Reservation();
  slot->data     = nullptr;
  slot->capacity = 0;
}

void RingAbort(void *, ulog::ReserveSlot *slot) {
  auto *placed = std::launder(reinterpret_cast<Reservation *>(slot->storage));
  placed->cancel();
  placed->~Reservation();
  slot->data     = nullptr;
  slot->capacity = 0;
}

}  // namespace

int main() {
  zeroring::RingNotifyBinding notify_binding;
  zeroring::MpscOptions opt{};
  opt.capacity_bytes = 32768u;
  opt.notify_hooks   = notify_binding.hooks();
  opt.telemetry      = zeroring::TelemetryLevel::kDetailed;
  auto ring          = Ring::Create(opt);

  ulog::ReserveWriter writer{};
  writer.reserve              = RingReserve;
  writer.commit               = RingCommit;
  writer.abort                = RingAbort;
  writer.initial_reserve_hint = 256u;

  auto &logger = ulog::get_default_logger();
  logger.set_reserve_writer(writer, ring.get());
  logger.set_flush_callback([](void *user_data) {
    auto *r = static_cast<Ring *>(user_data);
    (void)r->flush();
  });

  std::thread consumer_thread([ring]() {
    Ring::Consumer cons(ring);
    while (!ring->is_closed()) {
      if (auto batch = cons.read_for(std::chrono::milliseconds(100))) {
        while (const auto chunk = batch.next()) {
          std::fwrite(chunk.data, 1u, chunk.size, stdout);
        }
        batch.release();
      }
    }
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
      const double pi = 3.14159265;
      ulog::debug("PI = {:.3f}", pi);
      ulog::raw(ulog::level::info, "PI = {:.3f}\r\n", pi);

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
    });
  }

  for (auto &t : producers) t.join();
  (void)ring->flush(std::chrono::seconds(2));
  ring->close();
  consumer_thread.join();
  return 0;
}
