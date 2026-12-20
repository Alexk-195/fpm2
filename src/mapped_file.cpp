// @file_purpose Implements MappedFile with mmap on POSIX, MapViewOfFile on Windows, and a plain read fallback.
#include "mapped_file.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fpm {

MappedFile& MappedFile::operator=(MappedFile&& o) noexcept {
    if (this == &o) return *this;
    close();
    fallback_ = std::move(o.fallback_);
    size_ = o.size_;
    mapped_ = o.mapped_;
    data_ = mapped_ ? o.data_ : fallback_.data();
#ifdef _WIN32
    view_ = o.view_;
    o.view_ = nullptr;
#endif
    o.data_ = nullptr;
    o.size_ = 0;
    o.mapped_ = false;
    return *this;
}

void MappedFile::close() {
#ifdef _WIN32
    if (view_) UnmapViewOfFile(view_);
    view_ = nullptr;
#else
    if (mapped_ && data_) munmap(const_cast<char*>(data_), size_);
#endif
    data_ = nullptr;
    size_ = 0;
    mapped_ = false;
    fallback_.clear();
    fallback_.shrink_to_fit();
}

void MappedFile::open(const std::string& path) {
    close();
    std::filesystem::path p = std::filesystem::u8path(path);
#ifdef _WIN32
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open " + path);
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz)) { CloseHandle(f); throw std::runtime_error("Cannot read " + path); }
    size_ = static_cast<size_t>(sz.QuadPart);
    if (size_ > 0) {
        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (m) {
            view_ = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(m);  // the view keeps the mapping alive
        }
    }
    CloseHandle(f);
    if (view_) {
        data_ = static_cast<const char*>(view_);
        mapped_ = true;
        return;
    }
#else
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("Cannot open " + path);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        throw std::runtime_error("Not a regular file: " + path);
    }
    size_ = static_cast<size_t>(st.st_size);
    if (size_ > 0) {
        void* a = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
        if (a != MAP_FAILED) {
            data_ = static_cast<const char*>(a);
            mapped_ = true;
        }
    }
    ::close(fd);
    if (mapped_) return;
#endif
    // Fallback: empty file or a file system that cannot be mapped.
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open " + path);
    fallback_.assign(std::istreambuf_iterator<char>(in), {});
    size_ = fallback_.size();
    data_ = fallback_.data();
}

}  // namespace fpm
