// @file_purpose Parses command-line arguments and dispatches to the text UI or the info/ls/find/dump/add commands.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "fpm_db.h"
#include "scan.h"
#include "tui.h"

#ifdef _WIN32
#include <io.h>
#define isatty _isatty
#else
#include <unistd.h>
#endif

#ifndef FPM2_REV
#define FPM2_REV "unknown"
#endif

namespace {

void usage() {
    std::puts(
        "fpm2 - browse, search and extend FPM catalog databases\n"
        "\n"
        "usage: fpm2 [options] DATABASE [command]\n"
        "\n"
        "commands:\n"
        "  tui                    interactive text UI (default when run in a terminal)\n"
        "  info                   database summary and media list (default otherwise)\n"
        "  ls [N]                 list children of record N (default: top-level media)\n"
        "  find PATTERN           search the whole name: * = any run, ? = one char (use *text* for\n"
        "                         names containing text, as in the original program)\n"
        "  dump                   print every record with its full path\n"
        "  add DIR [--label L]    scan DIR into the database (created if missing) and save\n"
        "  patterns               list the 64 index patterns and how many records match each\n"
        "  pattern N TEXT         change pattern N (0-62), rebuild the index and save\n"
        "  reindex                recompute all index bits from the patterns and save\n"
        "\n"
        "find options:  --in N (only below record N)  --contains (add * at the front and back\n"
        "               where missing)  --case (case-sensitive)  --names (print names without the path)  --children (list contents of matching\n"
        "               folders)  --count (print only the number of hits)  --threads T\n"
        "add options:   --label L (medium name, default: folder name)  --skip-hidden\n"
        "global:        --charset auto|1251|1252|latin1|utf8   code page of stored names.\n"
        "               Reading: auto detects it per medium. 'add': default is UTF-8 for new\n"
        "               databases and the database's own code page for existing ones (UTF-8 if\n"
        "               names do not fit); give 1251/1252 explicitly to force it (misfits become ?)\n"
        "               --version  --help");
}

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "fpm2: %s\n", msg.c_str());
    std::exit(1);
}

fpm::Charset parseCharset(const std::string& s) {
    if (s == "auto") return fpm::Charset::Auto;
    if (s == "1251") return fpm::Charset::Cp1251;
    if (s == "1252") return fpm::Charset::Cp1252;
    if (s == "latin1") return fpm::Charset::Latin1;
    if (s == "utf8") return fpm::Charset::Utf8;
    die("unknown charset '" + s + "'");
}

uint32_t parseRecord(const std::string& s, const fpm::Database& db) {
    char* end = nullptr;
    unsigned long n = std::strtoul(s.c_str(), &end, 10);
    if (*end || n < 1 || n > db.size()) die("no such record: " + s);
    return static_cast<uint32_t>(n - 1);
}

void printEntry(const fpm::Database& db, uint32_t i, bool fullPath = true) {
    std::printf("[%u] %s", db.number(i), fullPath ? db.fullPath(i).c_str() : db.name(i).c_str());
    if (db.isDir(i)) std::printf("/  (%u items)\n", db.childCount(i));
    else std::printf("  (%llu bytes)\n", static_cast<unsigned long long>(db.fileSize(i)));
}

struct Args {
    std::vector<std::string> pos;
    fpm::Charset charset = fpm::Charset::Auto;
    bool charsetGiven = false;
    std::string label, in;
    bool children = false, count = false, skipHidden = false, contains = false, names = false, caseSensitive = false;
    unsigned threads = 0;
};

Args parseArgs(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) die("option " + s + " needs a value");
            return argv[++i];
        };
        if (s == "--help" || s == "-h") { usage(); std::exit(0); }
        else if (s == "--version") { std::printf("fpm2 engine version %u, build %s\n", fpm::Database::kEngineVersion, FPM2_REV); std::exit(0); }
        else if (s == "--charset") { a.charset = parseCharset(value()); a.charsetGiven = true; }
        else if (s == "--label") a.label = value();
        else if (s == "--in") a.in = value();
        else if (s == "--threads") a.threads = static_cast<unsigned>(std::atoi(value().c_str()));
        else if (s == "--children") a.children = true;
        else if (s == "--contains") a.contains = true;
        else if (s == "--names") a.names = true;
        else if (s == "--case") a.caseSensitive = true;
        else if (s == "--count") a.count = true;
        else if (s == "--skip-hidden") a.skipHidden = true;
        else if (s.size() > 1 && s[0] == '-' && s != "-") die("unknown option " + s);
        else a.pos.push_back(s);
    }
    return a;
}

// Offers to create a missing database. Only asks when a person can answer.
bool confirmCreate(const std::string& path) {
    if (!isatty(0) || !isatty(2)) die("database not found: " + path + " (use 'add' to create one)");
    std::fprintf(stderr, "Database '%s' not found. Create a new one? [y/N] ", path.c_str());
    std::string line;
    if (!std::getline(std::cin, line)) return false;
    return !line.empty() && (line[0] == 'y' || line[0] == 'Y');
}

