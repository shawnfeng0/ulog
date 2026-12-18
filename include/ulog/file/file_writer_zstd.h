#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "file_writer_base.h"

namespace ulog::file {

/**
 * Compression parameters. A value of 0 for any `*_log`/`min_match`/`target_length`/`strategy` field means
 * "let zstd choose" for that field, based on `level`.
 *
 * zstd's own level defaults are memory hungry (level 3 -> ~3.6MB: 2MB window, 512KB hash tables). For log text,
 * a small window with a *lazy* strategy (strategy=5 btlazy2, min_match=4 for Min/Low, min_match=5 for Balanced) is
 * much better than a bigger window with a fast strategy at the same memory. Measured on the loghub Android logcat
 * sample (ZSTD_sizeof_CCtx + out buffer: 4KB Min/Low, 16KB Balanced, 32KB High; ratio = original/compressed):
 *
 *   preset     w/h/c      strategy  out    memory   ratio   (old defaults: dfast w16/h14/c14 = 600KB, 9.8; w13/h9/c11 = 95KB, 5.7)
 *   Min        11/9/8     btlazy2   4KB    ~47KB    5.2
 *   Low        13/11/10   btlazy2   4KB    ~97KB    7.7
 *   Balanced   14/11/11   btlazy2   16KB   ~160KB   9.6
 *   High       20/17/17   (L6)      32KB   ~2.5MB   14.6
 *
 * Memory is roughly 30KB fixed + ~6 * 2^window_log + tables (2^hash_log * 4 + 2^chain_log * 4 or * 8 for btlazy2).
 */
struct FileWriterZstdOptions {
  int level = 3;
  int window_log = 14;
  int hash_log = 11;
  int chain_log = 11;
  int search_log = 0;  // 0 = zstd default
  int min_match = 5;
  int target_length = 0;
  int strategy = 5;                  // ZSTD_btlazy2
  size_t max_frame_in = 1 << 20;     // Frame boundary: bounds loss on corruption / recovery granularity
  size_t out_buffer_size = 16 * 1024;

  /// Absolute minimum (~47KB CCtx + 4KB out). Ratio ~5.2.
  static FileWriterZstdOptions Min() { return {3, 11, 9, 8, 0, 4, 0, 5, 64 << 10, 4 << 10}; }
  /// Fits under 100KB. Ratio ~7.7.
  static FileWriterZstdOptions Low() { return {3, 13, 11, 10, 0, 4, 0, 5, 256 << 10, 4 << 10}; }
  /// Default: ~160KB, ratio ~9.6.
  static FileWriterZstdOptions Balanced() { return {}; }
  /// Better ratio, a few MB (level 6, 1MB window).
  static FileWriterZstdOptions High() { return {6, 20, 17, 17, 0, 0, 0, 0, 4 << 20, 32 << 10}; }
};

class FileWriterZstd final : public FileWriterBase {
 public:
  using Options = FileWriterZstdOptions;

  explicit FileWriterZstd(std::unique_ptr<FileWriterBase> file_writer, const Options& opt = Options());
  ~FileWriterZstd() override;

  /// Current memory held by the compression context (bytes), including the output buffer.
  size_t MemoryUsage() const;

  Status Open(const std::string& filename, bool truncate, size_t limit) override;
  Status Write(const void* data, size_t length) override;
  Status Flush() override;
  Status Close() override;
  size_t TellP() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ulog::file
