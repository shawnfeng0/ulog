#include <gtest/gtest.h>

#include <lz4frame.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string LogrollerBin() {
  const char* env = std::getenv("ULOG_LOGROLLER_BIN");
  return (env && *env) ? std::string(env) : "";
}

std::string TempDir() {
  char tmpl[] = "/tmp/ulog_lr_cli_XXXXXX";
  const char* d = ::mkdtemp(tmpl);
  return d ? std::string(d) : "/tmp";
}

bool PathExists(const std::string& p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0;
}

std::string ReadAll(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool WriteAll(int fd, const void* data, size_t len) {
  const auto* p = static_cast<const char*>(data);
  size_t left = len;
  while (left > 0) {
    const ssize_t w = ::write(fd, p, left);
    if (w < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    p += w;
    left -= static_cast<size_t>(w);
  }
  return true;
}

struct ProcResult {
  bool exited = false;
  int exit_code = -1;
  int term_sig = 0;
  std::string stdout_text;
  std::string stderr_text;
};

ProcResult RunLogroller(const std::vector<std::string>& args, const std::string& stdin_data) {
  ProcResult res;
  const std::string bin = LogrollerBin();
  if (bin.empty()) return res;

  int in_pipe[2]{-1, -1};
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) return res;

  std::vector<const char*> cargs;
  cargs.reserve(args.size() + 2);
  cargs.push_back(bin.c_str());
  for (const auto& a : args) cargs.push_back(a.c_str());
  cargs.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    ::execv(bin.c_str(), const_cast<char* const*>(cargs.data()));
    ::_exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  if (!stdin_data.empty()) {
    (void)WriteAll(in_pipe[1], stdin_data.data(), stdin_data.size());
  }
  ::close(in_pipe[1]);

  auto drain = [](int fd, std::string& dst) {
    char buf[1024];
    for (;;) {
      const ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      dst.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
  };
  drain(out_pipe[0], res.stdout_text);
  drain(err_pipe[0], res.stderr_text);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(status)) {
    res.exited = true;
    res.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.term_sig = WTERMSIG(status);
  }
  return res;
}

bool DecodeZstd(const std::string& in, std::string* out) {
  out->clear();
  ZSTD_DCtx* d = ZSTD_createDCtx();
  if (!d) return false;
  ZSTD_inBuffer ib{in.data(), in.size(), 0};
  std::vector<char> buf(64 * 1024);
  size_t last_r = 0;
  bool err = false;
  while (ib.pos < ib.size || last_r > 0) {
    const size_t prev = ib.pos;
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    last_r = ZSTD_decompressStream(d, &ob, &ib);
    out->append(buf.data(), ob.pos);
    if (ZSTD_isError(last_r)) {
      err = true;
      break;
    }
    if (ib.pos == prev && ob.pos == 0) break;
  }
  const bool ok = !err && last_r == 0;
  ZSTD_freeDCtx(d);
  return ok;
}

bool DecodeGzip(const std::string& in, std::string* out) {
  out->clear();
  if (in.empty()) return true;
  z_stream z{};
  if (inflateInit2(&z, 15 + 32) != Z_OK) return false;
  z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  z.avail_in = static_cast<uInt>(in.size());
  std::vector<char> buf(64 * 1024);
  bool clean = false;
  bool err = false;
  while (z.avail_in > 0) {
    clean = false;
    for (;;) {
      z.next_out = reinterpret_cast<Bytef*>(buf.data());
      z.avail_out = static_cast<uInt>(buf.size());
      const int ret = inflate(&z, Z_NO_FLUSH);
      out->append(buf.data(), buf.size() - z.avail_out);
      if (ret == Z_STREAM_END) {
        clean = true;
        inflateReset(&z);
        break;
      }
      if (ret != Z_OK) {
        err = true;
        break;
      }
      if (z.avail_in == 0 && z.avail_out > 0) break;
    }
    if (err || !clean) break;
  }
  inflateEnd(&z);
  return !err && clean;
}

bool DecodeLz4(const std::string& in, std::string* out) {
  out->clear();
  LZ4F_dctx* d = nullptr;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION))) return false;
  const char* src = in.data();
  size_t left = in.size();
  std::vector<char> buf(64 * 1024);
  size_t last_r = 0;
  bool err = false;
  while (left > 0 || last_r > 0) {
    size_t dst_sz = buf.size();
    size_t src_sz = left;
    last_r = LZ4F_decompress(d, buf.data(), &dst_sz, src, &src_sz, nullptr);
    out->append(buf.data(), dst_sz);
    if (LZ4F_isError(last_r)) {
      err = true;
      break;
    }
    src += src_sz;
    left -= src_sz;
    if (src_sz == 0 && dst_sz == 0) break;
  }
  const bool ok = !err && last_r == 0;
  LZ4F_freeDecompressionContext(d);
  return ok;
}

