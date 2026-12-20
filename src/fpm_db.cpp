// @file_purpose Implements parsing and writing of the FPM file format, tree queries, appending records and parallel wildcard search.
#include "fpm_db.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <thread>

namespace fpm {

namespace {

constexpr size_t kIndexRecordBytes = 20;  // id, parent id, ~pattern1, ~pattern2, marker
constexpr size_t kIndexHeaderBytes = 20;
constexpr size_t kNumPatterns = 64;

uint32_t rd32(const std::vector<char>& d, size_t off) {
    uint32_t v;
    std::memcpy(&v, d.data() + off, 4);  // file format is little-endian x86
    return v;
}

const char* const kDefaultPatterns[kNumPatterns] = {
    "*A*", "*B*", "*C*", "*D*", "*E*", "*F*", "*G*", "*H*", "*I*", "*J*", "*K*", "*L*", "*M*",
    "*N*", "*O*", "*P*", "*Q*", "*R*", "*S*", "*T*", "*U*", "*V*", "*W*", "*X*", "*Y*", "*Z*",
    "*\xC4*", "*\xD6*", "*\xDC*", "*1*", "*2*", "*3*", "*4*", "*5*", "*6*", "*7*", "*8*", "*9*",
    "*0*", "*.*", "*.JP*G", "*.BMP", "*.TXT", "*.EXE", "*SE*", "*RU*", "*MIX*", "*HIT*", "*BEST*",
    "*.ZIP", "*.RAR", "*", "*", "*", "*MP3*", "*WAV*", "*<*>*", "*OU*", "*EA*", "*SH*", "*", "*",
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

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error(msg); }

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
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) fail("Cannot open " + path);
    std::streamsize n = in.tellg();
    if (n < 64) fail("File is too small to be an FPM database");
    std::vector<char> data(static_cast<size_t>(n));
    in.seekg(0);
    if (!in.read(data.data(), n)) fail("Read error on " + path);

    // Layout: [u32 dataEnd][string records ...] @dataEnd: [u32 offsetToIndex]
    //         "FPM-DB\0" u8 version, header fields, 64 pattern strings, ... @+offsetToIndex: index table.
    size_t hdr = rd32(data, 0);
    if (hdr < 4 || hdr + 4 + 7 + 1 > data.size()) fail("Not an FPM database (bad header offset)");
    if (std::memcmp(data.data() + hdr + 4, "FPM-DB", 7) != 0) fail("Not an FPM database (missing FPM-DB signature)");
    uint8_t version = static_cast<uint8_t>(data[hdr + 11]);
    if (version < 3 || version > 4)
        fail("Unsupported FPM database version " + std::to_string(version) + " (supported: 3, 4)");
    size_t tab = hdr + rd32(data, hdr);
    if (tab + kIndexHeaderBytes > data.size()) fail("Corrupt database: index table lies outside the file");

    std::array<std::string, kNumPatterns> patterns;
    size_t pp = hdr + 4 + 7 + 1 + 12 + 2;  // after signature, version, 3 u32 fields, 2 bools
    for (std::string& pat : patterns) {
        const char* end = static_cast<const char*>(std::memchr(data.data() + pp, 0, tab > pp ? tab - pp : 0));
        if (!end) fail("Corrupt database: truncated pattern list");
        pat.assign(static_cast<const char*>(data.data() + pp), end);
        pp = static_cast<size_t>(end - data.data()) + 1;
    }

    size_t firstRec = rd32(data, tab);
    size_t firstFree = rd32(data, tab + 8);
    if (firstFree < firstRec || tab + firstFree > data.size() || firstRec != kIndexHeaderBytes)
        fail("Corrupt database: bad index table header");
    size_t count = (firstFree - firstRec) / kIndexRecordBytes;

