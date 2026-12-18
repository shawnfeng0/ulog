//
// Created by shawnfeng on 23-6-27.
//
#include "ulog/file/file.h"
#include "ulog/file/file_writer_buffered_io.h"
#include "ulog/file/file_writer_posix.h"
#include "ulog/file/file_writer_unbuffered_io.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

using namespace ulog::file;

namespace {

std::string ReadDiskFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string TempPath(const char* suffix) {
  return "/tmp/ulog_posix_test_" + std::to_string(::getpid()) + "_" + suffix;
}

}  // namespace

TEST(file, SplitByExtension) {
  ASSERT_EQ(SplitByExtension("mylog.txt"), std::make_tuple("mylog", ".txt"));
  ASSERT_EQ(SplitByExtension("mylog"), std::make_tuple("mylog", ""));
  ASSERT_EQ(SplitByExtension("mylog."), std::make_tuple("mylog.", ""));
  ASSERT_EQ(SplitByExtension("/dir1/dir2/mylog.txt"), std::make_tuple("/dir1/dir2/mylog", ".txt"));

  ASSERT_EQ(SplitByExtension(".mylog"), std::make_tuple(".mylog", ""));
  ASSERT_EQ(SplitByExtension(".mylog.zst.tar"), std::make_tuple(".mylog", ".zst.tar"));
  ASSERT_EQ(SplitByExtension("a.zst.tar"), std::make_tuple("a", ".zst.tar"));
  ASSERT_EQ(SplitByExtension("/my_folder/a.zst.tar"), std::make_tuple("/my_folder/a", ".zst.tar"));
  ASSERT_EQ(SplitByExtension("/my_folder/a"), std::make_tuple("/my_folder/a", ""));
  ASSERT_EQ(SplitByExtension("my_folder/.mylog"), std::make_tuple("my_folder/.mylog", ""));
  ASSERT_EQ(SplitByExtension("my_folder/.mylog.txt"), std::make_tuple("my_folder/.mylog", ".txt"));

  ASSERT_EQ(SplitByExtension("my_folder/.mylog.txt.zst"), std::make_tuple("my_folder/.mylog", ".txt.zst"));
  ASSERT_EQ(SplitByExtension("/etc/rc.d/somelogfile"), std::make_tuple("/etc/rc.d/somelogfile", ""));
}

TEST(file, DirName) {
  ASSERT_EQ(dir_name("/log.txt"), "/");
  ASSERT_EQ(dir_name("abc/file"), "abc");
  ASSERT_EQ(dir_name("abc/"), "abc");
  ASSERT_EQ(dir_name("abc"), "");
}

TEST(FileWriterPosixTest, BufferedWriteFlushBypassAndBinary) {
  const std::string path = TempPath("buffered.bin");
  std::remove(path.c_str());

  FileWriterPosix w(FileWriterPosixOptions::Buffered(16, false));
  ASSERT_EQ(w.buffer_size(), 16u);
  ASSERT_FALSE(w.sync_on_flush());

  ASSERT_TRUE(w.Open(path, true, 32).ok());
  const char bin[4] = {'a', 'b', '\0', 'c'};
  ASSERT_TRUE(w.Write(bin, sizeof(bin)).ok());
  ASSERT_EQ(w.TellP(), 4u);
  ASSERT_TRUE(ReadDiskFile(path).empty());

  ASSERT_TRUE(w.Flush().ok());
  ASSERT_EQ(ReadDiskFile(path), std::string("ab\0c", 4));

  // Write >= buffer_size bypasses internal staging buffer cleanly.
  const std::string big(20, 'X');
  ASSERT_TRUE(w.Write(big.data(), big.size()).ok());
  ASSERT_EQ(w.TellP(), 24u);
  ASSERT_EQ(ReadDiskFile(path), std::string("ab\0c", 4) + big);

  // Respects file limit without partial write.
  ASSERT_TRUE(w.Write("123456789", 9).IsFull());
  ASSERT_EQ(w.TellP(), 24u);
  ASSERT_TRUE(w.Write("12345678", 8).ok());
  ASSERT_EQ(w.TellP(), 32u);
  ASSERT_TRUE(w.Close().ok());
  ASSERT_EQ(ReadDiskFile(path), std::string("ab\0c", 4) + big + "12345678");

  std::remove(path.c_str());
}