int cmdAdd(fpm::Database& db, const std::string& dbPath, const Args& a) {
    if (a.pos.size() < 3) die("add needs a directory");
    fpm::ScanOptions so;
    so.label = a.label;
    so.skipHidden = a.skipHidden;
    if (a.charsetGiven && a.charset != fpm::Charset::Auto) so.charset = a.charset;
    bool tty = fpm::Terminal::isInteractive();
    so.progress = [&](size_t n, const std::string& dir) {
        if (tty) std::fprintf(stderr, "\r\x1b[Kscanning: %zu records  %.60s", n, dir.c_str());
        return true;
    };
    size_t before = db.size();
    fpm::ScanResult r = fpm::scanDirectory(db, a.pos[2], so);
    if (tty) std::fprintf(stderr, "\r\x1b[K");
    db.save(dbPath);
    std::printf("added %zu records as medium [%zu] \"%s\" -> %s\n", r.added, before + 1,
                db.name(static_cast<uint32_t>(before)).c_str(), dbPath.c_str());
    if (r.unreadable) std::fprintf(stderr, "warning: %zu directories could not be read\n", r.unreadable);
    if (r.fellBackToUtf8) std::fprintf(stderr, "note: names did not fit the database's code page, medium stored as UTF-8\n");
    if (r.lossy) std::fprintf(stderr, "warning: %zu characters did not fit the requested code page and became '?'\n", r.lossy);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Args a = parseArgs(argc, argv);
    if (a.pos.empty()) { usage(); return 2; }
    const std::string dbPath = a.pos[0];
    std::string cmd = a.pos.size() > 1 ? a.pos[1] : (fpm::Terminal::isInteractive() ? "tui" : "info");
    try {
        fpm::Database db;
        if (!std::filesystem::exists(dbPath)) {
            if (cmd != "add" && !confirmCreate(dbPath)) return 1;
            db.create(dbPath, a.charsetGiven ? a.charset : fpm::Charset::Utf8);
            if (cmd != "add") db.save(dbPath);  // so the new, empty file exists right away
        } else {
            db.load(dbPath, a.charset);
        }

        if (cmd == "tui") {
            if (!fpm::Terminal::isInteractive()) die("the text UI needs an interactive terminal");
            fpm::runTui(db, dbPath);
        } else if (cmd == "info") {
            std::printf("file:     %s\nversion:  %u (engine %u)\ncharset:  %s\nrecords:  %zu (%zu deleted)\n", dbPath.c_str(),
                        db.formatVersion(), fpm::Database::kEngineVersion, db.charsetSummary().c_str(), db.liveCount(), db.size() - db.liveCount());
            if (db.formatVersion() < fpm::Database::kEngineVersion)
                std::printf("note:     older file format; saving upgrades it to version %u\n", fpm::Database::kEngineVersion);
            for (uint32_t m : db.children(fpm::kNoEntry)) {
                printEntry(db, m);
                if (db.requestedCharset() == fpm::Charset::Auto) std::printf("      names: %s\n", fpm::charsetName(db.charsetOfMedium(m)));
            }
        } else if (cmd == "ls") {
            uint32_t parent = a.pos.size() > 2 ? parseRecord(a.pos[2], db) : fpm::kNoEntry;
            for (uint32_t c : db.children(parent)) printEntry(db, c);
        } else if (cmd == "find") {
            if (a.pos.size() < 3) die("find needs a pattern");
            fpm::SearchOptions o;
            o.pattern = a.pos[2];
            o.includeChildren = a.children;
            o.contains = a.contains;
            o.caseSensitive = a.caseSensitive;
            o.threads = a.threads;
            if (!a.in.empty()) o.scope = parseRecord(a.in, db);
            fpm::SearchResult r = db.search(o);
            if (a.count) std::printf("%zu\n", r.hits.size());
            else for (uint32_t h : r.hits) printEntry(db, h, !a.names);
            std::fprintf(stderr, "%zu hits in %.1f ms (%u threads, %zu prehits of %zu records)\n", r.hits.size(), r.millis, r.threadsUsed, r.prehits, db.size());
        } else if (cmd == "dump") {
            for (uint32_t i = 0; i < db.size(); ++i) if (!db.deleted(i)) printEntry(db, i);
        } else if (cmd == "patterns") {
            for (size_t i = 0; i < fpm::Database::kPatternCount; ++i)
                std::printf("[%2zu] %-28s %zu records\n", i, db.pattern(i).c_str(), db.patternHits(i));
        } else if (cmd == "pattern") {
            if (a.pos.size() < 4) die("pattern needs a number and a pattern");
            char* end = nullptr;
            unsigned long nr = std::strtoul(a.pos[2].c_str(), &end, 10);
            if (*end) die("bad pattern number: " + a.pos[2]);
            db.setPattern(nr, a.pos[3]);
            db.save(dbPath);
            std::printf("pattern %lu = %s (%zu records match), index rebuilt, saved\n", nr, db.pattern(nr).c_str(), db.patternHits(nr));
        } else if (cmd == "reindex") {
            db.reindex();
            db.save(dbPath);
            std::printf("index rebuilt for %zu records, saved\n", db.liveCount());
        } else if (cmd == "add") {
            return cmdAdd(db, dbPath, a);
        } else {
            usage();
            return 2;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fpm2: %s\n", e.what());
        return 1;
    }
    return 0;
}
