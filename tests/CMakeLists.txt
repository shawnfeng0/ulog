# ulog build test
add_executable(ulog_test ulog_test.c)
target_link_libraries(ulog_test ulog)
add_test(test_c_compile ulog_test)

add_executable(ulog_test_cpp ulog_test.cc)
target_link_libraries(ulog_test_cpp ulog)
add_test(test_cpp_compile ulog_test_cpp)

add_executable(ulog_unit_test file_test.cc compress_writer_test.cc sink_async_wrapper_test.cc ulog_fmt_test.cc regression_test.cc)
target_link_libraries(ulog_unit_test GTest::gtest_main ulog ulog_fmt zstd::libzstd_shared ZLIB::ZLIB lz4::lz4)
add_test(ulog_unit_test ulog_unit_test)