TEST(FileWriterPosixTest, UnbufferedDirectWriteAndClose) {
  const std::string path = TempPath("unbuf.log");
  std::remove(path.c_str());

  FileWriterPosix w(FileWriterPosixOptions::Unbuffered(false));
  ASSERT_EQ(w.buffer_size(), 0u);
  ASSERT_FALSE(w.sync_on_flush());

  ASSERT_TRUE(w.Open(path, true, 8).ok());
  ASSERT_TRUE(w.Write("hello", 5).ok());
  ASSERT_EQ(w.TellP(), 5u);
  ASSERT_EQ(ReadDiskFile(path), "hello");

  ASSERT_TRUE(w.Write("world", 5).IsFull());
  ASSERT_TRUE(w.Write("!", 1).ok());
  ASSERT_EQ(w.TellP(), 6u);
  ASSERT_TRUE(w.Close().ok());
  ASSERT_FALSE(w.Close().ok());
  ASSERT_EQ(ReadDiskFile(path), "hello!");

  std::remove(path.c_str());
}

TEST(FileWriterPosixTest, SyncOnFlushOrthogonalAndDefaults) {
  const std::string p1 = TempPath("sync1.log");
  const std::string p2 = TempPath("sync2.log");
  const std::string p3 = TempPath("sync3.log");
  const std::string p4 = TempPath("sync4.log");

  {
    FileWriterPosix def_posix;
    FileWriterBufferedIo def_buf;
    FileWriterUnbufferedIo def_unbuf;
    ASSERT_EQ(def_posix.buffer_size(), 16u * 1024u);
    ASSERT_FALSE(def_posix.sync_on_flush());
    ASSERT_EQ(def_buf.buffer_size(), 16u * 1024u);
    ASSERT_FALSE(def_buf.sync_on_flush());
    ASSERT_EQ(def_unbuf.buffer_size(), 0u);
    ASSERT_FALSE(def_unbuf.sync_on_flush());
  }

  auto check_sync_writer = [](FileWriterBase& w, const std::string& p) {
    std::remove(p.c_str());
    ASSERT_TRUE(w.Open(p, true, FileWriterBase::kNoLimit).ok());
    ASSERT_TRUE(w.Write("sync_ok", 7).ok());
    ASSERT_TRUE(w.Flush().ok());
    ASSERT_TRUE(w.Close().ok());
    ASSERT_EQ(ReadDiskFile(p), "sync_ok");
    std::remove(p.c_str());
  };

  FileWriterPosix w1(FileWriterPosixOptions::Buffered(8, true));
  ASSERT_TRUE(w1.sync_on_flush());
  check_sync_writer(w1, p1);

  FileWriterPosix w2(FileWriterPosixOptions::Unbuffered(true));
  ASSERT_TRUE(w2.sync_on_flush());
  check_sync_writer(w2, p2);

  FileWriterBufferedIo w3(8, true);
  ASSERT_TRUE(w3.sync_on_flush());
  check_sync_writer(w3, p3);

  FileWriterUnbufferedIo w4(true);
  ASSERT_TRUE(w4.sync_on_flush());
  check_sync_writer(w4, p4);
}

TEST(FileWriterPosixTest, AppendPreservesSizeAndLimitAcrossReopen) {
  for (size_t buf_sz : {size_t{0}, size_t{8}}) {
    const std::string path = TempPath(buf_sz == 0 ? "app_unbuf.log" : "app_buf.log");
    std::remove(path.c_str());

    {
      FileWriterPosix w({buf_sz, false});
      ASSERT_TRUE(w.Open(path, true, FileWriterBase::kNoLimit).ok());
      ASSERT_TRUE(w.Write("init", 4).ok());
      ASSERT_TRUE(w.Close().ok());
    }
    {
      FileWriterPosix w({buf_sz, false});
      ASSERT_TRUE(w.Open(path, false, 7).ok());
      ASSERT_EQ(w.TellP(), 4u);
      ASSERT_TRUE(w.Write("abcd", 4).IsFull());
      ASSERT_TRUE(w.Write("xyz", 3).ok());
      ASSERT_TRUE(w.Close().ok());
    }
    ASSERT_EQ(ReadDiskFile(path), "initxyz");
    std::remove(path.c_str());
  }
}

TEST(FileWriterPosixTest, NullDataAndUnopenedGuards) {
  const std::string path = TempPath("guards.log");
  std::remove(path.c_str());

  FileWriterPosix w(FileWriterPosixOptions::Buffered(8, false));
  ASSERT_FALSE(w.Write("x", 1).ok());
  ASSERT_FALSE(w.Flush().ok());
  ASSERT_FALSE(w.Close().ok());

  ASSERT_TRUE(w.Open(path, true, 16).ok());
  ASSERT_TRUE(w.Write(nullptr, 5).IsInvalidArgument());
  ASSERT_TRUE(w.Write(nullptr, 0).ok());
  ASSERT_EQ(w.TellP(), 0u);
  ASSERT_TRUE(w.Close().ok());

  std::remove(path.c_str());
}
