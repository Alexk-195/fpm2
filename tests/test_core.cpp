// @file_purpose Unit tests for the core library: code pages, file reading/writing, search, scanning and corrupt input.
#include <algorithm>
#include <stdexcept>

#include "charset.h"
#include "check.h"
#include "fpm_db.h"
#include "scan.h"
#include "test_util.h"

using namespace testutil;

namespace {

const std::vector<Rec> kSample = {
    // 0 CD1 / 1 Music / 2 Song.MP3 / 3 Old.MP3 (deleted) / 4 readme.txt / 5 CD2 / 6 song2.mp3
    {"CD1", 0, -1, false},   {"Music", 0, 0, false},     {"Song.MP3", 100, 1, false}, {"Old.MP3", 5, 1, true},
    {"readme.txt", 7, 0, false}, {"CD2", 0, -1, false}, {"song2.mp3", 200, 5, false}};

}  // namespace

TEST(wildcard) {
    using fpm::wildcardMatch;
    CHECK(wildcardMatch("*", ""));
    CHECK(wildcardMatch("a*b", "axyzb"));
    CHECK(!wildcardMatch("a*b", "axyzbc"));
    CHECK(wildcardMatch("a?c", "abc"));
    CHECK(!wildcardMatch("a?c", "ac"));  // '?' is exactly one character
    CHECK(wildcardMatch("?", "\xD1\x8F"));  // ... also for multibyte UTF-8
    CHECK(wildcardMatch("*.m*3", "x.mp3"));
    CHECK(wildcardMatch("**a**", "bab"));
    CHECK(!wildcardMatch("abc", "ab"));
    CHECK(!wildcardMatch("", "x"));
    CHECK(wildcardMatch("*a*a*a", "aaa"));
    CHECK(!wildcardMatch("*a*a*a", "aa"));
}

TEST(charset_decode_encode) {
    using namespace fpm;
    CHECK(toUtf8("\xFF", Charset::Cp1251) == "\xD1\x8F");  // cp1251 0xFF = small ya
    CHECK(toUtf8("\xFC", Charset::Cp1252) == "\xC3\xBC");  // u-umlaut
    CHECK(toUtf8("\x80", Charset::Cp1252) == "\xE2\x82\xAC");  // euro sign
    CHECK(toUtf8("\xC3\xBC", Charset::Utf8) == "\xC3\xBC");
    CHECK(toUtf8("\xFC", Charset::Utf8) == "\xC3\xBC");  // invalid UTF-8 falls back to cp1252
    CHECK(foldCase("\xD0\xAF") == "\xD1\x8F");           // Cyrillic Ya -> ya
    CHECK(foldCase("\xC3\x9C") == "\xC3\xBC");           // U-umlaut -> u-umlaut
    CHECK(foldCase("MiXeD") == "mixed");

    // Every decodable byte round-trips through UTF-8 and back for each single-byte code page.
    for (Charset cs : {Charset::Cp1251, Charset::Cp1252, Charset::Latin1}) {
        for (int b = 0x20; b < 256; ++b) {
            std::string raw(1, static_cast<char>(b));
            size_t lossy = 0;
            std::string back = fromUtf8(toUtf8(raw, cs), cs, &lossy);
            CHECK(back == raw && lossy == 0);
        }
    }
    size_t lossy = 0;
    CHECK(fromUtf8("a\xD1\x8F", Charset::Cp1252, &lossy) == "a?");  // Cyrillic does not fit cp1252
    CHECK(lossy == 1);
    CHECK(fromUtf8("\xD1\x8F", Charset::Utf8) == "\xD1\x8F");
    CHECK(upperRaw("abc\xE4", Charset::Cp1252) == "ABC\xC4");
    CHECK(upperRaw("\xFC", Charset::Cp1251) == "\xDC");
}

TEST(charset_detection) {
    using namespace fpm;
    std::string cyr[] = {"\xCF\xF0\xE8\xE2\xE5\xF2", "\xEC\xE8\xF0"};
    CHECK(detectCharset(cyr, 2) == Charset::Cp1251);
    std::string ger[] = {"M\xFCller", "K\xE4se", "Gr\xFC\xDF" "e"};
    CHECK(detectCharset(ger, 3) == Charset::Cp1252);
    std::string utf[] = {"M\xC3\xBCller", "\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB"};
    CHECK(detectCharset(utf, 2) == Charset::Utf8);
    std::string ascii[] = {"plain", "ascii"};
    CHECK(detectCharset(ascii, 2) == Charset::Cp1252);
}

