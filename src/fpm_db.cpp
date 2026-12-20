// @file_purpose Implements parsing and writing of the FPM file format, tree queries, appending records and parallel wildcard search.
#include "fpm_db.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <thread>

namespace fpm {

namespace {

constexpr size_t kIndexRecordBytes = 20;  // id, parent id, ~pattern1, ~pattern2, marker
constexpr size_t kIndexHeaderBytes = 20;
constexpr size_t kNumPatterns = 64;

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error(msg); }

// Bounds-checked little-endian read (the file format is x86 native).
uint32_t rd32(const char* d, size_t n, size_t off) {
    if (off > n || n - off < 4) fail("Corrupt database: read past the end of the file");
    uint32_t v;
    std::memcpy(&v, d + off, 4);
    return v;
}

// Vocabulary source code, documents and archives.
// Existing databases keep the patterns stored in their header.
const char* const kDefaultPatterns[kNumPatterns] = {
    "*A*", "*B*", "*C*", "*D*", "*E*", "*F*", "*G*", "*H*", "*I*", "*J*", "*K*", "*L*", "*M*",
    "*N*", "*O*", "*P*", "*Q*", "*R*", "*S*", "*T*", "*U*", "*V*", "*W*", "*X*", "*Y*", "*Z*",
    "*_*", "*-*", "*.*", "*1*", "*2*", "*3*", "*4*", "*5*", "*6*", "*7*", "*8*", "*9*",
    "*0*", "*.MP*", "*.JP*G", "*.MD", "*.TXT", "*.EXE", "*", "*.PDF", "*.C*", "*.H*", "*.PY",
    "*.ZIP", "*.GZ", "*", "*", "*", "*.DOC*", "*.JS", "*<*>*", "*OU*", "*EA*", "*SH*", "*", "*",
    "*", "*"};

// Byte-wise glob (no UTF-8 awareness): the original index patterns work on raw code page bytes.
bool matchBytes(const char* p, const char* s) {
    const char* starP = nullptr;
    const char* starS = nullptr;
    while (*s) {
        if (*p == '*') { starP = ++p; starS = s; }
        else if (*p == '?' || *p == *s) { ++p; ++s; }
        else if (starP) { p = starP; s = ++starS; }
        else return false;
    }
    while (*p == '*') ++p;
    return *p == 0;
}

void put32(std::string& o, uint32_t v) { o.append(reinterpret_cast<const char*>(&v), 4); }

// True if `s` has 8-bit bytes but never two in a row.
bool hasOnlyIsolatedHighBytes(std::string_view s) {
    bool any = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (static_cast<unsigned char>(s[i]) < 0x80) continue;
        if (i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x80) return false;
        any = true;
    }
    return any;
}

bool isLegacy(Charset cs) { return cs == Charset::Cp1251 || cs == Charset::Cp1252 || cs == Charset::Latin1; }

}  // namespace

