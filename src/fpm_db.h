// @file_purpose Declares the Database class that reads, searches, extends and writes legacy FPM catalog files (format v3/v4).
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "charset.h"

namespace fpm {

constexpr uint32_t kNoEntry = 0xFFFFFFFFu;

struct SearchOptions {
    std::string pattern;        // '*' = any run, '?' = exactly one character; no wildcard => substring
    uint32_t scope = kNoEntry;  // restrict to the subtree below this entry (kNoEntry = everything)
    bool includeChildren = false;  // when a directory matches, also list everything below it
    size_t maxResults = 0;      // 0 = unlimited
    unsigned threads = 0;       // 0 = one per hardware thread; 1 = single-threaded
};

struct SearchResult {
    std::vector<uint32_t> hits;  // entry indices in catalog order
    double millis = 0;
    unsigned threadsUsed = 1;
};

// Wildcard match used by the search; both strings must already be case-folded UTF-8.
bool wildcardMatch(std::string_view pattern, std::string_view text);

class Database {
public:
    // Throws std::runtime_error with a readable message on malformed input.
    void load(const std::string& path, Charset cs = Charset::Auto);
    void setCharset(Charset cs);  // re-decodes all names
    // Starts an empty in-memory database. `cs` is the code page names are stored in
    // (Charset::Utf8 keeps full Unicode but the original Windows program cannot show it).
    void create(const std::string& path, Charset cs);
    // Writes the database in format v4 (atomically: temp file + rename).
    void save(const std::string& path) const;

    // --- appending (new records go to the end, so subtrees stay contiguous) ---
    // parent == kNoEntry adds a top-level medium; otherwise `parent` must be the last
    // top-level subtree's most recent open chain (i.e. what a depth-first scan produces).
    // Returns the new entry index. `lossy` counts characters the code page could not store.
    uint32_t addEntry(std::string_view utf8Name, uint32_t size, uint32_t parent, size_t* lossy = nullptr);

    bool loaded() const { return !path_.empty(); }
    const std::string& path() const { return path_; }
    uint8_t formatVersion() const { return version_; }
    Charset charset() const { return effective_; }
    size_t size() const { return nodes_.size(); }  // entries incl. deleted
    size_t liveCount() const { return live_; }

    const std::string& name(uint32_t i) const { return nodes_[i].name; }
    uint32_t parent(uint32_t i) const { return nodes_[i].parent; }
    uint32_t depth(uint32_t i) const { return nodes_[i].depth; }
    uint32_t fileSize(uint32_t i) const { return nodes_[i].size; }
    bool deleted(uint32_t i) const { return nodes_[i].deleted; }
    bool isDir(uint32_t i) const { return nodes_[i].childCount > 0; }
    uint32_t childCount(uint32_t i) const { return nodes_[i].childCount; }
    // One past the last entry of the subtree rooted at i (subtrees are contiguous).
    uint32_t subtreeEnd(uint32_t i) const { return nodes_[i].subtreeEnd; }
    // Display number as shown by the original program (1-based record number).
    uint32_t number(uint32_t i) const { return i + 1; }
    // Index acceleration bits of the original program (true polarity).
    uint32_t pattern1(uint32_t i) const { return nodes_[i].pattern1; }
    uint32_t pattern2(uint32_t i) const { return nodes_[i].pattern2; }

    std::string fullPath(uint32_t i, char sep = '/') const;
    // Live direct children of `parent` (kNoEntry = top-level media entries).
    std::vector<uint32_t> children(uint32_t parent) const;
    // Total bytes of all files below i (0 for plain files).
    uint64_t subtreeBytes(uint32_t i) const;

    SearchResult search(const SearchOptions& opt) const;

private:
    struct Node {
        std::string name;    // decoded UTF-8
        std::string folded;  // case-folded name for matching
        uint32_t rawOff = 0;     // offset of the raw name bytes in stream_
        uint32_t pattern1 = 0;   // index acceleration bits (true polarity)
        uint32_t pattern2 = 0;
        uint32_t rawLen = 0;
        uint32_t size = 0;
        uint32_t parent = kNoEntry;
        uint32_t depth = 0;
        uint32_t subtreeEnd = 0;
        uint32_t childCount = 0;
        bool deleted = false;
    };
    void decodeNames();
    void generatePatterns(std::string_view upperRawName, uint32_t& p1, uint32_t& p2) const;

    std::string path_;
    std::vector<char> stream_;  // string records; bytes 0..3 reserved for the stream length
    std::array<std::string, 64> patterns_;
    std::vector<Node> nodes_;
    uint8_t version_ = 0;
    Charset requested_ = Charset::Auto;
    Charset effective_ = Charset::Cp1252;
    size_t live_ = 0;
};

}  // namespace fpm