TEST(read_v3_and_v4) {
    for (uint8_t v : {uint8_t(3), uint8_t(4)}) {
        fpm::Database db;
        db.load(writeTemp(buildDb(kSample, v)), fpm::Charset::Cp1252);
        CHECK(db.formatVersion() == v);
        CHECK(db.size() == 7);
        CHECK(db.liveCount() == 6);
        CHECK(db.deleted(3));
        CHECK(db.parent(2) == 1 && db.parent(0) == fpm::kNoEntry);
        CHECK(db.fullPath(2) == "CD1/Music/Song.MP3");
        CHECK(db.isDir(1) && !db.isDir(2) && db.isDir(0));
        CHECK(db.subtreeEnd(0) == 5 && db.subtreeEnd(5) == 7);
        CHECK(db.children(fpm::kNoEntry) == (std::vector<uint32_t>{0, 5}));
        CHECK(db.children(0) == (std::vector<uint32_t>{1, 4}));
        CHECK(db.subtreeBytes(0) == 107);  // deleted file is not counted
    }
}

TEST(search_semantics) {
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    fpm::SearchOptions o;
    o.pattern = "MP3";  // case-insensitive substring; deleted Old.MP3 is skipped
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2, 6}));
    o.scope = 0;
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2}));
    o = {};
    o.pattern = "cd?";
    o.includeChildren = true;
    CHECK(db.search(o).hits == (std::vector<uint32_t>{0, 1, 2, 4, 5, 6}));
    o = {};
    o.pattern = "*.txt";
    CHECK(db.search(o).hits == (std::vector<uint32_t>{4}));
    o = {};
    o.pattern = "mp3";
    o.maxResults = 1;
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2}));
    o = {};
    o.pattern = "nothing";
    CHECK(db.search(o).hits.empty());
}

TEST(parallel_search_equals_single_thread) {
    // Big enough that the parallel path actually splits the range.
    fpm::Database db;
    db.create(tempPath("big.fpm"), fpm::Charset::Cp1252);
    uint32_t medium = db.addEntry("Medium", 0, fpm::kNoEntry);
    for (int d = 0; d < 300; ++d) {
        uint32_t dir = db.addEntry("dir" + std::to_string(d), 0, medium);
        for (int f = 0; f < 300; ++f)
            db.addEntry((f % 7 == 0 ? "Track" : "file") + std::to_string(f) + (f % 3 ? ".mp3" : ".ogg"), f, dir);
    }
    for (const char* pat : {"track", "*.OGG", "dir1?", "file12?.mp3", "zzz"}) {
        for (bool kids : {false, true}) {
            fpm::SearchOptions o;
            o.pattern = pat;
            o.includeChildren = kids;
            o.threads = 1;
            fpm::SearchResult one = db.search(o);
            o.threads = 4;
            fpm::SearchResult four = db.search(o);
            CHECK(four.threadsUsed > 1);
            CHECK(one.hits == four.hits);
            CHECK(std::is_sorted(four.hits.begin(), four.hits.end()));
        }
    }
    fpm::SearchOptions o;
    o.pattern = "track";
    o.threads = 3;
    CHECK(db.search(o).hits.size() == 300 * 43);  // f = 0,7,...,294 -> 43 per dir
}