    std::vector<Node> nodes(count);
    std::vector<uint32_t> ids(count);
    size_t live = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t r = tab + firstRec + i * kIndexRecordBytes;
        uint32_t id = rd32(data, r), pid = rd32(data, r + 4);
        uint32_t p1 = rd32(data, r + 8), p2 = rd32(data, r + 12);
        if (version >= 4) { p1 = ~p1; p2 = ~p2; }  // v4 stores the complement
        ids[i] = id;
        Node& nd = nodes[i];
        nd.pattern1 = p1;
        nd.pattern2 = p2;
        nd.deleted = (p1 == 0 && p2 == 0);  // deleted records have their pattern bits cleared
        if (id < 4 || static_cast<size_t>(id) + 8 > hdr) fail("Corrupt database: record " + std::to_string(i + 1) + " has a bad stream offset");
        uint32_t len = rd32(data, id + 4);
        if (static_cast<size_t>(id) + 8 + 2 * (static_cast<size_t>(len) + 1) > hdr) fail("Corrupt database: record " + std::to_string(i + 1) + " overruns the string stream");
        nd.size = rd32(data, id);
        nd.rawLen = len;
        nd.rawOff = id + 8 + len + 1;  // skip upper-case copy, use the original-case string
        // parent: entries are stored depth-first so the parent id is already known
        if (pid != 0) {
            auto it = std::lower_bound(ids.begin(), ids.begin() + i, pid);
            if (it != ids.begin() + i && *it == pid) nd.parent = static_cast<uint32_t>(it - ids.begin());
        }
        if (!nd.deleted) ++live;
    }
    for (size_t i = 0; i < count; ++i) {
        Node& nd = nodes[i];
        nd.depth = nd.parent == kNoEntry ? 0 : nodes[nd.parent].depth + 1;
        if (!nd.deleted && nd.parent != kNoEntry) ++nodes[nd.parent].childCount;
    }
    // Subtrees are contiguous in depth-first order: they end at the next entry of <= depth.
    std::vector<uint32_t> stack;
    for (uint32_t i = 0; i < count; ++i) {
        while (!stack.empty() && nodes[stack.back()].depth >= nodes[i].depth) {
            nodes[stack.back()].subtreeEnd = i;
            stack.pop_back();
        }
        stack.push_back(i);
    }
    for (uint32_t s : stack) nodes[s].subtreeEnd = static_cast<uint32_t>(count);

    path_ = path;
    stream_.assign(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(hdr));
    patterns_ = std::move(patterns);
    nodes_ = std::move(nodes);
    version_ = version;
    live_ = live;
    requested_ = cs;
    decodeNames();
}

void Database::create(const std::string& path, Charset cs) {
    path_ = path;
    stream_.assign(4, 0);
    for (size_t i = 0; i < kNumPatterns; ++i) patterns_[i] = kDefaultPatterns[i];
    nodes_.clear();
    version_ = 4;
    live_ = 0;
    requested_ = cs;
    effective_ = cs == Charset::Auto ? Charset::Cp1252 : cs;
}

void Database::generatePatterns(std::string_view upperRawName, uint32_t& p1, uint32_t& p2) const {
    p1 = p2 = 0;
    std::string z(upperRawName);
    for (size_t i = 0; i < kNumPatterns; ++i) {
        if (!matchBytes(patterns_[i].c_str(), z.c_str())) continue;
        if (i < 32) p1 |= 1u << i;
        else p2 |= 1u << (i - 32);
    }
}

uint32_t Database::addEntry(std::string_view utf8Name, uint32_t size, uint32_t parent, size_t* lossy) {
    if (parent != kNoEntry && (parent >= nodes_.size() || nodes_[parent].subtreeEnd != nodes_.size()))
        fail("addEntry: parent must belong to the most recently added subtree");
    std::string raw = fromUtf8(utf8Name, effective_, lossy);
    std::string up = upperRaw(raw, effective_);
    Node nd;
    nd.size = size;
    nd.rawLen = static_cast<uint32_t>(raw.size());
    uint32_t id = static_cast<uint32_t>(stream_.size());
    {
        std::string rec;
        put32(rec, size);
        put32(rec, nd.rawLen);
        rec += up; rec.push_back('\0');
        rec += raw; rec.push_back('\0');
        stream_.insert(stream_.end(), rec.begin(), rec.end());
    }
    nd.rawOff = id + 8 + nd.rawLen + 1;
    generatePatterns(up, nd.pattern1, nd.pattern2);
    nd.name = std::string(utf8Name);
    nd.folded = foldCase(nd.name);
    nd.parent = parent;
    uint32_t idx = static_cast<uint32_t>(nodes_.size());
    nd.subtreeEnd = idx + 1;
    nd.depth = parent == kNoEntry ? 0 : nodes_[parent].depth + 1;
    nodes_.push_back(std::move(nd));
    for (uint32_t a = parent; a != kNoEntry; a = nodes_[a].parent) nodes_[a].subtreeEnd = idx + 1;
    if (parent != kNoEntry) ++nodes_[parent].childCount;
    ++live_;
    return idx;
}

