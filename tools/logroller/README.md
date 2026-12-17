# logroller

Loop logging of standard inputs to several files

This is a command-line tool for circularly writing the output of other programs to some files via a pipe ("|").

Built on ulog's file sinks and an asynchronous zeroring queue (`SinkAsyncWrapper`).

## Base Usage

```shell
your_program | logroller --file-path /tmp/example/log.txt --file-size=100KB --max-files=3
```

This will output the output of your program to `/tmp/example/log.txt` through `logroller`, and limit the size and number of a single file according to the options.

Eventually there will be `log.2.txt, log.1.txt, log.txt` in the `/tmp/example` directory (at most `--max-files` files; the oldest is deleted on rotation).

These files will circulate in the order `log.(N).txt -> log.(N+1).txt`; once full, there are always `--max-files` files on disk, including the one being written.

The uncompressed `log.txt` can be viewed in real time using `tail -F /tmp/example/log.txt` (for compressed logs use `zstd -dc`, `gzip -dc`, or `lz4 -dc`).

## Advanced Usage

```shell
your_program | logroller --file-path /tmp/example/log.txt --file-size=10MB --max-files=8 --flush-interval=3s --zstd-compress --zstd-params=preset=low,level=3,frame-size=512K 
```

Option notes:
* `--fifo-size` is clamped up to at least `16KB`.
* `--zstd-compress`, `--gzip-compress`, and `--lz4-compress` are mutually exclusive; if `--file-path` does not end with `.zst` / `.gz` / `.lz4`, the corresponding suffix is appended automatically.
* All accepted `--zstd-params` / `--gzip-params` / `--lz4-params` keys are listed in `logroller --help` below (unknown keys exit with an error).

Compression backend by compressor memory budget (measured on real logs):

| Budget | Backend | Example |
|---|---|---|
| < 12KB | LZ4 (build with `-DULOG_LZ4_MEMORY_USAGE=12`) | `--lz4-compress --lz4-params=preset=tiny` |
| 12KB - 100KB | gzip | `--gzip-compress --gzip-params=preset=tiny` (~32KB) |
| > 150KB | zstd | `--zstd-compress --zstd-params=preset=balanced` |
| speed first | LZ4 | `--lz4-compress --lz4-params=preset=high` |

Dependencies: zstd/zlib/lz4 are taken from the system (or an external CMake package) when available; zstd is
fetched only if missing, and lz4 is built from source only if missing or `ULOG_LZ4_MEMORY_USAGE` is not 14.
LZ4 output is a standard `.lz4` frame (`lz4 -d` works).

Crash/interruption recovery: all three backends close complete frames on every flush (`--flush-interval`) and buffer
output between flushes, so a sudden process kill during normal logging usually leaves the file at a clean frame
boundary. If power loss or a mid-burst kill truncates the tail frame, stream decompression (`zstd -dc`, `gzip -dc`,
`lz4 -dc`) recovers the valid prefix. Use `--rotate-first` if restarts should not append after a possibly truncated
tail.

Please refer to the following command line options for more advanced usage.

## Command line options

```bash
> logroller --help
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

Command line options are generated by the gnu [gengetopt](https://www.gnu.org/software/gengetopt) tool with `getopt`.  `cmdline.c/h` files are generated by the `gengetopt -i logroller_getopt.ggo --file-name=cmdline` command.
