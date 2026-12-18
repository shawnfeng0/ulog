add_executable(ulog_bench ulog_bench.cc)
target_link_libraries(ulog_bench PRIVATE
  ulog::async
  ulog::ulog
  ulog::file_zstd
  ulog::file_deflate
  ulog::file_lz4
)
ulog_set_warnings(ulog_bench)
