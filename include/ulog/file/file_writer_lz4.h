#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "file_writer_base.h"

namespace ulog::file {

/**
 * LZ4 compression parameters.
 *
 * The output is a standard LZ4 frame (`lz4 -d` / `lz4cat` can read it) made of *linked* blocks: every block of
 * `block_size` bytes may reference the last `history_size` bytes of the previous blocks. Small linked blocks give much
 * better ratios than independent small blocks while needing far less memory than the 64KB window of liblz4's frame API.
 *
 * Memory = LZ4 stream state (2^LZ4_MEMORY_USAGE, 16KB by default; configure with -DULOG_LZ4_MEMORY_USAGE=10..12 for ~1..4KB)
 *          + block_size (input) + out_buffer_size (output, >= frame overhead + compressBound(block_size)) + history_size.
 *
 * Measured on real logs (macOS syslog / Hadoop, heap peak, ratio = original/compressed, 300-600MB/s):
 *
 *   preset     block/history/out   LZ4_MEMORY_USAGE   memory   ratio (syslog / hadoop)
 *   Tiny       2KB/2KB/3KB         12                 ~11KB    3.1 / 4.8
 *   Tiny       2KB/2KB/3KB         14                 ~23KB    3.1 / 4.8
 *   Low        4KB/4KB/8KB         12                 ~20KB    3.6 / 5.5
 *   Low        4KB/4KB/8KB         14                 ~32KB    3.6 / 5.5
 *   Balanced   8KB/8KB/16KB        14                 ~48KB    4.2 / 6.6
 *   High       64KB/64KB/96KB      14                 ~240KB   6.3 / 8.0
 *
 * Below ~12KB LZ4 is the only option; above that gzip (FileWriterDeflate) compresses 30-60% better at 5-10x lower
 * speed.
 */
struct FileWriterLz4Options {
  size_t block_size = 8 * 1024;    // Uncompressed bytes per block, 512..64KB
  size_t history_size = 8 * 1024;  // Bytes of previous data blocks may reference, 0..64KB (0 = independent blocks)
  int acceleration = 1;            // LZ4 fast acceleration factor (1 = default; larger = faster, worse ratio)
  size_t max_frame_in = 1 << 20;   // Frame restarts (history reset) after this many input bytes
  size_t out_buffer_size = 16 * 1024;  // Output staging buffer (flushed to file_ when full or on Flush/EndFrame)

  static FileWriterLz4Options Tiny() { return {2 << 10, 2 << 10, 1, 64 << 10, 3 << 10}; }
  static FileWriterLz4Options Low() { return {4 << 10, 4 << 10, 1, 256 << 10, 8 << 10}; }
  static FileWriterLz4Options Balanced() { return {}; }
  static FileWriterLz4Options High() { return {64 << 10, 64 << 10, 1, 4 << 20, 96 << 10}; }
};

/// Streams data into an LZ4 frame file (`.lz4`), restarting the frame every `max_frame_in` bytes.
class FileWriterLz4 final : public FileWriterBase {
 public:
  using Options = FileWriterLz4Options;

  explicit FileWriterLz4(std::unique_ptr<FileWriterBase> file_writer, const Options& opt = Options());
  ~FileWriterLz4() override;

  /// Memory held by the compressor (bytes): stream state + buffers.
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