TEST(LogrollerCliTest, HelpVersionAndInvalidArguments) {
  ASSERT_FALSE(LogrollerBin().empty());

  const auto help = RunLogroller({"--help"}, "");
  ASSERT_TRUE(help.exited);
  ASSERT_EQ(help.exit_code, 0);
  ASSERT_NE(help.stdout_text.find("--fsync"), std::string::npos);
  ASSERT_NE(help.stdout_text.find("--zstd-compress"), std::string::npos);
  ASSERT_NE(help.stdout_text.find("--gzip-compress"), std::string::npos);
  ASSERT_NE(help.stdout_text.find("--lz4-compress"), std::string::npos);

  const auto ver = RunLogroller({"--version"}, "");
  ASSERT_TRUE(ver.exited);
  ASSERT_EQ(ver.exit_code, 0);

  const std::string dir = TempDir();
  for (const auto& bad_args : std::vector<std::vector<std::string>>{
           {"-f", dir + "/a.log", "--file-size=0"},
           {"-f", dir + "/b.log", "--max-files=0"},
           {"-f", dir + "/c.log", "--zstd-compress", "--gzip-compress"},
       }) {
    const auto r = RunLogroller(bad_args, "");
    ASSERT_TRUE(r.exited);
    ASSERT_NE(r.exit_code, 0);
  }
}

TEST(LogrollerCliTest, FsyncRotatesAndCapsFiles) {
  const std::string dir = TempDir();
  const std::string path = dir + "/rot.log";
  std::string payload;
  for (int i = 0; i < 120; ++i) {
    char line[64];
    std::snprintf(line, sizeof(line), "line-%04d-payload-0123456789abcdefghij\n", i);
    payload += line;
  }

  const auto r = RunLogroller({"--fsync", "-f", path, "-s", "1024", "-n", "3", "-i", "10ms"}, payload);
  ASSERT_TRUE(r.exited);
  ASSERT_EQ(r.exit_code, 0);

  ASSERT_TRUE(PathExists(path));
  ASSERT_TRUE(PathExists(dir + "/rot.1.log"));
  ASSERT_TRUE(PathExists(dir + "/rot.2.log"));
  ASSERT_FALSE(PathExists(dir + "/rot.3.log"));
  ASSERT_LE(ReadAll(path).size(), 1024u);
  ASSERT_LE(ReadAll(dir + "/rot.1.log").size(), 1024u);
  ASSERT_LE(ReadAll(dir + "/rot.2.log").size(), 1024u);
}

TEST(LogrollerCliTest, CompressedModesRoundTripWithoutEmptyBackups) {
  std::string payload;
  for (int i = 0; i < 180; ++i) {
    char line[64];
    std::snprintf(line, sizeof(line), "comp-line-%04d-0123456789abcdef\n", i);
    payload += line;
  }

  struct Case {
    const char* flag;
    const char* ext;
    bool (*decode)(const std::string&, std::string*);
  } cases[] = {
      {"--zstd-compress", ".zst", DecodeZstd},
      {"--gzip-compress", ".gz", DecodeGzip},
      {"--lz4-compress", ".lz4", DecodeLz4},
  };

  for (const auto& c : cases) {
    const std::string dir = TempDir();
    const std::string base = dir + "/stream.log";
    const auto r = RunLogroller({c.flag, "-f", base, "-s", "4096", "-n", "3", "-i", "10ms"}, payload);
    ASSERT_TRUE(r.exited);
    ASSERT_EQ(r.exit_code, 0);

    const std::string out_file = base + c.ext;
    ASSERT_TRUE(PathExists(out_file));
    ASSERT_FALSE(PathExists(dir + "/stream.1.log" + c.ext));

    std::string restored;
    ASSERT_TRUE(c.decode(ReadAll(out_file), &restored));
    ASSERT_EQ(restored, payload);
  }
}

TEST(LogrollerCliTest, SigtermAndSigintDrainAndFlushGracefully) {
  const std::string bin = LogrollerBin();
  ASSERT_FALSE(bin.empty());

  for (const int sig : {SIGTERM, SIGINT}) {
    const std::string dir = TempDir();
    const std::string base = dir + "/sig.log";
    const std::string zst_file = base + ".zst";

    int in_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(in_pipe), 0);

    std::vector<std::string> args = {bin, "--zstd-compress", "-f", base, "-s", "64K", "-n", "2", "-i", "10ms"};
    std::vector<const char*> cargs;
    for (const auto& a : args) cargs.push_back(a.c_str());
    cargs.push_back(nullptr);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      ::dup2(in_pipe[0], STDIN_FILENO);
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
      ::execv(bin.c_str(), const_cast<char* const*>(cargs.data()));
      ::_exit(127);
    }
    ::close(in_pipe[0]);

    // Write probe line and wait until logroller has opened the output and drained it,
    // guaranteeing sigaction() is installed before sending the shutdown signal.
    const std::string line1 = "warmup-signal-line\n";
    ASSERT_TRUE(WriteAll(in_pipe[1], line1.data(), line1.size()));
    bool warmup_flushed = false;
    for (int i = 0; i < 200; ++i) {
      if (PathExists(zst_file) && !ReadAll(zst_file).empty()) {
        warmup_flushed = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(warmup_flushed);

    std::string tail_data;
    for (int i = 0; i < 30; ++i) {
      tail_data += "after-warmup-line-" + std::to_string(i) + "\n";
    }
    ASSERT_TRUE(WriteAll(in_pipe[1], tail_data.data(), tail_data.size()));
    // Wait until tail bytes are consumed into the queue / file while stdin write-end remains open.
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    ASSERT_EQ(::kill(pid, sig), 0);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    ::close(in_pipe[1]);

    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    std::string restored;
    ASSERT_TRUE(DecodeZstd(ReadAll(zst_file), &restored));
    ASSERT_EQ(restored, line1 + tail_data);
  }
}

}  // namespace
