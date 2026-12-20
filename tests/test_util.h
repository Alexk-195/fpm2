// @file_purpose Provides helpers for tests: temp paths and a builder for byte-exact FPM database files.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace testutil {

struct Rec { std::string name; uint32_t size; int parent; bool deleted; uint32_t sizeHigh = 0; };  // parent = index or -1

inline std::string tempDir() {
    const char* t = std::getenv("TMPDIR");
    std::filesystem::path d = std::filesystem::path(t ? t : "/tmp") / "fpm2_tests";
    std::filesystem::create_directories(d);
    return d.string();
}

inline std::string tempPath(const std::string& leaf) { return tempDir() + "/" + leaf; }

inline void put32(std::string& o, uint32_t v) { o.append(reinterpret_cast<const char*>(&v), 4); }

// Writes a database byte-for-byte like the original program lays it out (v3 = plain bits,
// v4 = complemented bits).
inline std::string buildDb(const std::vector<Rec>& recs, uint8_t version = 4) {
    std::string out;
    put32(out, 0);  // patched below
    std::vector<uint32_t> ids;
    for (const Rec& r : recs) {
        ids.push_back(static_cast<uint32_t>(out.size()));
        std::string up = r.name;
        for (char& c : up) if (c >= 'a' && c <= 'z') c -= 32;
        put32(out, r.size);
        put32(out, static_cast<uint32_t>(r.name.size()));
        out += up; out.push_back(0);
        out += r.name; out.push_back(0);
        if (r.sizeHigh) put32(out, r.sizeHigh);  // 64-bit size trailer (version 5)
    }
    uint32_t hdr = static_cast<uint32_t>(out.size());
    std::memcpy(&out[0], &hdr, 4);
    std::string h("FPM-DB", 6); h.push_back(0);
    h.push_back(static_cast<char>(version));
    put32(h, 0); put32(h, 0); put32(h, 0); h.push_back(1); h.push_back(1);
    for (int i = 0; i < 64; ++i) { h += "*"; h.push_back(0); }
    put32(out, 4 + static_cast<uint32_t>(h.size()));  // offsetToIndex counts from hdr
    out += h;
    uint32_t n = static_cast<uint32_t>(recs.size());
    put32(out, 20); put32(out, 5); put32(out, 20 + n * 20); put32(out, 20 + (n + 1) * 20); put32(out, 20 + n * 20);
    for (size_t i = 0; i < recs.size(); ++i) {
        // All 64 header patterns are "*", so every live record matches all of them.
        uint32_t p1 = recs[i].deleted ? 0 : 0xFFFFFFFFu, p2 = recs[i].deleted ? 0 : 0xFFFFFFFFu;
        if (version >= 4) { p1 = ~p1; p2 = ~p2; }
        put32(out, ids[i]);
        put32(out, recs[i].parent < 0 ? 0 : ids[recs[i].parent]);
        put32(out, p1); put32(out, p2); put32(out, 0);
    }
    out.append(20, '\0');  // sentinel record
    return out;
}

inline std::string writeFile(const std::string& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return path;
}

inline std::string writeTemp(const std::string& bytes) { return writeFile(tempPath("t.fpm"), bytes); }

inline std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// Fresh empty directory below the temp dir.
inline std::string freshDir(const std::string& leaf) {
    std::filesystem::path d = std::filesystem::path(tempDir()) / leaf;
    std::filesystem::remove_all(d);
    std::filesystem::create_directories(d);
    return d.string();
}

}  // namespace testutil