void Database::save(const std::string& path) const {
    std::string out(stream_.data(), stream_.size());
    uint32_t hdr = static_cast<uint32_t>(out.size());
    std::memcpy(&out[0], &hdr, 4);

    std::string h("FPM-DB", 6);
    h.push_back('\0');
    h.push_back(4);  // always written as v4
    put32(h, 0); put32(h, 0); put32(h, 0);  // transient search state of the original program
    h.push_back(1); h.push_back(1);
    for (const std::string& pat : patterns_) { h += pat; h.push_back('\0'); }
    put32(out, 4 + static_cast<uint32_t>(h.size()));  // offsetToIndex is relative to hdr
    out += h;

    // One spare record beyond the used ones: the original keeps a sentinel there.
    uint32_t n = static_cast<uint32_t>(nodes_.size());
    put32(out, kIndexHeaderBytes);
    put32(out, 5);
    put32(out, kIndexHeaderBytes + n * kIndexRecordBytes);        // first free record
    put32(out, kIndexHeaderBytes + (n + 2) * kIndexRecordBytes);  // total memory
    put32(out, kIndexHeaderBytes + (n + 1) * kIndexRecordBytes);  // last free record
    std::vector<uint32_t> ids(n);
    for (uint32_t i = 0; i < n; ++i) ids[i] = nodes_[i].rawOff - 8 - nodes_[i].rawLen - 1;
    for (uint32_t i = 0; i < n; ++i) {
        const Node& nd = nodes_[i];
        put32(out, ids[i]);
        put32(out, nd.parent == kNoEntry ? 0 : ids[nd.parent]);
        put32(out, ~nd.pattern1);
        put32(out, ~nd.pattern2);
        put32(out, 0);
    }
    out.append(2 * kIndexRecordBytes, '\0');

    std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(out.data(), static_cast<std::streamsize>(out.size()));
        if (!f) fail("Cannot write " + tmp);
    }
    std::remove(path.c_str());  // rename() does not replace an existing file on Windows
    if (std::rename(tmp.c_str(), path.c_str()) != 0) fail("Cannot replace " + path);
}

void Database::setCharset(Charset cs) {
    requested_ = cs;
    decodeNames();
}

void Database::decodeNames() {
    Charset cs = requested_;
    if (cs == Charset::Auto) {
        std::vector<std::string> sample;
        size_t step = std::max<size_t>(1, nodes_.size() / 20000);
        for (size_t i = 0; i < nodes_.size(); i += step)
            sample.emplace_back(stream_.data() + nodes_[i].rawOff, nodes_[i].rawLen);
        cs = detectCharset(sample.data(), sample.size());
    }
    effective_ = cs;
    for (Node& nd : nodes_) {
        nd.name = toUtf8(std::string_view(stream_.data() + nd.rawOff, nd.rawLen), cs);
        nd.folded = foldCase(nd.name);
    }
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
    auto t0 = std::chrono::steady_clock::now();
    SearchResult res;
    std::string pat = foldCase(opt.pattern);
    if (pat.find_first_of("*?") == std::string::npos) pat = "*" + pat + "*";

    uint32_t begin = 0, end = static_cast<uint32_t>(nodes_.size());
    if (opt.scope != kNoEntry && opt.scope < nodes_.size()) {
        begin = opt.scope + 1;
        end = nodes_[opt.scope].subtreeEnd;
    }

    // Phase 1 (parallel): test every live entry. Entries are independent, so the range is
    // simply cut into contiguous chunks, one per thread.
    const size_t span = end - begin;
    std::vector<uint8_t> match(span, 0);
    auto scan = [&](size_t from, size_t to) {
        for (size_t k = from; k < to; ++k) {
            const Node& nd = nodes_[begin + k];
            match[k] = !nd.deleted && wildcardMatch(pat, nd.folded);
        }
    };
    unsigned want = opt.threads ? opt.threads : std::max(1u, std::thread::hardware_concurrency());
    constexpr size_t kMinPerThread = 16384;  // below this, thread start-up costs more than it saves
    unsigned n = static_cast<unsigned>(std::min<size_t>(want, std::max<size_t>(1, span / kMinPerThread)));
    if (n <= 1) {
        scan(0, span);
    } else {
        std::vector<std::thread> pool;
        size_t chunk = (span + n - 1) / n;
        for (unsigned t = 1; t < n; ++t) {
            size_t from = std::min(span, t * chunk), to = std::min(span, from + chunk);
            pool.emplace_back(scan, from, to);
        }
        scan(0, std::min(span, chunk));
        for (std::thread& th : pool) th.join();
    }
    res.threadsUsed = std::max(1u, n);

    // Phase 2 (sequential, cheap): assemble hits in catalog order, honouring deleted subtrees
    // and "include children".
    uint32_t i = begin;
    while (i < end && (opt.maxResults == 0 || res.hits.size() < opt.maxResults)) {
        const Node& nd = nodes_[i];
        if (nd.deleted) {  // a deleted record takes its whole subtree with it
            i = nd.subtreeEnd;
            continue;
        }
        if (match[i - begin]) {
            res.hits.push_back(i);
            if (opt.includeChildren && nd.childCount > 0) {
                for (uint32_t k = i + 1; k < nd.subtreeEnd; ++k)
                    if (!nodes_[k].deleted) res.hits.push_back(k);
                i = nd.subtreeEnd;
                continue;
            }
        }
        ++i;
    }
    if (opt.maxResults && res.hits.size() > opt.maxResults) res.hits.resize(opt.maxResults);
    res.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

}  // namespace fpm
