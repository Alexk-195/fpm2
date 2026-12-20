// @file_purpose Declares MappedFile, a read-only memory-mapped view of a file with a read-into-memory fallback.
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace fpm {

// Read-only view of a whole file. Uses mmap / MapViewOfFile so that opening a large catalog
// does not copy it and the OS pages it in on demand; falls back to reading the file into
// memory when mapping is not possible. The file must not be truncated while mapped.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile() { close(); }
    MappedFile(MappedFile&& o) noexcept { *this = std::move(o); }
    MappedFile& operator=(MappedFile&& o) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    // Throws std::runtime_error if the file cannot be opened or read. `path` is UTF-8.
    void open(const std::string& path);
    void close();

    const char* data() const { return data_; }
    size_t size() const { return size_; }
    bool mapped() const { return mapped_; }  // false when the read fallback was used

private:
    const char* data_ = nullptr;
    size_t size_ = 0;
    bool mapped_ = false;
    std::vector<char> fallback_;
#ifdef _WIN32
    void* view_ = nullptr;
#endif
};

}  // namespace fpm
