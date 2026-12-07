//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：中英混輸的表（判斷表、按鍵層語言辨識）共用的唯讀檔案對映
//
#ifndef RIME_ENGLISH_TABLE_FILE_H_
#define RIME_ENGLISH_TABLE_FILE_H_

#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rime {

// 唯讀 mmap 一個檔，不另外配記憶體；沒有 mmap 的平台整個檔讀進來。
// 只用標準函式庫和 mmap，可以跟用它的表一起單獨編
class EnglishTableFile {
 public:
  EnglishTableFile() = default;
  EnglishTableFile(const EnglishTableFile&) = delete;
  EnglishTableFile& operator=(const EnglishTableFile&) = delete;
  ~EnglishTableFile() {
#ifndef _WIN32
    if (mapped_ && base_)
      ::munmap(base_, size_);
#endif
  }

  // 打不開、比 min_size 小（有 mmap 的平台才查）時回傳 false，error 寫原因
  bool Open(const std::string& file, size_t min_size, std::string* error) {
#ifdef _WIN32
    std::ifstream in(file, std::ios::binary);
    if (!in) {
      *error = "cannot open";
      return false;
    }
    owned_.assign(std::istreambuf_iterator<char>(in),
                  std::istreambuf_iterator<char>());
    base_ = &owned_[0];
    size_ = owned_.size();
#else
    int fd = ::open(file.c_str(), O_RDONLY);
    if (fd < 0) {
      *error = "cannot open";
      return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < min_size) {
      ::close(fd);
      *error = "too small";
      return false;
    }
    void* base = ::mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (base == MAP_FAILED) {
      *error = "mmap failed";
      return false;
    }
    base_ = base;
    size_ = st.st_size;
    mapped_ = true;
#endif
    return true;
  }

  const char* data() const { return static_cast<const char*>(base_); }
  size_t size() const { return size_; }

 private:
  void* base_ = nullptr;
  size_t size_ = 0;
  bool mapped_ = false;
  std::string owned_;  // 沒有 mmap 的平台：整個檔讀進來
};

}  // namespace rime

#endif  // RIME_ENGLISH_TABLE_FILE_H_
