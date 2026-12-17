add_executable(logroller logroller.cc cmdline.c)
target_link_libraries(logroller PRIVATE ulog::async ulog::zstd ZLIB::ZLIB lz4::lz4)
ulog_set_warnings(logroller)
