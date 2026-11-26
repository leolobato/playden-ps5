// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An Epic install's text lists (.playden-files and an update's lists), one line at a time through stdio (the
// console's libc has no locale support for streams). A list is read without a size limit: a game with many files has
// a long one, and only a line is held at a time. A link or anything but a regular file isn't opened (O_NONBLOCK: a FIFO
// with no writer would otherwise block the open before the check).

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace playden::epic {

inline constexpr std::size_t kMaxListLineBytes = 64 * 1024;

class LineReader {
 public:
  explicit LineReader(const std::string& path) : buffer_(new char[kMaxListLineBytes + 2]) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || !(file_ = ::fdopen(fd, "rb"))) ::close(fd);
  }
  ~LineReader() {
    if (file_) std::fclose(file_);
  }
  LineReader(const LineReader&) = delete;
  LineReader& operator=(const LineReader&) = delete;
  bool open() const { return file_ != nullptr; }
  bool failed() const { return file_ && std::ferror(file_) != 0; }
  // A line without its end; `complete` false for a torn last line or one too long (skipped to its end, and longer
  // than kMaxListLineBytes).
  bool Next(std::string* line, bool* complete) {
    line->clear();
    *complete = false;
    if (!file_ || !std::fgets(buffer_.get(), static_cast<int>(kMaxListLineBytes + 2), file_)) return false;
    std::size_t length = std::strlen(buffer_.get());
    if (length > 0 && buffer_[length - 1] == '\n') {
      *complete = true;
      --length;
      if (length > 0 && buffer_[length - 1] == '\r') --length;
    } else if (length > kMaxListLineBytes) {
      int c = 0;
      while ((c = std::fgetc(file_)) != EOF && c != '\n') {}
    }
    line->assign(buffer_.get(), length);
    return true;
  }

 private:
  std::FILE* file_ = nullptr;
  std::unique_ptr<char[]> buffer_;
};

}  // namespace playden::epic
