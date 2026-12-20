// @file_purpose Declares the Database class that reads, searches, extends and writes legacy FPM catalog files (format v3-v5).
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "charset.h"
#include "mapped_file.h"

namespace fpm {

constexpr uint32_t kNoEntry = 0xFFFFFFFFu;

struct SearchOptions {
    // '*' = any run, '?' = exactly one character. Like the original program, the pattern must
    // match the whole name: "readme" finds only files named exactly readme, "*readme*" finds
    // names containing it.
    std::string pattern;
    // The match is case-insensitive by default; with this set, "Readme" no longer finds "README".
    bool caseSensitive = false;
    // "Contains" convenience: a '*' is added at the front and at the back where missing, so
    // "readme", "readme*" and "a?c" mean "*readme*", "*readme*" and "*a?c*".
    bool contains = false;
    uint32_t scope = kNoEntry;  // restrict to the subtree below this entry (kNoEntry = everything)
    bool includeChildren = false;  // when a directory matches, also list everything below it
    size_t maxResults = 0;      // 0 = unlimited
    unsigned threads = 0;       // 0 = one per hardware thread; 1 = single-threaded
    size_t minPerThread = 262144;  // entries per thread below which another thread is not worth starting
    // Interactive use: stop early. The result then holds the complete hits of a prefix of the
    // catalog (SearchResult::complete is false, scanned says how far it got).
    const std::atomic<bool>* cancel = nullptr;  // set to true from any thread to abort
    double timeBudgetMs = 0;                    // stop after this many milliseconds (0 = unlimited)
};

struct SearchResult {
    std::vector<uint32_t> hits;  // entry indices in catalog order
    double millis = 0;
    unsigned threadsUsed = 1;
    size_t prehits = 0;  // records that passed the index prefilter and were compared by name
    bool complete = true;    // false: stopped by cancel/time budget before the whole range was searched
    bool truncated = false;  // more hits existed than maxResults
    size_t scanned = 0;      // entries of the range that were searched (a prefix of it)
    size_t total = 0;        // size of the range
};

// Wildcard match used by the search; both strings must already be case-folded UTF-8.
bool wildcardMatch(std::string_view pattern, std::string_view text);

// The file does not record which 8-bit code page its names use, and one file can mix
// media scanned on different machines. So the character set is tracked per medium
// (top-level entry) and auto-detected for each one separately.
class Database {
public:
    // Newest file format this program reads and the one it always writes. Version 5 is the
    // layout of version 4 (complemented index bits) plus optional 4-byte size trailers after
    // a record's name for files of 4 GiB or more. The original program (engine 4) opens it
    // without complaint (it only rejects files older than itself) and never reads past a name.
    static constexpr uint8_t kEngineVersion = 5;
    static constexpr uint8_t kOldestSupportedVersion = 3;

    // Throws std::runtime_error with a readable message on malformed input: unknown
    // parent ids, records that are not stored depth-first, and out-of-range offsets are
    // all rejected. The file is memory-mapped, not copied.
    void load(const std::string& path, Charset cs = Charset::Auto);
    // `cs` is the code page new media are stored in (Charset::Utf8 keeps full Unicode but
    // the original Windows program cannot show it).
    void create(const std::string& path, Charset cs);
    // Writes the database in the current format, kEngineVersion (atomically: temp file + rename).
    void save(const std::string& path);

    // Charset::Auto = detect per medium; anything else forces that code page everywhere.
    void setCharset(Charset cs);
    Charset requestedCharset() const { return requested_; }
    Charset charset() const;                        // code page of the largest medium
    Charset charsetOfMedium(uint32_t topLevel) const;  // `topLevel` must be a top-level entry
    std::string charsetSummary() const;             // e.g. "Windows-1251 (Cyrillic) + Windows-1252 (Western)"
    // Code page new media should use to stay readable by the original program: the
    // dominant legacy code page of this database, or UTF-8 for new/UTF-8 databases.
    Charset preferredWriteCharset() const;
    void setWriteCharset(Charset cs) { writeCharset_ = cs == Charset::Auto ? Charset::Utf8 : cs; }

    bool loaded() const { return !path_.empty(); }
    const std::string& path() const { return path_; }
    uint8_t formatVersion() const { return version_; }  // of the file as loaded; kEngineVersion after create()/save()
    size_t size() const { return nodes_.size(); }  // entries incl. deleted
    size_t liveCount() const { return live_; }
    bool memoryMapped() const { return map_.mapped(); }