TEST(write_read_round_trip) {
    fpm::Database db;
    db.create(tempPath("rt.fpm"), fpm::Charset::Utf8);
    uint32_t cd = db.addEntry("Disk", 0, fpm::kNoEntry);
    uint32_t sub = db.addEntry("\xD0\xBC\xD1\x83\xD0\xB7\xD1\x8B\xD0\xBA\xD0\xB0", 0, cd);  // Cyrillic folder
    db.addEntry("t\xC3\xBCne.mp3", 4242, sub);
    db.addEntry("b.txt", 1, cd);
    uint32_t cd2 = db.addEntry("Disk2", 0, fpm::kNoEntry);
    db.addEntry("c.txt", 9, cd2);
    db.save(tempPath("rt.fpm"));

    fpm::Database back;
    back.load(tempPath("rt.fpm"));
    CHECK(back.formatVersion() == 4);
    CHECK(back.charset() == fpm::Charset::Utf8);
    CHECK(back.size() == db.size());
    for (uint32_t i = 0; i < db.size(); ++i) {
        CHECK(back.name(i) == db.name(i));
        CHECK(back.parent(i) == db.parent(i));
        CHECK(back.fileSize(i) == db.fileSize(i));
        CHECK(back.subtreeEnd(i) == db.subtreeEnd(i));
        CHECK(back.pattern1(i) == db.pattern1(i) && back.pattern2(i) == db.pattern2(i));
    }
    CHECK(back.fullPath(2) == "Disk/\xD0\xBC\xD1\x83\xD0\xB7\xD1\x8B\xD0\xBA\xD0\xB0/t\xC3\xBCne.mp3");
    fpm::SearchOptions o;
    o.pattern = "T\xC3\x9CNE";  // case-insensitive across non-ASCII
    CHECK(back.search(o).hits == (std::vector<uint32_t>{2}));
    CHECK(!std::filesystem::exists(tempPath("rt.fpm.tmp")));  // temp file was renamed away
}

TEST(save_keeps_original_format_layout) {
    // Written files must satisfy the invariants the original program relies on.
    fpm::Database db;
    db.create(tempPath("lay.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("M", 0, fpm::kNoEntry);
    db.addEntry("x.exe", 5, m);
    db.save(tempPath("lay.fpm"));
    std::string f = readFile(tempPath("lay.fpm"));
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, f.data() + o, 4); return v; };
    uint32_t hdr = u32(0);
    CHECK(f.compare(hdr + 4, 6, "FPM-DB") == 0 && f[hdr + 10] == 0 && f[hdr + 11] == 4);
    size_t tab = hdr + u32(hdr);
    CHECK(u32(tab) == 20 && u32(tab + 4) == 5);
    uint32_t firstFree = u32(tab + 8), lastFree = u32(tab + 16), mem = u32(tab + 12);
    CHECK(firstFree == 20 + 2 * 20);
    CHECK(lastFree > firstFree);                       // "at least one free record must remain"
    CHECK(tab + mem <= f.size());                      // table memory fits in the file
    CHECK(u32(tab + 20 + 4) == 0);                     // first record has parent 0
    CHECK(u32(tab + 20 + 20 + 4) == u32(tab + 20));    // child's parent = first record id
    CHECK(u32(tab + 20 + 20) > u32(tab + 20));         // parent id < child id
}

TEST(pattern_bits_match_original_program) {
    // tests/data/small_db.fpm was written by the original Borland program. Re-creating the
    // same entries must yield identical index bits, or old searches would miss records.
    fpm::Database orig;
    orig.load("tests/data/small_db.fpm");
    CHECK(orig.size() == 2);
    fpm::Database mine;
    mine.create(tempPath("pb.fpm"), fpm::Charset::Cp1252);
    uint32_t m = mine.addEntry(orig.name(0), orig.fileSize(0), fpm::kNoEntry);
    mine.addEntry(orig.name(1), orig.fileSize(1), m);
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(mine.pattern1(i) == orig.pattern1(i));
        CHECK(mine.pattern2(i) == orig.pattern2(i));
    }
    CHECK(orig.pattern1(1) != 0);
}

