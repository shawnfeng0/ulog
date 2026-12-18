# logroller

Reads standard input (`stdin`) line/chunk-by-chunk and writes it to size-bounded rotating log files asynchronously via `FileWriterPosix`, `SinkRotatingFile::Create`, and `SinkAsyncWrapper<zeroring::SpscRing<std::byte>>::Create`. Supports real-time compression (`--zstd-compress`, `--gzip-compress`, `--lz4-compress`) and explicit `--fsync` durability.

## Usage

```text
Usage: logroller -f PATH [OPTIONS]...
Loop logging of standard inputs to several files.

Examples:
 your_program | logroller --file-path=log.txt --file-size=1MB --max-files=8
 your_program | logroller -f log.txt -s 1MB -n 8 --zstd-compress

  -h, --help                   Print help and exit
  -V, --version                Print version and exit

File options:
  -f, --file-path=PATH         File path to record log
  -s, --file-size=SIZE         Size of each file  (default=`1MB')
  -n, --max-files=NUM          Maximum number of files  (default=`8')
  -i, --flush-interval=time    Time interval between flushing to disk
                                 (default=`1s')
      --rotation-strategy=STR  File rotation strategy:
                                 rename: log.1.txt -> log.2.txt
                                 incremental: log-24.txt ... log-34.txt
                                 (possible values="rename", "incremental"
                                 default=`rename')
      --rotate-first           Should rotate first before write  (default=off)
      --fsync                  Call fsync() on each flush for stronger
                                 power-loss durability  (default=off)

Buffer options:
  -c, --fifo-size=SIZE         Size of the FIFO buffer  (default=`32KB')

Compress options:
      --zstd-compress          Compress with zstd  (default=off)
      --zstd-params=PARAMS     Parameters for zstd compression,
                                 preset=min|low|balanced|high (default
                                 balanced), then optional overrides:
                                 level,window-log,chain-log,hash-log,search-log,min-match,target-length,strategy,frame-size
                                 (e.g., preset=low,level=3,frame-size=512K).
                                 Larger == more compression and memory
      --gzip-compress          Compress with deflate (gzip format, .gz); less
                                 memory than zstd below ~150KB  (default=off)
      --gzip-params=PARAMS     Parameters for gzip compression,
                                 preset=tiny|min|low|balanced|high (default
                                 balanced), then optional overrides:
                                 level,window-bits,mem-level,strategy,frame-size
                                 (e.g., preset=low,level=9)
      --lz4-compress           Compress with LZ4 (standard .lz4 frame, linked
                                 small blocks); fastest, best below ~12KB of
                                 memory  (default=off)
      --lz4-params=PARAMS      Parameters for lz4 compression,
                                 preset=tiny|low|balanced|high (default
                                 balanced), then optional overrides:
                                 block-size,history-size,acceleration,frame-size
                                 (e.g., preset=tiny,history-size=4K)

The SIZE parameter units are K, M, G (power of 1024). If the unit is not
specified, the default is bytes.
The TIME parameter units are s, sec, ms, min, hour. If the unit is not
specified, the default is seconds.
```

## Durability, Compression, and Rotation Notes

- **`--fsync`**: Passes `sync_on_flush = true` to `FileWriterPosix` so each flush interval (`-i`) and shutdown flush calls `::fsync(fd)`.
- **Buffering**: Uncompressed mode defaults to buffered `FileWriterPosix` (`16KB` user buffer); compressed modes use unbuffered `FileWriterPosix` underneath the compressor's own output buffer.
- **Oversized stdin chunks**: Read chunk size is clamped to `min(4KB, fifo_size / 8, file_size)`, and `SinkRotatingFile` splits oversized records across rotated files by default (`allow_split_oversized = true`).
- **Decompression**:
  - zstd: `zstd -d app.log.zst` / `zstdcat app-*.log.zst`
  - gzip: `gzip -d app.log.gz` / `zcat app-*.log.gz`
  - lz4: `lz4 -d app.log.lz4` / `lz4cat app-*.log.lz4`
- **Graceful shutdown**: Handles `SIGINT` / `SIGTERM` cleanly, drains remaining ring buffer bytes, and closes compressed frames properly.
