// @file_purpose Implements the recursive directory scan on top of std::filesystem.
#include "scan.h"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace fpm {

namespace fs = std::filesystem;

namespace {

std::string utf8(const fs::path& p) {
    auto u = p.u8string();  // std::string in C++17, std::u8string in C++20
    return std::string(u.begin(), u.end());
}

struct Scanner {
    Database& db;
    const ScanOptions& opt;
    ScanResult res;

    size_t visited = 0;

    // Reports progress for the first entry and then every 256th; lets the caller abort.
    bool tick(const fs::path& dir) {
        if (opt.progress && visited++ % 256 == 0 && !opt.progress(res.added, utf8(dir))) res.aborted = true;
        return !res.aborted;
    }

    uint32_t add(const std::string& name, uint32_t size, uint32_t parent) {
        ++res.added;
        return db.addEntry(name, size, parent, &res.lossy);
    }

    void walk(const fs::path& dir, uint32_t parent) {
        std::error_code ec;
        std::vector<fs::directory_entry> entries;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
            entries.push_back(*it);
        if (ec) ++res.unreadable;
        std::sort(entries.begin(), entries.end(),
                  [](const fs::directory_entry& a, const fs::directory_entry& b) { return a.path() < b.path(); });
        for (const auto& e : entries) {
            if (!tick(dir)) return;
            std::string name = utf8(e.path().filename());
            if (opt.skipHidden && !name.empty() && name[0] == '.') continue;
            std::error_code se;
            // Symlinks are recorded as plain files: following them could loop forever.
            bool isDir = e.is_directory(se) && !e.is_symlink(se);
            if (isDir) {
                uint32_t id = add(name, 0, parent);
                walk(e.path(), id);
            } else {
                uintmax_t sz = e.is_regular_file(se) ? e.file_size(se) : 0;
                if (se) sz = 0;
                // The format stores 32-bit sizes (like the original program).
                add(name, static_cast<uint32_t>(std::min<uintmax_t>(sz, 0xFFFFFFFFu)), parent);
            }
        }
    }
};

}  // namespace

ScanResult scanDirectory(Database& db, const std::string& dir, const ScanOptions& opt) {
    std::error_code ec;
    fs::path root = fs::absolute(fs::u8path(dir), ec);
    if (ec || !fs::is_directory(root, ec)) throw std::runtime_error("Not a directory: " + dir);
    std::string label = opt.label;
    if (label.empty()) {
        fs::path leaf = root.lexically_normal();
        if (leaf.filename().empty()) leaf = leaf.parent_path();
        label = utf8(leaf.filename());
        if (label.empty()) label = utf8(root.root_name()) + "/";
    }

    const uint32_t first = static_cast<uint32_t>(db.size());
    auto run = [&](Charset cs) {
        db.setWriteCharset(cs);
        Scanner sc{db, opt, {}};
        uint32_t medium = sc.add(label, 0, kNoEntry);
        sc.walk(root, medium);
        sc.res.storedAs = cs;
        return sc.res;
    };

    Charset want = opt.charset && *opt.charset != Charset::Auto ? *opt.charset : db.preferredWriteCharset();
    ScanResult res = run(want);
    // Not asked for a specific code page: never silently lose characters. Redo the medium
    // as UTF-8 (the scan is cheap compared to losing the names).
    bool explicitCs = opt.charset && *opt.charset != Charset::Auto;
    if (!explicitCs && res.lossy > 0 && want != Charset::Utf8 && !res.aborted) {
        db.removeFrom(first);
        res = run(Charset::Utf8);
        res.fellBackToUtf8 = true;
        res.lossy = 0;
    }
    return res;
}

}  // namespace fpm