TEST(appending_to_existing_database) {
    writeFile(tempPath("app.fpm"), buildDb(kSample, 3));  // old v3 file
    fpm::Database db;
    db.load(tempPath("app.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("CD3", 0, fpm::kNoEntry);
    db.addEntry("new.mp3", 11, m);
    bool threw = false;
    try { db.addEntry("bad", 1, 0); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // CD1's subtree is closed; only the last subtree can grow
    db.save(tempPath("app.fpm"));

    fpm::Database back;
    back.load(tempPath("app.fpm"), fpm::Charset::Cp1252);
    CHECK(back.formatVersion() == 4);  // upgraded on save
    CHECK(back.size() == 9);
    CHECK(back.deleted(3) && back.liveCount() == 8);  // deleted record survives the upgrade
    CHECK(back.fullPath(8) == "CD3/new.mp3");
    CHECK(back.fullPath(2) == "CD1/Music/Song.MP3");
    CHECK(back.fileSize(2) == 100);
}

TEST(scan_directory) {
    std::string root = freshDir("scan");
    namespace fs = std::filesystem;
    fs::create_directories(fs::path(root) / "b_dir" / "deep");
    fs::create_directories(fs::path(root) / ".hidden");
    writeFile(root + "/a.txt", "12345");
    writeFile(root + "/b_dir/deep/z.bin", std::string(10, 'x'));
    writeFile(root + "/.hidden/secret", "s");
    writeFile(root + "/.dotfile", "d");

    fpm::Database db;
    db.create(tempPath("scan.fpm"), fpm::Charset::Utf8);
    fpm::ScanOptions so;
    so.label = "Disc";
    size_t ticks = 0;
    so.progress = [&](size_t, const std::string&) { ++ticks; return true; };
    fpm::ScanResult r = fpm::scanDirectory(db, root, so);
    CHECK(r.added == 8 && db.size() == 8);  // medium + 7 entries
    CHECK(ticks > 0);
    CHECK(db.name(0) == "Disc" && db.parent(0) == fpm::kNoEntry);
    std::vector<std::string> paths;
    for (uint32_t i = 0; i < db.size(); ++i) paths.push_back(db.fullPath(i));
    CHECK(std::find(paths.begin(), paths.end(), "Disc/b_dir/deep/z.bin") != paths.end());
    uint32_t a = 0;
    for (uint32_t i = 0; i < db.size(); ++i) if (db.fullPath(i) == "Disc/a.txt") a = i;
    CHECK(db.fileSize(a) == 5);
    CHECK(db.subtreeEnd(0) == db.size());

    fpm::Database nohid;
    nohid.create(tempPath("scan2.fpm"), fpm::Charset::Utf8);
    so = {};
    so.skipHidden = true;
    fpm::scanDirectory(nohid, root, so);
    CHECK(nohid.size() == 5);                       // medium + a.txt + b_dir + deep + z.bin
    CHECK(nohid.name(0) == "scan");                 // default label = directory name

    fpm::ScanOptions abort;
    abort.progress = [](size_t, const std::string&) { return false; };
    fpm::Database cut;
    cut.create(tempPath("scan3.fpm"), fpm::Charset::Utf8);
    CHECK(fpm::scanDirectory(cut, root, abort).aborted);

    bool threw = false;
    try { fpm::scanDirectory(cut, root + "/a.txt", {}); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
}

TEST(scan_into_legacy_codepage_reports_lossy_names) {
    std::string root = freshDir("lossy");
    writeFile(root + "/\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB.txt", "x");  // Cyrillic name
    fpm::Database db;
    db.create(tempPath("lossy.fpm"), fpm::Charset::Cp1252);
    fpm::ScanResult r = fpm::scanDirectory(db, root, {});
    CHECK(r.lossy == 4);
    fpm::Database ru;
    ru.create(tempPath("lossy2.fpm"), fpm::Charset::Cp1251);
    CHECK(fpm::scanDirectory(ru, root, {}).lossy == 0);
    ru.save(tempPath("lossy2.fpm"));
    fpm::Database back;
    back.load(tempPath("lossy2.fpm"), fpm::Charset::Cp1251);
    CHECK(back.name(1) == "\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB.txt");
}

TEST(malformed_files_are_rejected) {
    fpm::Database db;
    bool threw = false;
    try { db.load("/nonexistent/x.fpm"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { db.load(writeTemp(std::string(200, 'x'))); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    std::string good = buildDb({{"A", 0, -1, false}});
    threw = false;
    try { db.load(writeTemp(good.substr(0, good.size() - 60))); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { db.load(writeTemp(buildDb({{"A", 0, -1, false}}, 2))); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // unsupported version
    // every truncation of a valid file must fail cleanly, never crash
    for (size_t cut = 0; cut < good.size(); cut += 7) {
        try { db.load(writeTemp(good.substr(0, cut))); } catch (const std::runtime_error&) {}
    }
}