bool wildcardMatch(std::string_view p, std::string_view s) {
    // Iterative glob with single-point backtracking; '?' consumes one UTF-8 character.
    size_t pi = 0, si = 0, starP = std::string_view::npos, starS = 0;
    while (si < s.size()) {
        if (pi < p.size() && p[pi] == '*') {
            starP = ++pi;
            starS = si;
        } else if (pi < p.size() && p[pi] == '?') {
            nextCodepoint(s, si);
            ++pi;
        } else if (pi < p.size() && p[pi] == s[si]) {
            ++pi;
            ++si;
        } else if (starP != std::string_view::npos) {
            pi = starP;
            si = starS;
            nextCodepoint(s, si);
            starS = si;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

void Database::load(const std::string& path, Charset cs) {
    MappedFile mf;
    mf.open(path);
    const char* d = mf.data();
    const size_t n = mf.size();
    if (n < 64) fail("File is too small to be an FPM database");

    // Layout: [u32 dataEnd][string records ...] @dataEnd: [u32 offsetToIndex]
    //         "FPM-DB\0" u8 version, header fields, 64 pattern strings, ... @+offsetToIndex: index table.
    const size_t hdr = rd32(d, n, 0);
    if (hdr < 4 || hdr + 4 + 7 + 1 > n) fail("Not an FPM database (bad header offset)");
    if (std::memcmp(d + hdr + 4, "FPM-DB", 7) != 0) fail("Not an FPM database (missing FPM-DB signature)");
    const uint8_t version = static_cast<uint8_t>(d[hdr + 11]);
    if (version < kOldestSupportedVersion || version > kEngineVersion)
        fail("Unsupported FPM database version " + std::to_string(version) + " (supported: " +
             std::to_string(kOldestSupportedVersion) + "-" + std::to_string(kEngineVersion) + ")");
    const size_t tab = hdr + rd32(d, n, hdr);
    if (tab + kIndexHeaderBytes > n) fail("Corrupt database: index table lies outside the file");

    std::array<std::string, kNumPatterns> patterns;
    size_t pp = hdr + 4 + 7 + 1 + 12 + 2;  // after signature, version, 3 u32 fields, 2 bools
    for (std::string& pat : patterns) {
        const char* end = pp < tab ? static_cast<const char*>(std::memchr(d + pp, 0, tab - pp)) : nullptr;
        if (!end) fail("Corrupt database: truncated pattern list");
        pat.assign(static_cast<const char*>(d + pp), end);
        pp = static_cast<size_t>(end - d) + 1;
    }

    const size_t firstRec = rd32(d, n, tab);
    const size_t firstFree = rd32(d, n, tab + 8);
    if (firstFree < firstRec || firstRec != kIndexHeaderBytes || tab + firstFree > n)
        fail("Corrupt database: bad index table header");
    const size_t count = (firstFree - firstRec) / kIndexRecordBytes;

    std::vector<Node> nodes(count);
    std::vector<uint64_t> bits(count);
    std::vector<uint32_t> ids(count);
    std::vector<uint32_t> chain;  // open ancestors of the record being read (root .. previous record)
    size_t live = 0;
    auto closeChainTo = [&](size_t keep, uint32_t at) {
        while (chain.size() > keep) {
            nodes[chain.back()].subtreeEnd = at;
            chain.pop_back();
        }
    };
    for (uint32_t i = 0; i < count; ++i) {
        const std::string rec = "record " + std::to_string(i + 1);
        const size_t r = tab + firstRec + i * kIndexRecordBytes;
        uint32_t id = rd32(d, n, r), pid = rd32(d, n, r + 4);
        uint32_t p1 = rd32(d, n, r + 8), p2 = rd32(d, n, r + 12);
        if (version >= 4) { p1 = ~p1; p2 = ~p2; }  // v4 and later store the complement
        Node& nd = nodes[i];
        bits[i] = p1 | static_cast<uint64_t>(p2) << 32;
        nd.deleted = (p1 == 0 && p2 == 0);  // deleted records have their pattern bits cleared
        if (id < 4 || static_cast<size_t>(id) + 8 > hdr) fail("Corrupt database: " + rec + " has a bad stream offset");
        if (i > 0 && id <= ids[i - 1]) fail("Corrupt database: " + rec + " is out of order in the string stream");
        ids[i] = id;
        const uint32_t len = rd32(d, n, id + 4);
        if (static_cast<size_t>(id) + 8 + 2 * (static_cast<size_t>(len) + 1) > hdr)
            fail("Corrupt database: " + rec + " overruns the string stream");
        nd.size = rd32(d, n, id);
        nd.rawLen = len;
        nd.rawOff = id + 8 + len + 1;  // skip upper-case copy, use the original-case string

        // The parent must be an earlier record (PID < ID) that is still open, i.e. records
        // are stored depth-first. Search/browse rely on contiguous subtrees.
        if (pid == 0) {
            closeChainTo(0, i);
        } else {
            auto it = std::lower_bound(ids.begin(), ids.begin() + i, pid);
            if (it == ids.begin() + i || *it != pid) fail("Corrupt database: " + rec + " refers to an unknown parent");
            uint32_t p = static_cast<uint32_t>(it - ids.begin());
            size_t keep = chain.size();
            while (keep > 0 && chain[keep - 1] != p) --keep;
            if (keep == 0) fail("Corrupt database: " + rec + " is not stored depth-first");
            closeChainTo(keep, i);
            nd.parent = p;
            if (!nd.deleted) ++nodes[p].childCount;
        }
        nd.depth = static_cast<uint32_t>(chain.size());
        chain.push_back(i);
        if (!nd.deleted) ++live;
    }
    closeChainTo(0, static_cast<uint32_t>(count));

    // Size trailers: records follow each other without gaps in files written by the original
    // program, so 4 or more spare bytes after a record's name hold the high half of its size.
    for (uint32_t i = 0; i < count; ++i) {
        const size_t recEnd = static_cast<size_t>(ids[i]) + 8 + 2 * (static_cast<size_t>(nodes[i].rawLen) + 1);
        const size_t next = i + 1 < count ? ids[i + 1] : hdr;
        if (next >= recEnd + 4) nodes[i].size |= static_cast<uint64_t>(rd32(d, n, recEnd)) << 32;
    }

    std::vector<Medium> mediums;
    for (uint32_t i = 0; i < count; ++i)
        if (nodes[i].parent == kNoEntry) mediums.push_back({i, Charset::Cp1252, false});

    // Everything validated: commit.
    path_ = path;
    map_ = std::move(mf);
    mappedLen_ = hdr;
    tail_.clear();
    patterns_ = std::move(patterns);
    nodes_ = std::move(nodes);
    bits_ = std::move(bits);
    mediums_ = std::move(mediums);
    version_ = version;
    live_ = live;
    requested_ = cs;
    decodeNames();
    writeCharset_ = preferredWriteCharset();
}

void Database::create(const std::string& path, Charset cs) {
    path_ = path;
    map_.close();
    mappedLen_ = 0;
    tail_.assign(4, 0);  // reserved for the stream length
    for (size_t i = 0; i < kNumPatterns; ++i) patterns_[i] = kDefaultPatterns[i];
    nodes_.clear();
    bits_.clear();
    mediums_.clear();
    version_ = kEngineVersion;
    live_ = 0;
    requested_ = Charset::Auto;
    setWriteCharset(cs);
}

void Database::setCharset(Charset cs) {
    requested_ = cs;
    decodeNames();
}

void Database::decodeNames() {
    for (size_t m = 0; m < mediums_.size(); ++m) {
        Medium& md = mediums_[m];
        const uint32_t b = md.first;
        const uint32_t e = m + 1 < mediums_.size() ? mediums_[m + 1].first : static_cast<uint32_t>(nodes_.size());
        if (requested_ != Charset::Auto) {
            md.cs = requested_;
            md.determined = true;
            continue;
        }
        std::vector<std::string> sample;
        bool high = false;
        const size_t step = std::max<size_t>(1, (e - b) / 20000);
        for (size_t i = b; i < e; i += step) {
            sample.emplace_back(streamPtr(nodes_[i].rawOff), nodes_[i].rawLen);
            for (unsigned char c : sample.back()) high = high || c >= 0x80;
        }
        md.determined = high;
        md.cs = high ? detectCharset(sample.data(), sample.size()) : Charset::Cp1252;
    }
    // ASCII-only media carry no information; give them the dominant code page.
    if (requested_ == Charset::Auto) {
        Charset dom = charset();
        for (Medium& md : mediums_) if (!md.determined) md.cs = dom;
    }
    for (size_t m = 0; m < mediums_.size(); ++m) {
        const uint32_t b = mediums_[m].first;
        const uint32_t e = m + 1 < mediums_.size() ? mediums_[m + 1].first : static_cast<uint32_t>(nodes_.size());
        for (uint32_t i = b; i < e; ++i) {
            Node& nd = nodes_[i];
            std::string_view raw(streamPtr(nd.rawOff), nd.rawLen);
            Charset cs = mediums_[m].cs;
            // Auto mode: Cyrillic text always comes in runs of letters, while a Western name in a
            // Cyrillic medium ("Einf\xFChrung") has only isolated accented bytes. Decode those
            // names as Windows-1252 so mixed media stay readable.
            if (requested_ == Charset::Auto && cs == Charset::Cp1251 && hasOnlyIsolatedHighBytes(raw)) cs = Charset::Cp1252;
            nd.name = toUtf8(raw, cs);
            nd.folded = foldCase(nd.name);
        }
    }
}

Charset Database::charset() const {
    // Largest medium wins; media with actual high bytes are preferred over ASCII-only ones.
    Charset best = writeCharset_;
    size_t bestSize = 0;
    bool bestDetermined = false;
    for (size_t m = 0; m < mediums_.size(); ++m) {
        size_t sz = (m + 1 < mediums_.size() ? mediums_[m + 1].first : nodes_.size()) - mediums_[m].first;
        bool better = (mediums_[m].determined && !bestDetermined) ||
                      (mediums_[m].determined == bestDetermined && sz > bestSize);
        if (better) { best = mediums_[m].cs; bestSize = sz; bestDetermined = mediums_[m].determined; }
    }
    return best;
}

Charset Database::charsetOfMedium(uint32_t topLevel) const {
    auto it = std::lower_bound(mediums_.begin(), mediums_.end(), topLevel,
                               [](const Medium& m, uint32_t v) { return m.first < v; });
    return it != mediums_.end() && it->first == topLevel ? it->cs : writeCharset_;
}

std::string Database::charsetSummary() const {
    if (requested_ != Charset::Auto) return charsetName(requested_);
    std::vector<Charset> seen;
    for (const Medium& md : mediums_)
        if (md.determined && std::find(seen.begin(), seen.end(), md.cs) == seen.end()) seen.push_back(md.cs);
    if (seen.empty()) return mediums_.empty() ? "empty" : "ASCII only";
    std::string out;
    for (Charset cs : seen) out += (out.empty() ? "" : " + ") + std::string(charsetName(cs));
    return out;
}

Charset Database::preferredWriteCharset() const {
    if (mediums_.empty()) return writeCharset_;
    Charset dom = charset();
    return isLegacy(dom) ? dom : Charset::Utf8;
}

void Database::generatePatterns(const char* upperRawName, uint32_t& p1, uint32_t& p2) const {
    p1 = p2 = 0;
    for (size_t i = 0; i < kNumPatterns; ++i) {
        if (!matchBytes(patterns_[i].c_str(), upperRawName)) continue;
        if (i < 32) p1 |= 1u << i;
        else p2 |= 1u << (i - 32);
    }
}

std::string Database::pattern(size_t i) const {
    if (i >= kNumPatterns) fail("pattern number out of range");
    return toUtf8(patterns_[i], charset());
}

size_t Database::patternHits(size_t i) const {
    if (i >= kNumPatterns) fail("pattern number out of range");
    size_t n = 0;
    for (size_t k = 0; k < nodes_.size(); ++k)
        if (!nodes_[k].deleted) n += (bits_[k] >> i) & 1u;
    return n;
}

void Database::setPattern(size_t i, std::string_view utf8Pattern) {
    if (i > kNumPatterns - 2) fail("pattern " + std::to_string(i) + " cannot be changed (valid: 0-62; 63 must stay '*')");
    if (utf8Pattern.empty()) fail("a pattern must not be empty");
    // Patterns are matched against upper-cased raw bytes, so store them the same way.
    patterns_[i] = upperRaw(fromUtf8(utf8Pattern, charset()), charset());
    reindex();
}

void Database::reindex(unsigned threads, size_t minPerThread) {
    // Every record is independent and writes only its own slot of bits_, so the range is cut
    // into contiguous chunks, one per thread. The upper-cased names are read straight from the
    // stream, where they are stored NUL terminated.
    auto work = [this](size_t from, size_t to) {
        for (size_t i = from; i < to; ++i) {
            const Node& nd = nodes_[i];
            if (nd.deleted) continue;  // stays deleted: its bits remain cleared
            uint32_t p1, p2;
            generatePatterns(streamPtr(recordId(nd) + 8), p1, p2);
            bits_[i] = p1 | static_cast<uint64_t>(p2) << 32;
        }
    };
    const size_t total = nodes_.size();
    unsigned want = threads ? threads : std::max(1u, std::thread::hardware_concurrency());
    unsigned n = static_cast<unsigned>(std::min<size_t>(want, std::max<size_t>(1, total / std::max<size_t>(1, minPerThread))));
    if (n <= 1) {
        work(0, total);
        return;
    }
    std::vector<std::thread> pool;
    const size_t chunk = (total + n - 1) / n;
    for (unsigned t = 1; t < n; ++t) pool.emplace_back(work, std::min(total, t * chunk), std::min(total, (t + 1) * chunk));
    work(0, std::min(total, chunk));
    for (std::thread& th : pool) th.join();
}

uint32_t Database::addEntry(std::string_view utf8Name, uint64_t size, uint32_t parent, size_t* lossy) {
    if (parent != kNoEntry && (parent >= nodes_.size() || nodes_[parent].subtreeEnd != nodes_.size()))
        fail("addEntry: parent must belong to the most recently added subtree");
    const uint32_t idx = static_cast<uint32_t>(nodes_.size());
    if (parent == kNoEntry) mediums_.push_back({idx, writeCharset_, true});
    const Charset cs = mediums_.back().cs;

    std::string raw = fromUtf8(utf8Name, cs, lossy);
    std::string up = upperRaw(raw, cs);
    Node nd;
    nd.size = size;
    nd.rawLen = static_cast<uint32_t>(raw.size());
    const uint32_t id = static_cast<uint32_t>(streamSize());
    {
        std::string rec;
        put32(rec, static_cast<uint32_t>(size));  // low half, exactly what the original stores
        put32(rec, nd.rawLen);
        rec += up; rec.push_back('\0');
        rec += raw; rec.push_back('\0');
        if (size >> 32) put32(rec, static_cast<uint32_t>(size >> 32));  // trailer, ignored by the original
        tail_.insert(tail_.end(), rec.begin(), rec.end());
    }
    nd.rawOff = id + 8 + nd.rawLen + 1;
    uint32_t p1, p2;
    generatePatterns(up.c_str(), p1, p2);
    bits_.push_back(p1 | static_cast<uint64_t>(p2) << 32);
    nd.name = std::string(utf8Name);
    nd.folded = foldCase(nd.name);
    nd.parent = parent;
    nd.subtreeEnd = idx + 1;
    nd.depth = parent == kNoEntry ? 0 : nodes_[parent].depth + 1;
    nodes_.push_back(std::move(nd));
    for (uint32_t a = parent; a != kNoEntry; a = nodes_[a].parent) nodes_[a].subtreeEnd = idx + 1;
    if (parent != kNoEntry) ++nodes_[parent].childCount;
    ++live_;
    return idx;
}

void Database::removeFrom(uint32_t firstIdx) {
    if (firstIdx >= nodes_.size() || nodes_[firstIdx].parent != kNoEntry)
        fail("removeFrom: not a top-level entry");
    const uint32_t startId = recordId(nodes_[firstIdx]);
    if (startId < mappedLen_) fail("removeFrom: records loaded from the file cannot be removed");
    for (size_t i = firstIdx; i < nodes_.size(); ++i) if (!nodes_[i].deleted) --live_;
    tail_.resize(startId - mappedLen_);
    nodes_.resize(firstIdx);
    bits_.resize(firstIdx);
    while (!mediums_.empty() && mediums_.back().first >= firstIdx) mediums_.pop_back();
}

void Database::materialize() {
    std::vector<char> all(map_.data(), map_.data() + mappedLen_);
    all.insert(all.end(), tail_.begin(), tail_.end());
    tail_ = std::move(all);
    mappedLen_ = 0;
    map_.close();
}

void Database::save(const std::string& path) {
    namespace fs = std::filesystem;
    const uint32_t hdr = static_cast<uint32_t>(streamSize());
    std::string out;  // everything after the string stream
    std::string h("FPM-DB", 6);
    h.push_back('\0');
    h.push_back(static_cast<char>(kEngineVersion));
    put32(h, 0); put32(h, 0); put32(h, 0);  // transient search state of the original program
    h.push_back(1); h.push_back(1);
    for (const std::string& pat : patterns_) { h += pat; h.push_back('\0'); }
    put32(out, 4 + static_cast<uint32_t>(h.size()));  // offsetToIndex is relative to hdr
    out += h;

    // One spare record beyond the used ones: the original keeps a sentinel there.
    const uint32_t n = static_cast<uint32_t>(nodes_.size());
    put32(out, kIndexHeaderBytes);
    put32(out, 5);
    put32(out, kIndexHeaderBytes + n * kIndexRecordBytes);        // first free record
    put32(out, kIndexHeaderBytes + (n + 2) * kIndexRecordBytes);  // total memory
    put32(out, kIndexHeaderBytes + (n + 1) * kIndexRecordBytes);  // last free record
    for (uint32_t i = 0; i < n; ++i) {
        const Node& nd = nodes_[i];
        put32(out, recordId(nd));
        put32(out, nd.parent == kNoEntry ? 0 : recordId(nodes_[nd.parent]));
        put32(out, ~pattern1(i));
        put32(out, ~pattern2(i));
        put32(out, 0);
    }
    out.append(2 * kIndexRecordBytes, '\0');

    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(fs::u8path(tmp), std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(&hdr), 4);
        if (mappedLen_ > 0) f.write(map_.data() + 4, static_cast<std::streamsize>(mappedLen_ - 4));
        const size_t skip = mappedLen_ > 0 ? 0 : 4;  // without a mapping the tail starts with the length slot
        f.write(tail_.data() + skip, static_cast<std::streamsize>(tail_.size() - skip));
        f.write(out.data(), static_cast<std::streamsize>(out.size()));
        if (!f) fail("Cannot write " + tmp);
    }
#ifdef _WIN32
    if (map_.mapped()) materialize();  // a mapped file cannot be replaced on Windows
#endif
    std::remove(path.c_str());  // rename() does not replace an existing file on Windows
    if (std::rename(tmp.c_str(), path.c_str()) != 0) fail("Cannot replace " + path);
    version_ = kEngineVersion;  // what is in memory is now what is on disk
}

std::string Database::fullPath(uint32_t i, char sep) const {
    std::vector<uint32_t> chain;
    for (uint32_t k = i; k != kNoEntry; k = nodes_[k].parent) chain.push_back(k);
    std::string out;
    for (size_t k = chain.size(); k-- > 0;) {
        const std::string& n = nodes_[chain[k]].name;
        out += n;
        // Media labels such as "F:\\" or "/" already end in a separator.
        if (k && !n.empty() && n.back() != '/' && n.back() != '\\') out += sep;
    }
    return out;
}

std::vector<uint32_t> Database::children(uint32_t parent) const {
    std::vector<uint32_t> out;
    uint32_t i = parent == kNoEntry ? 0 : parent + 1;
    uint32_t end = parent == kNoEntry ? static_cast<uint32_t>(nodes_.size()) : nodes_[parent].subtreeEnd;
    while (i < end) {
        if (!nodes_[i].deleted) out.push_back(i);
        i = nodes_[i].subtreeEnd;  // skip over the child's own subtree
    }
    return out;
}

uint64_t Database::subtreeBytes(uint32_t i) const {
    uint64_t sum = 0;
    for (uint32_t k = i + 1; k < nodes_[i].subtreeEnd; ++k)
        if (!nodes_[k].deleted && nodes_[k].childCount == 0) sum += nodes_[k].size;
    return sum;
}

SearchResult Database::search(const SearchOptions& opt) const {
    const auto t0 = std::chrono::steady_clock::now();
    SearchResult res;
    std::string pat = opt.caseSensitive ? opt.pattern : foldCase(opt.pattern);
    if (opt.contains) {
        if (pat.empty() || pat.front() != '*') pat.insert(pat.begin(), '*');
        if (pat.back() != '*') pat.push_back('*');
    }
    // A pattern with no wildcard at all is an exact (folded) name comparison, and plain
    // "*text*" needs no wildcard machinery: a substring search is much faster.
    const bool exact = pat.find_first_of("*?") == std::string::npos;
    const bool literal = !exact && pat.size() > 2 && pat.front() == '*' && pat.find_first_of("*?", 1) == pat.size() - 1;
    const std::string_view lit = literal ? std::string_view(pat).substr(1, pat.size() - 2) : std::string_view();

    // Index prefilter (built on upper-cased names, so it is also right for case-sensitive
    // searches: a record that matches "Fpm" exactly certainly matches "FPM" ignoring case).
    // As in the original program: every pattern that the filter text itself
    // matches must also match the record, so a record whose bit for such a pattern is clear
    // cannot be a hit. Only patterns that make this implication sound are used: pure ASCII
    // and without '?' (then the filter's literal characters are a subset of the record's).
    // ASCII only also keeps the bits usable for records whose accented letters the original
    // program did not upper-case.
    uint64_t need = 0;
    {
        std::string up = pat;
        for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch -= 32;
        for (size_t i = 0; i < kNumPatterns; ++i) {
            const std::string& p = patterns_[i];
            bool safe = !p.empty() && std::none_of(p.begin(), p.end(), [](char ch) { return ch == '?' || static_cast<unsigned char>(ch) >= 0x80; });
            if (safe && matchBytes(p.c_str(), up.c_str())) need |= 1ull << i;
        }
    }

    uint32_t begin = 0, end = static_cast<uint32_t>(nodes_.size());
    if (opt.scope != kNoEntry && opt.scope < nodes_.size()) {
        begin = opt.scope + 1;
        end = nodes_[opt.scope].subtreeEnd;
    }

    // Phase 1 (parallel): prefilter on the flat bit array, then compare names of the
    // survivors. Deleted records have no bits set and never survive ("*" is always required).
    // The range is cut into blocks that the threads take in order; between blocks they check
    // for cancellation and the time budget. Because blocks are handed out in catalog order,
    // the completed blocks always form a prefix, which is what an interrupted search reports.
    constexpr size_t kBlock = 16384;
    const size_t span = end - begin;
    const size_t nblocks = (span + kBlock - 1) / kBlock;
    const bool timed = opt.timeBudgetMs > 0;
    const auto deadline = t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                   std::chrono::duration<double, std::milli>(opt.timeBudgetMs));
    std::vector<uint8_t> match(span, 0);
    std::vector<uint8_t> done(nblocks, 0);
    std::vector<size_t> blockPrehits(nblocks, 0);
    std::atomic<size_t> nextBlock{0};
    std::atomic<bool> stop{false};
    auto worker = [&] {
        const uint64_t* bits = bits_.data() + begin;
        for (;;) {
            const size_t b = nextBlock.fetch_add(1);
            if (b >= nblocks || stop.load(std::memory_order_relaxed)) return;
            if ((opt.cancel && opt.cancel->load(std::memory_order_relaxed)) || (timed && std::chrono::steady_clock::now() >= deadline)) {
                stop = true;
                return;
            }
            const size_t from = b * kBlock, to = std::min(span, from + kBlock);
            size_t pre = 0;
            for (size_t k = from; k < to; ++k) {
                if ((need & ~bits[k]) != 0) continue;
                ++pre;
                const Node& nd = nodes_[begin + k];
                const std::string& name = opt.caseSensitive ? nd.name : nd.folded;
                match[k] = exact ? name == pat : literal ? name.find(lit) != std::string::npos : wildcardMatch(pat, name);
            }
            blockPrehits[b] = pre;
            done[b] = 1;
        }
    };
    const unsigned want = opt.threads ? opt.threads : std::max(1u, std::thread::hardware_concurrency());
    const unsigned n = static_cast<unsigned>(std::min<size_t>(want, std::max<size_t>(1, span / std::max<size_t>(1, opt.minPerThread))));
    if (n <= 1) {
        worker();
    } else {
        std::vector<std::thread> pool;
        for (unsigned t = 1; t < n; ++t) pool.emplace_back(worker);
        worker();
        for (std::thread& th : pool) th.join();
    }
    res.threadsUsed = std::max(1u, n);
    size_t doneBlocks = 0;
    while (doneBlocks < nblocks && done[doneBlocks]) ++doneBlocks;
    for (size_t b = 0; b < doneBlocks; ++b) res.prehits += blockPrehits[b];
    res.complete = doneBlocks == nblocks;
    res.total = span;
    res.scanned = std::min(span, doneBlocks * kBlock);

    // Phase 2 (sequential): jump from hit to hit in catalog order and apply "include children".
    size_t k = 0;
    uint32_t coveredEnd = 0;  // entries below this were already listed as children of a hit
    while (k < res.scanned) {
        if (opt.maxResults && res.hits.size() >= opt.maxResults) { res.truncated = true; break; }
        const void* next = std::memchr(match.data() + k, 1, res.scanned - k);
        if (!next) break;
        k = static_cast<size_t>(static_cast<const uint8_t*>(next) - match.data());
        const uint32_t i = begin + static_cast<uint32_t>(k++);
        if (i < coveredEnd) continue;
        res.hits.push_back(i);
        const Node& nd = nodes_[i];
        if (opt.includeChildren && nd.childCount > 0) {
            for (uint32_t c = i + 1; c < nd.subtreeEnd; ++c)
                if (!nodes_[c].deleted) res.hits.push_back(c);
            coveredEnd = nd.subtreeEnd;
        }
    }
    if (opt.maxResults && res.hits.size() > opt.maxResults) { res.hits.resize(opt.maxResults); res.truncated = true; }
    res.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

}  // namespace fpm
