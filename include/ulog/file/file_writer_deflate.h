#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "file_writer_base.h"

namespace ulog::file {

/**
 * Deflate (gzip container) compression parameters.
 *
 * zlib's memory is roughly: 2 * 2^window_bits (window) + 2 * 2^(mem_level+7) (hash heads/prev, pending buffer)
 * + ~7KB of state. On Android logcat text, deflate gives a better ratio than zstd below ~150KB of memory.
 *
 * Measured on the loghub Android logcat sample (heap peak incl. out buffer: 1KB Tiny, 4KB Min/Low/Balanced, 16KB High;
 * ratio = original/compressed):
 *
 *   preset     level/wbits/memLevel   out      memory   ratio
 *   Tiny       9/12/4                 1KB      ~32KB    ~5.0-8.4
 *   Min        6/11/2                 4KB      ~20KB    5.0
 *   Low        6/13/2                 4KB      ~45KB    7.4
 *   Balanced   6/14/3                 4KB      ~80KB    9.4
 *   High       6/15/8                 16KB     ~272KB   10.9
 *
 * Speed (single thread, level 6): ~20-35MB/s on logcat, i.e. 2-4x slower than zstd btlazy2 at similar memory
 * and ~10x slower than zstd fast strategies; use level 1 (~60-150MB/s) if CPU matters more than ratio.
 */
struct FileWriterDeflateOptions {
  int level = 6;
  int window_bits = 14;  // 9..15
  int mem_level = 3;     // 1..9
  int strategy = 0;      // 0 = Z_DEFAULT_STRATEGY
  size_t max_frame_in = 1 << 20;  // Each frame is an independent gzip member (`zcat` handles concatenation)
  size_t out_buffer_size = 4 * 1024;

  /// Fits in 32KB total (~31.6KB incl. 1KB out buffer): ratio ~5.0 (mac syslog) / ~8.4 (hadoop), 30-50MB/s. Hard 32KB budgets.
  static FileWriterDeflateOptions Tiny() { return {9, 12, 4, 0, 64 << 10, 1 << 10}; }
  static FileWriterDeflateOptions Min() { return {6, 11, 2, 0, 64 << 10, 4 << 10}; }
  static FileWriterDeflateOptions Low() { return {6, 13, 2, 0, 256 << 10, 4 << 10}; }
  static FileWriterDeflateOptions Balanced() { return {}; }
  static FileWriterDeflateOptions High() { return {6, 15, 8, 0, 4 << 20, 16 << 10}; }
};

/// Streams data into a gzip file (`.gz`), one gzip member per frame.
class FileWriterDeflate final : public FileWriterBase {
 public:
  using Options = FileWriterDeflateOptions;

  explicit FileWriterDeflate(std::unique_ptr<FileWriterBase> file_writer, const Options& opt = Options());
  ~FileWriterDeflate() override;

  /// Estimated memory held by the compressor (bytes) including the output buffer.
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