    const std::string& name(uint32_t i) const { return nodes_[i].name; }
    uint32_t parent(uint32_t i) const { return nodes_[i].parent; }
    uint32_t depth(uint32_t i) const { return nodes_[i].depth; }
    uint64_t fileSize(uint32_t i) const { return nodes_[i].size; }  // full 64-bit size
    bool deleted(uint32_t i) const { return nodes_[i].deleted; }
    bool isDir(uint32_t i) const { return nodes_[i].childCount > 0; }
    uint32_t childCount(uint32_t i) const { return nodes_[i].childCount; }
    // One past the last entry of the subtree rooted at i (subtrees are contiguous).
    uint32_t subtreeEnd(uint32_t i) const { return nodes_[i].subtreeEnd; }
    // Display number as shown by the original program (1-based record number).
    uint32_t number(uint32_t i) const { return i + 1; }
    // Index acceleration bits of the original program (true polarity).
    uint32_t pattern1(uint32_t i) const { return static_cast<uint32_t>(bits_[i]); }
    uint32_t pattern2(uint32_t i) const { return static_cast<uint32_t>(bits_[i] >> 32); }

    std::string fullPath(uint32_t i, char sep = '/') const;
    // Live direct children of `parent` (kNoEntry = top-level media entries).
    std::vector<uint32_t> children(uint32_t parent) const;
    // Total bytes of all files below i (0 for plain files).
    uint64_t subtreeBytes(uint32_t i) const;

    SearchResult search(const SearchOptions& opt) const;

    // --- index patterns -------------------------------------------------------------
    // The header holds 64 wildcard patterns; every record carries one bit per pattern saying
    // whether its upper-cased name matches. The original program used the bits to skip
    // records quickly, so they must be consistent with the patterns when the file is saved.
    static constexpr size_t kPatternCount = 64;
    std::string pattern(size_t i) const;       // as UTF-8, for display and editing
    size_t patternHits(size_t i) const;        // live records whose bit for pattern i is set
    // Replaces pattern i (0..62; 63 must stay "*": a record with no bits set counts as deleted)
    // and recomputes all index bits. Throws std::runtime_error on a bad number or empty pattern.
    void setPattern(size_t i, std::string_view utf8Pattern);
    // Recomputes the index bits of all live records, spread over `threads` threads (0 = one per
    // hardware thread; fewer if there are fewer than `minPerThread` records per thread).
    void reindex(unsigned threads = 0, size_t minPerThread = 65536);

    // --- appending (new records go to the end, so subtrees stay contiguous) ---
    // parent == kNoEntry starts a new medium stored in the write charset; otherwise `parent`
    // must belong to the last medium (what a depth-first scan produces). Returns the new
    // entry index. `lossy` counts characters the code page could not store.
    // `size` is stored as 32 bits in the record like the original, plus a 4-byte trailer with the
    // high half for files of 4 GiB or more (invisible to the original program).
    uint32_t addEntry(std::string_view utf8Name, uint64_t size, uint32_t parent, size_t* lossy = nullptr);
    // Drops everything from top-level entry `firstIdx` on. Only possible for media added
    // since load()/create(), because the loaded file itself is immutable.
    void removeFrom(uint32_t firstIdx);

private:
    struct Node {
        std::string name;    // decoded UTF-8
        std::string folded;  // case-folded name for matching
        uint32_t rawOff = 0;     // logical stream offset of the raw name bytes
        uint32_t rawLen = 0;
        uint64_t size = 0;
        uint32_t parent = kNoEntry;
        uint32_t depth = 0;
        uint32_t subtreeEnd = 0;
        uint32_t childCount = 0;
        bool deleted = false;
    };
    struct Medium {
        uint32_t first = 0;      // index of the top-level entry; the medium ends at the next one
        Charset cs = Charset::Cp1252;
        bool determined = false; // false: all names ASCII, so the code page is irrelevant
    };

    // The string stream is the first `mappedLen_` bytes of the mapped file followed by `tail_`
    // (records appended in this session). Offsets are positions in that logical stream.
    size_t streamSize() const { return mappedLen_ + tail_.size(); }
    const char* streamPtr(size_t off) const {
        return off < mappedLen_ ? map_.data() + off : tail_.data() + (off - mappedLen_);
    }
    uint32_t recordId(const Node& nd) const { return nd.rawOff - 8 - nd.rawLen - 1; }
    void decodeNames();
    // `upperRawName` must be NUL terminated (the stream stores it that way).
    void generatePatterns(const char* upperRawName, uint32_t& p1, uint32_t& p2) const;
    void materialize();  // copies the mapped part into tail_ so the file can be replaced (Windows)

    std::string path_;
    MappedFile map_;
    size_t mappedLen_ = 0;
    std::vector<char> tail_;
    std::array<std::string, 64> patterns_;
    std::vector<Node> nodes_;
    // Index bits of all records (pattern1 | pattern2 << 32) in a flat array, like the original
    // index table: the search prefilter streams through it without touching the nodes.
    std::vector<uint64_t> bits_;
    std::vector<Medium> mediums_;
    uint8_t version_ = 0;
    Charset requested_ = Charset::Auto;
    Charset writeCharset_ = Charset::Utf8;
    size_t live_ = 0;
};

}  // namespace fpm
