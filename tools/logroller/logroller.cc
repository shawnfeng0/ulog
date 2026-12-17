#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <cctype>
#include <cstdlib>
#include <map>
#include <sstream>

#include <zeroring/spsc_ring.h>

#include "cmdline.h"
#include "ulog/file/file_writer_buffered_io.h"
#include "ulog/file/file_writer_unbuffered_io.h"
#include "ulog/file/file_writer_deflate.h"
#include "ulog/file/file_writer_lz4.h"
#include "ulog/file/file_writer_zstd.h"
#include "ulog/file/sink_async_wrapper.h"
#include "ulog/file/sink_limit_size_file.h"
#include "ulog/file/sink_rotating_file.h"

static volatile sig_atomic_t g_stop = 0;

static bool HasSuffix(const std::string &s, const std::string &suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static unsigned long long ParseNumber(const std::string &str, size_t *used, const char *what) {
  if (str.empty() || !std::isdigit(static_cast<unsigned char>(str[0]))) {
    throw std::invalid_argument(std::string("invalid ") + what + ": '" + str + "'");
  }
  return std::stoull(str, used);  // throws std::out_of_range on overflow
}

static unsigned long long to_bytes(const std::string &size_str) {
  size_t i = 0;
  const auto size = ParseNumber(size_str, &i, "size");

  std::string unit = size_str.substr(i);
  std::transform(unit.begin(), unit.end(), unit.begin(), ::tolower);

  int shift = 0;
  if (unit.empty() || unit == "b") shift = 0;
  else if (unit == "k" || unit == "kb" || unit == "kib") shift = 10;
  else if (unit == "m" || unit == "mb" || unit == "mib") shift = 20;
  else if (unit == "g" || unit == "gb" || unit == "gib") shift = 30;
  else throw std::invalid_argument("unknown size unit in '" + size_str + "'");

  if (shift > 0 && size > (std::numeric_limits<unsigned long long>::max() >> shift)) {
    throw std::out_of_range("size too large: '" + size_str + "'");
  }
  return size << shift;
}

static std::chrono::milliseconds to_chrono_time(const std::string &time_str) {
  size_t i = 0;
  const auto size = ParseNumber(time_str, &i, "time");

  std::string unit = time_str.substr(i);
  std::transform(unit.begin(), unit.end(), unit.begin(), ::tolower);

  constexpr auto kMax = static_cast<unsigned long long>(std::numeric_limits<int32_t>::max());
  if (size > kMax) throw std::out_of_range("time too large: '" + time_str + "'");
  const auto n = static_cast<long long>(size);

  if (unit == "ms") return std::chrono::milliseconds{n};
  if (unit.empty() || unit == "s" || unit == "sec") return std::chrono::seconds{n};
  if (unit == "min") return std::chrono::minutes{n};
  if (unit == "hour") return std::chrono::hours{n};
  throw std::invalid_argument("unknown time unit in '" + time_str + "'");
}

static std::map<std::string, std::string> ParseParametersMapImpl(const std::string &input) {
  std::map<std::string, std::string> params;
  std::string item;
  std::stringstream ss(input);

  while (std::getline(ss, item, ',')) {
    const std::size_t pos = item.find('=');
    if (pos == std::string::npos || pos == 0) {
      throw std::invalid_argument("malformed parameter '" + item + "' (expected key=value)");
    }
    params[item.substr(0, pos)] = item.substr(pos + 1);
  }

  return params;
}

static std::map<std::string, std::string> ParseParametersMap(const std::string &input,
                                                             std::initializer_list<const char *> allowed_keys) {
  auto params = ParseParametersMapImpl(input);
  for (const auto &kv : params) {
    if (std::none_of(allowed_keys.begin(), allowed_keys.end(), [&](const char *k) { return kv.first == k; })) {
      throw std::invalid_argument("unknown parameter key '" + kv.first + "'");
    }
  }
  return params;
}

static int ParseInt(const std::string &v, const char *key) {
  size_t used = 0;
  const int r = std::stoi(v, &used);
  if (used != v.size()) throw std::invalid_argument(std::string("invalid integer for ") + key + ": '" + v + "'");
  return r;
}

// Ref: android logcat
// Lower priority and set to batch scheduling
static void SetupSchedulingPolicy() {
#if defined(__linux__)
  constexpr sched_param param = {};
  if (sched_setscheduler(0, SCHED_BATCH, &param) < 0) {
    ULOG_ERROR("failed to set to batch scheduler\n");
  }
#endif

  constexpr int PRIORITY_BACKGROUND = 10;

  if (setpriority(PRIO_PROCESS, 0, PRIORITY_BACKGROUND) < 0) {
    ULOG_ERROR("failed set to priority\n");
  }
}

static int RunMain(const int argc, char *argv[]) {
  gengetopt_args_info args_info{};

  if (cmdline_parser(argc, argv, &args_info) != 0) exit(1);

  if (args_info.zstd_compress_flag + args_info.gzip_compress_flag + args_info.lz4_compress_flag > 1) {
    fprintf(stderr, "logroller: only one of --zstd-compress/--gzip-compress/--lz4-compress may be given\n");
    return 1;
  }
  if (args_info.max_files_arg < 1) {
    fprintf(stderr, "logroller: --max-files must be >= 1\n");
    return 1;
  }

  SetupSchedulingPolicy();

  const auto fifo_size = std::max(to_bytes(args_info.fifo_size_arg), 16ULL * 1024);
  const auto max_flush_period = to_chrono_time(args_info.flush_interval_arg);
  const auto rotation_strategy = std::string(args_info.rotation_strategy_arg) == "incremental"
                                     ? ulog::file::RotationStrategy::kIncrement
                                     : ulog::file::RotationStrategy::kRename;
  std::string filename = args_info.file_path_arg;

  std::unique_ptr<ulog::file::FileWriterBase> file_writer;
  // Zstd compression
  if (args_info.zstd_compress_flag) {
    // Append .zst extension if not present
    std::string basename, ext;
    std::tie(basename, ext) = ulog::file::SplitByExtension(filename);
    if (!HasSuffix(filename, ".zst")) filename += ".zst";

    // Parse zstd parameters: start from a preset, then override individual keys
    ulog::file::FileWriterZstd::Options opt;
    std::map<std::string, std::string> result;
    if (args_info.zstd_params_given) result = ParseParametersMap(args_info.zstd_params_arg, {"preset", "level", "window-log", "chain-log", "hash-log", "search-log", "min-match", "target-length", "strategy", "frame-size"});
    if (const auto it = result.find("preset"); it != result.end()) {
      if (it->second == "min") opt = ulog::file::FileWriterZstd::Options::Min();
      else if (it->second == "low") opt = ulog::file::FileWriterZstd::Options::Low();
      else if (it->second == "high") opt = ulog::file::FileWriterZstd::Options::High();
      else if (it->second != "balanced") {
        ULOG_ERROR("unknown zstd preset: %s (min|low|balanced|high)\n", it->second.c_str());
        exit(1);
      }
    }
    auto set_int = [&](const char *key, int &dst) {
      if (const auto it = result.find(key); it != result.end()) dst = ParseInt(it->second, key);
    };
    set_int("level", opt.level);
    set_int("window-log", opt.window_log);
    set_int("chain-log", opt.chain_log);
    set_int("hash-log", opt.hash_log);
    set_int("search-log", opt.search_log);
    set_int("min-match", opt.min_match);
    set_int("target-length", opt.target_length);
    set_int("strategy", opt.strategy);
    if (const auto it = result.find("frame-size"); it != result.end()) opt.max_frame_in = to_bytes(it->second);
    file_writer = std::make_unique<ulog::file::FileWriterZstd>(
        std::make_unique<ulog::file::FileWriterUnbufferedIo>(), opt);

    // Deflate (gzip) compression
  } else if (args_info.gzip_compress_flag) {
    std::string basename, ext;
    std::tie(basename, ext) = ulog::file::SplitByExtension(filename);
    if (!HasSuffix(filename, ".gz")) filename += ".gz";

    ulog::file::FileWriterDeflate::Options opt;
    std::map<std::string, std::string> result;
    if (args_info.gzip_params_given) result = ParseParametersMap(args_info.gzip_params_arg, {"preset", "level", "window-bits", "mem-level", "strategy", "frame-size"});
    if (const auto it = result.find("preset"); it != result.end()) {
      if (it->second == "tiny") opt = ulog::file::FileWriterDeflate::Options::Tiny();
      else if (it->second == "min") opt = ulog::file::FileWriterDeflate::Options::Min();
      else if (it->second == "low") opt = ulog::file::FileWriterDeflate::Options::Low();
      else if (it->second == "high") opt = ulog::file::FileWriterDeflate::Options::High();
      else if (it->second != "balanced") {
        ULOG_ERROR("unknown gzip preset: %s (tiny|min|low|balanced|high)\n", it->second.c_str());
        exit(1);
      }
    }
    auto set_int = [&](const char *key, int &dst) {
      if (const auto it = result.find(key); it != result.end()) dst = ParseInt(it->second, key);
    };
    set_int("level", opt.level);
    set_int("window-bits", opt.window_bits);
    set_int("mem-level", opt.mem_level);
    set_int("strategy", opt.strategy);
    if (const auto it = result.find("frame-size"); it != result.end()) opt.max_frame_in = to_bytes(it->second);
    file_writer = std::make_unique<ulog::file::FileWriterDeflate>(std::make_unique<ulog::file::FileWriterUnbufferedIo>(), opt);

    // LZ4 compression
  } else if (args_info.lz4_compress_flag) {
    std::string basename, ext;
    std::tie(basename, ext) = ulog::file::SplitByExtension(filename);
    if (!HasSuffix(filename, ".lz4")) filename += ".lz4";

    ulog::file::FileWriterLz4::Options opt;
    std::map<std::string, std::string> result;
    if (args_info.lz4_params_given) result = ParseParametersMap(args_info.lz4_params_arg, {"preset", "block-size", "history-size", "acceleration", "frame-size"});
    if (const auto it = result.find("preset"); it != result.end()) {
      if (it->second == "tiny") opt = ulog::file::FileWriterLz4::Options::Tiny();
      else if (it->second == "low") opt = ulog::file::FileWriterLz4::Options::Low();
      else if (it->second == "high") opt = ulog::file::FileWriterLz4::Options::High();
      else if (it->second != "balanced") {
        ULOG_ERROR("unknown lz4 preset: %s (tiny|low|balanced|high)\n", it->second.c_str());
        exit(1);
      }
    }
    if (const auto it = result.find("block-size"); it != result.end()) opt.block_size = to_bytes(it->second);
    if (const auto it = result.find("history-size"); it != result.end()) opt.history_size = to_bytes(it->second);
    if (const auto it = result.find("acceleration"); it != result.end()) opt.acceleration = ParseInt(it->second, "acceleration");
    if (const auto it = result.find("frame-size"); it != result.end()) opt.max_frame_in = to_bytes(it->second);
    file_writer = std::make_unique<ulog::file::FileWriterLz4>(std::make_unique<ulog::file::FileWriterUnbufferedIo>(), opt);

    // No compression
  } else {
    file_writer = std::make_unique<ulog::file::FileWriterBufferedIo>();
  }

  std::unique_ptr<ulog::file::SinkBase> rotating_file = std::make_unique<ulog::file::SinkRotatingFile>(
      std::move(file_writer), filename, to_bytes(args_info.file_size_arg), args_info.max_files_arg,
      args_info.rotate_first_flag, rotation_strategy, nullptr);
  const ulog::file::SinkAsyncWrapper<zeroring::SpscRing<std::byte>> async_rotate(fifo_size, max_flush_period,
                                                                                 std::move(rotating_file));

  cmdline_parser_free(&args_info);

  // Set O_NONBLOCK flag
  {
    const int flag = fcntl(STDIN_FILENO, F_GETFL);
    if (flag < 0) {
      ULOG_ERROR("fcntl failed");
      return -1;
    }
    fcntl(STDIN_FILENO, F_SETFL, flag | O_NONBLOCK);
  }

  const size_t reverse_size = std::min(4ULL * 1024, fifo_size / 8);
  auto writer = async_rotate.CreateProducer();

  // Graceful shutdown: SIGINT/SIGTERM stop the read loop so the async sink drains and flushes on destruction.
  {
    struct sigaction sa {};
    sa.sa_handler = [](int) { g_stop = 1; };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART: poll() must return EINTR so we can notice the flag
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
  }

  pollfd fds{.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
  while (!g_stop) {
    const int pr = poll(&fds, 1, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      ULOG_ERROR("poll failed: %s", strerror(errno));
      break;
    }
    if (pr == 0) continue;
    if (fds.revents & (POLLERR | POLLNVAL)) break;

    auto res = writer.reserve(reverse_size);
    if (!res) break;

    const auto real_size = read(STDIN_FILENO, res.raw_bytes().data, reverse_size);

    if (real_size < 0) {
      res.cancel();
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      ULOG_ERROR("read failed: %s", strerror(errno));
      break;
    }

    // End of input
    if (real_size == 0) {
      res.cancel();
      break;
    }

    res.commit(static_cast<size_t>(real_size));
  }
  return 0;
}

int main(const int argc, char *argv[]) {
  try {
    return RunMain(argc, argv);
  } catch (const std::exception &e) {
    fprintf(stderr, "logroller: %s\n", e.what());
    return 1;
  }
}
