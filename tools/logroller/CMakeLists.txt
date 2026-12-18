add_executable(logroller logroller.cc cmdline.c)
target_link_libraries(logroller PRIVATE ulog::async ulog::file_zstd ulog::file_deflate ulog::file_lz4)
ulog_set_warnings(logroller)
