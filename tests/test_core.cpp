// @file_purpose Unit tests for the core library: code pages, file reading/writing, search, scanning and corrupt input.
#include <algorithm>
#include <chrono>
#include <thread>
#include <stdexcept>

#include "charset.h"
#include "check.h"
#include "mapped_file.h"
#include "fpm_db.h"
#include "live_search.h"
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

TEST(read_v3_v4_v5) {
    for (uint8_t v : {uint8_t(3), uint8_t(4), uint8_t(5)}) {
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
    o.pattern = "MP3";  // like the original: a word without wildcards must be the whole name
    CHECK(db.search(o).hits.empty());
    o.contains = true;  // ... unless asked to match anywhere; deleted Old.MP3 is skipped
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
    o.contains = true;
    o.maxResults = 1;
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2}));
    o = {};
    o.pattern = "song*";  // a wildcard pattern is anchored: must START with "song" (not wrapped like a substring)
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2, 6}));
    o.pattern = "ong*";
    CHECK(db.search(o).hits.empty());
    o.pattern = "*ong.mp3";  // anchored at the end only
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2}));
    o = {};
    o.pattern = "SONG.mp3";  // exact whole-name match, case-insensitive
    CHECK(db.search(o).hits == (std::vector<uint32_t>{2}));
    o.pattern = "readme.txt";
    CHECK(db.search(o).hits == (std::vector<uint32_t>{4}));
    o.pattern = "readme";
    CHECK(db.search(o).hits.empty());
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
            o.contains = true;
            o.includeChildren = kids;
            o.threads = 1;
            fpm::SearchResult one = db.search(o);
            o.threads = 4;
            o.minPerThread = 1000;  // force the parallel path on this small database
            fpm::SearchResult four = db.search(o);
            CHECK(four.threadsUsed > 1);
            CHECK(one.hits == four.hits);
            CHECK(std::is_sorted(four.hits.begin(), four.hits.end()));
        }
    }
    fpm::SearchOptions o;
    o.pattern = "track";
    o.contains = true;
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
    CHECK(back.formatVersion() == fpm::Database::kEngineVersion);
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
    o.pattern = "T\xC3\x9CNE.MP3";  // case-insensitive across non-ASCII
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
    CHECK(f.compare(hdr + 4, 6, "FPM-DB") == 0 && f[hdr + 10] == 0 && f[hdr + 11] == 5);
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
    for (size_t i = 0; i + 1 < fpm::Database::kPatternCount; ++i) mine.setPattern(i, orig.pattern(i));  // same patterns as the original file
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
    CHECK(back.formatVersion() == 5);  // upgraded on save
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
    fpm::ScanOptions forced;
    forced.charset = fpm::Charset::Cp1252;  // explicit request: no fallback, misfits become '?'
    fpm::ScanResult r = fpm::scanDirectory(db, root, forced);
    CHECK(r.lossy == 4 && !r.fellBackToUtf8 && r.storedAs == fpm::Charset::Cp1252);
    fpm::Database ru;
    ru.create(tempPath("lossy2.fpm"), fpm::Charset::Cp1251);
    forced.charset = fpm::Charset::Cp1251;
    CHECK(fpm::scanDirectory(ru, root, forced).lossy == 0);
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
    CHECK(threw);  // too old
    threw = false;
    try { db.load(writeTemp(buildDb({{"A", 0, -1, false}}, 6))); } catch (const std::runtime_error& e) { threw = std::string(e.what()).find("3-5") != std::string::npos; }
    CHECK(threw);  // newer than this program knows
    // every truncation of a valid file must fail cleanly, never crash
    for (size_t cut = 0; cut < good.size(); cut += 7) {
        try { db.load(writeTemp(good.substr(0, cut))); } catch (const std::runtime_error&) {}
    }
}

TEST(mapped_file) {
    std::string p = writeFile(tempPath("mm.bin"), "hello world");
    fpm::MappedFile f;
    f.open(p);
    CHECK(f.size() == 11 && std::string(f.data(), f.size()) == "hello world");
    CHECK(f.mapped());
    fpm::MappedFile g = std::move(f);  // the view moves, it is not copied
    CHECK(g.size() == 11 && f.size() == 0 && std::string(g.data(), 5) == "hello");
    g.open(writeFile(tempPath("mm_empty.bin"), ""));  // empty files cannot be mapped: fallback
    CHECK(g.size() == 0 && !g.mapped());
    bool threw = false;
    try { g.open("/nonexistent/file"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { g.open(tempDir()); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // a directory is not a file
}

TEST(database_is_memory_mapped_and_survives_file_replacement) {
    std::string p = writeFile(tempPath("mapdb.fpm"), buildDb(kSample));
    fpm::Database db;
    db.load(p, fpm::Charset::Cp1252);
    CHECK(db.memoryMapped());
    // Replace the file on disk while the old one is mapped (what save() does): reads keep working.
    db.addEntry("CD3", 0, fpm::kNoEntry);
    db.save(p);
    fpm::Database re;
    re.load(p, fpm::Charset::Cp1252);
    CHECK(re.size() == 8 && re.fullPath(2) == "CD1/Music/Song.MP3" && re.name(7) == "CD3");
    db.setCharset(fpm::Charset::Cp1252);  // re-decoding reads the (old) mapping and the tail
    CHECK(db.name(2) == "Song.MP3" && db.name(7) == "CD3");
    db.addEntry("x.bin", 1, 7);
    db.save(p);  // a second save from the same, still-mapped Database
    re.load(p, fpm::Charset::Cp1252);
    CHECK(re.size() == 9 && re.fullPath(8) == "CD3/x.bin");
}

TEST(loader_rejects_structurally_broken_files) {
    fpm::Database db;
    auto rejects = [&](const std::vector<Rec>& recs, const char* what) {
        bool threw = false;
        std::string msg;
        try { db.load(writeTemp(buildDb(recs)), fpm::Charset::Cp1252); } catch (const std::runtime_error& e) { threw = true; msg = e.what(); }
        CHECK(threw);
        CHECK(msg.find(what) != std::string::npos);
    };
    // parent stored after its child (PID > ID)
    rejects({{"A", 0, 1, false}, {"B", 0, -1, false}}, "unknown parent");
    // C claims A as parent although B (a new top-level entry) was stored in between: not depth-first
    rejects({{"A", 0, -1, false}, {"B", 0, -1, false}, {"C", 0, 0, false}}, "depth-first");
    // sibling after a sub-subtree is fine ...
    db.load(writeTemp(buildDb({{"A", 0, -1, false}, {"B", 0, 0, false}, {"C", 0, 1, false}, {"D", 0, 0, false}})), fpm::Charset::Cp1252);
    CHECK(db.subtreeEnd(0) == 4 && db.subtreeEnd(1) == 3 && db.depth(3) == 1);
    // ... but going back into a closed branch is not
    rejects({{"A", 0, -1, false}, {"B", 0, 0, false}, {"C", 0, 0, false}, {"D", 0, 1, false}}, "depth-first");
}

TEST(failed_load_keeps_the_previous_database) {
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    bool threw = false;
    try { db.load(writeTemp(std::string(100, 'x'))); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    CHECK(db.size() == 7 && db.fullPath(2) == "CD1/Music/Song.MP3");
}

TEST(charset_is_detected_per_medium_and_per_name) {
    std::vector<Rec> recs = {
        {"Russian", 0, -1, false},
        {"\xCF\xF0\xE8\xE2\xE5\xF2.mp3", 1, 0, false},        // cp1251 "Privet"
        {"\xEC\xE8\xF0 \xE4\xF0\xF3\xE7\xFC\xFF.txt", 1, 0, false},
        {"Einf\xFChrung.doc", 1, 0, false},                        // Western name inside a Cyrillic medium
        {"German", 0, -1, false},
        {"M\xFCller.txt", 1, 4, false},
        {"K\xE4se.txt", 1, 4, false},
        {"Gr\xFC\xDF" "e.txt", 1, 4, false},
    };
    fpm::Database db;
    db.load(writeTemp(buildDb(recs)));  // Auto
    CHECK(db.charsetOfMedium(0) == fpm::Charset::Cp1251);
    CHECK(db.charsetOfMedium(4) == fpm::Charset::Cp1252);
    CHECK(db.name(1) == "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82.mp3");  // Cyrillic
    CHECK(db.name(3) == "Einf\xC3\xBChrung.doc");  // u-umlaut, not the Cyrillic soft sign
    CHECK(db.name(5) == "M\xC3\xBCller.txt");
    CHECK(db.charsetSummary().find("1251") != std::string::npos && db.charsetSummary().find("1252") != std::string::npos);
    fpm::SearchOptions o;
    o.pattern = "einf\xC3\xBChrung.doc";
    CHECK(db.search(o).hits == (std::vector<uint32_t>{3}));

    db.setCharset(fpm::Charset::Cp1252);  // forcing overrides detection everywhere
    CHECK(db.charsetSummary().find("Windows-1252") == 0 && db.charsetOfMedium(0) == fpm::Charset::Cp1252);
    db.setCharset(fpm::Charset::Auto);
    CHECK(db.charsetOfMedium(0) == fpm::Charset::Cp1251);
}

TEST(ascii_only_media_do_not_make_the_charset_mixed) {
    fpm::Database db;
    db.load(writeTemp(buildDb({{"A", 0, -1, false}, {"a.txt", 1, 0, false}, {"B", 0, -1, false},
                              {"\xCF\xF0\xE8\xE2\xE5\xF2", 1, 2, false}})));
    CHECK(db.charsetSummary() == "Windows-1251 (Cyrillic)");
    CHECK(db.charsetOfMedium(0) == fpm::Charset::Cp1251);  // follows the dominant code page
}

TEST(remove_from_drops_only_media_added_this_session) {
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("New", 0, fpm::kNoEntry);
    db.addEntry("n.txt", 3, m);
    db.removeFrom(m);
    CHECK(db.size() == 7 && db.liveCount() == 6);
    uint32_t m2 = db.addEntry("Again", 0, fpm::kNoEntry);  // reuses the freed stream space
    db.addEntry("a.txt", 4, m2);
    db.save(tempPath("rm.fpm"));
    fpm::Database back;
    back.load(tempPath("rm.fpm"), fpm::Charset::Cp1252);
    CHECK(back.size() == 9 && back.fullPath(8) == "Again/a.txt" && back.fullPath(2) == "CD1/Music/Song.MP3");
    bool threw = false;
    try { db.removeFrom(5); } catch (const std::runtime_error&) { threw = true; }  // CD2 came from the file
    CHECK(threw);
    threw = false;
    try { db.removeFrom(8); } catch (const std::runtime_error&) { threw = true; }  // not top-level
    CHECK(threw);
}

TEST(scan_falls_back_to_utf8_when_legacy_code_page_loses_names) {
    std::string root = freshDir("fallback");
    writeFile(root + "/\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB.txt", "x");  // Cyrillic name
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);  // a legacy Western database
    CHECK(db.preferredWriteCharset() == fpm::Charset::Cp1252);
    fpm::ScanResult r = fpm::scanDirectory(db, root, {});
    CHECK(r.fellBackToUtf8 && r.lossy == 0 && r.storedAs == fpm::Charset::Utf8);
    CHECK(db.size() == 9 && db.name(8) == "\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB.txt");
    db.save(tempPath("fb.fpm"));
    fpm::Database back;
    back.load(tempPath("fb.fpm"));  // Auto: old media stay Western, the new one is UTF-8
    CHECK(back.name(8) == "\xD1\x84\xD0\xB0\xD0\xB9\xD0\xBB.txt");
    CHECK(back.charsetOfMedium(7) == fpm::Charset::Utf8);

    // names that fit stay in the legacy code page, so the original program can read them
    std::string root2 = freshDir("fits");
    writeFile(root2 + "/M\xC3\xBCller.txt", "x");
    fpm::Database db2;
    db2.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    r = fpm::scanDirectory(db2, root2, {});
    CHECK(!r.fellBackToUtf8 && r.storedAs == fpm::Charset::Cp1252);
    CHECK(db2.name(8) == "M\xC3\xBCller.txt");

    // a new database starts as UTF-8
    fpm::Database fresh;
    fresh.create(tempPath("fresh.fpm"), fpm::Charset::Utf8);
    CHECK(fpm::scanDirectory(fresh, root, {}).storedAs == fpm::Charset::Utf8);
}

TEST(patterns_display_change_and_reindex) {
    fpm::Database db;
    db.create(tempPath("pat.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    db.addEntry("Song.MP3", 1, m);
    db.addEntry("holiday.jpg", 2, m);
    db.addEntry("M\xC3\xBCller.txt", 3, m);
    CHECK(db.pattern(0) == "*A*" && db.pattern(42) == "*.TXT" && db.pattern(63) == "*");
    CHECK(db.pattern(26) == "*_*" && db.pattern(28) == "*.*" && db.pattern(39) == "*.MP*");  // the defaults
    CHECK(db.patternHits(42) == 1);            // only M\xC3\xBCller.txt
    CHECK(db.patternHits(40) == 1);            // *.JP*G: holiday.jpg
    CHECK(db.patternHits(63) == 4);            // "*" matches every record
    CHECK(db.patternHits(51) == 4);

    db.setPattern(51, "*.jpg");                // lower case input is stored upper-cased
    CHECK(db.pattern(51) == "*.JPG");
    CHECK(db.patternHits(51) == 1);            // index bits were rebuilt: only holiday.jpg
    db.setPattern(52, "*\xC3\xBC*");            // non-ASCII goes through the database code page
    CHECK(db.pattern(52) == "*\xC3\x9C*" && db.patternHits(52) == 1);

    bool threw = false;
    try { db.setPattern(63, "x*"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // 63 is fixed: records without any bit would look deleted
    threw = false;
    try { db.setPattern(64, "x"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { db.setPattern(3, ""); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    CHECK(db.pattern(3) == "*D*");  // failed changes leave the pattern alone

    db.save(tempPath("pat.fpm"));
    fpm::Database back;
    back.load(tempPath("pat.fpm"), fpm::Charset::Cp1252);
    CHECK(back.pattern(51) == "*.JPG" && back.patternHits(51) == 1 && back.patternHits(63) == 4);
    for (uint32_t i = 0; i < back.size(); ++i)
        CHECK(back.pattern1(i) == db.pattern1(i) && back.pattern2(i) == db.pattern2(i));
}

TEST(reindex_keeps_deleted_records_deleted) {
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    CHECK(db.deleted(3));
    db.setPattern(0, "*O*");
    CHECK(db.deleted(3) && db.liveCount() == 6);
    db.save(tempPath("pd.fpm"));
    fpm::Database back;
    back.load(tempPath("pd.fpm"), fpm::Charset::Cp1252);
    CHECK(back.deleted(3) && back.liveCount() == 6);
    CHECK(back.patternHits(0) == 2);  // live names containing O: Song.MP3, song2.mp3 (deleted Old.MP3 not counted)
}

TEST(index_prefilter_skips_records_but_never_changes_results) {
    // Real index bits (generated from the default patterns) must prune candidates and still
    // give exactly the results of a plain scan.
    fpm::Database db;
    db.create(tempPath("pf.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    const char* names[] = {"fpm.cpp", "FPM.CPP.bak", "notes.txt", "main.c", "xfpm.cpp", "readme.md", "a.exe", "M\xC3\xBCller.doc", "fpm"};
    for (const char* n : names) db.addEntry(n, 1, m);
    struct Q { const char* pat; std::vector<uint32_t> hits; } queries[] = {
        {"fpm.cpp", {1, 2, 5}},   // substring: fpm.cpp, FPM.CPP.bak, xfpm.cpp
        {"*.cpp", {1, 5}},        // suffix pattern
        {"fpm*", {1, 2, 9}},      // anchored at the start
        {"*.exe", {7}},
        {"readme*", {6}},
        {"a?e", {}},              // '?' queries must not be mis-pruned
        {"*.e?e", {7}},
        {"m\xC3\xBCller", {8}},    // accented letters are matched, never pruned on
        {"zzz", {}},
    };
    for (const Q& q : queries) {
        fpm::SearchOptions o;
        o.pattern = q.pat;
        o.contains = std::string(q.pat).find_first_of("*?") == std::string::npos;  // bare words only
        fpm::SearchResult r = db.search(o);
        std::vector<uint32_t> want;
        for (uint32_t h : q.hits) want.push_back(h + 0);
        CHECK(r.hits == want);
        CHECK(r.prehits >= r.hits.size() && r.prehits <= db.size());
    }
    fpm::SearchOptions o;
    o.pattern = "fpm.cpp";
    o.contains = true;
    CHECK(db.search(o).prehits < db.size() - 1);
    o.contains = false;  // exact: only the file literally named fpm.cpp (case-insensitive)
    CHECK(db.search(o).hits == (std::vector<uint32_t>{1}));  // the prefilter really skipped records (no 'f','p','m' => out)
}

TEST(engine_and_file_version_are_5) {
    CHECK(fpm::Database::kEngineVersion == 5);
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample, 3)), fpm::Charset::Cp1252);
    CHECK(db.formatVersion() == 3);  // reports the file as loaded ...
    db.save(tempPath("v5.fpm"));
    CHECK(db.formatVersion() == 5);  // ... and 5 once it has been written
    std::string f = readFile(tempPath("v5.fpm"));
    uint32_t hdr; std::memcpy(&hdr, f.data(), 4);
    CHECK(static_cast<unsigned char>(f[hdr + 11]) == 5);
    fpm::Database fresh;
    fresh.create(tempPath("v5b.fpm"), fpm::Charset::Utf8);
    CHECK(fresh.formatVersion() == 5);
}

TEST(sizes_of_4_gib_and_more_use_a_trailer_the_original_ignores) {
    const uint64_t big = 5ull * 1024 * 1024 * 1024 + 123;  // ~5 GiB, as a Windows install ISO
    fpm::Database db;
    db.create(tempPath("big_size.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    db.addEntry("win11.iso", big, m);
    db.addEntry("small.txt", 1234, m);
    db.addEntry("edge.bin", 0xFFFFFFFFull, m);          // largest size without a trailer
    db.addEntry("edge2.bin", 0x100000000ull, m);        // smallest size that needs one
    CHECK(db.fileSize(1) == big && db.fileSize(2) == 1234 && db.fileSize(3) == 0xFFFFFFFFull && db.fileSize(4) == 0x100000000ull);
    CHECK(db.subtreeBytes(0) == big + 1234 + 0xFFFFFFFFull + 0x100000000ull);  // 64-bit totals
    db.save(tempPath("big_size.fpm"));

    fpm::Database back;
    back.load(tempPath("big_size.fpm"), fpm::Charset::Cp1252);
    CHECK(back.fileSize(1) == big && back.fileSize(2) == 1234 && back.fileSize(3) == 0xFFFFFFFFull && back.fileSize(4) == 0x100000000ull);
    CHECK(back.name(1) == "win11.iso" && back.name(2) == "small.txt");  // trailer did not disturb neighbours

    // Parse the file the way the original program does: by index offset, reading
    // size, len, UPPER\0, name\0 and nothing after the name.
    std::string f = readFile(tempPath("big_size.fpm"));
    uint32_t hdr;
    std::memcpy(&hdr, f.data(), 4);
    uint32_t off;
    std::memcpy(&off, f.data() + hdr, 4);
    size_t tab = hdr + off;
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, f.data() + o, 4); return v; };
    uint32_t id1 = u32(tab + 20 + 1 * 20);  // record 2 = win11.iso
    uint32_t len = u32(id1 + 4);
    CHECK(u32(id1) == static_cast<uint32_t>(big));                // stored low half = what the original would hold
    CHECK(std::string(f.data() + id1 + 8, len) == "WIN11.ISO");
    CHECK(std::string(f.data() + id1 + 8 + len + 1, len) == "win11.iso");
    uint32_t id2 = u32(tab + 20 + 2 * 20);  // the next record starts 4 bytes after this one ends
    CHECK(id2 == id1 + 8 + 2 * (len + 1) + 4);
    uint32_t idSmall = id2, idEdge = u32(tab + 20 + 3 * 20);
    CHECK(idEdge == idSmall + 8 + 2 * (9 + 1));  // small.txt has no trailer: records stay back to back
}

TEST(size_trailers_survive_reload_append_and_removal) {
    fpm::Database db;
    db.create(tempPath("trl.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("A", 0, fpm::kNoEntry);
    db.addEntry("big.iso", 6ull << 30, m);
    db.save(tempPath("trl.fpm"));

    fpm::Database re;
    re.load(tempPath("trl.fpm"), fpm::Charset::Cp1252);
    uint32_t m2 = re.addEntry("B", 0, fpm::kNoEntry);
    re.addEntry("huge.img", 9ull << 30, m2);
    re.save(tempPath("trl.fpm"));
    fpm::Database re2;
    re2.load(tempPath("trl.fpm"), fpm::Charset::Cp1252);
    CHECK(re2.fileSize(1) == (6ull << 30) && re2.fileSize(3) == (9ull << 30));

    uint32_t t = re2.addEntry("T", 0, fpm::kNoEntry);
    re2.addEntry("t.img", 8ull << 30, t);
    re2.removeFrom(t);  // the removed tail record carries a trailer: its bytes must go too
    uint32_t m3 = re2.addEntry("C", 0, fpm::kNoEntry);
    re2.addEntry("x.bin", 7, m3);
    re2.save(tempPath("trl.fpm"));
    fpm::Database re3;
    re3.load(tempPath("trl.fpm"), fpm::Charset::Cp1252);
    CHECK(re3.size() == 6 && re3.fileSize(1) == (6ull << 30) && re3.fileSize(3) == (9ull << 30));
    CHECK(re3.fileSize(5) == 7 && re3.name(5) == "x.bin");
}

TEST(files_without_trailers_are_not_misread) {
    // Back-to-back records as written by the original program: sizes stay exactly as stored.
    fpm::Database db;
    db.load(writeTemp(buildDb({{"CD", 0, -1, false}, {"a.bin", 0xFFFFFFFFu, 0, false}, {"b.bin", 5, 0, false}}, 4)), fpm::Charset::Cp1252);
    CHECK(db.fileSize(1) == 0xFFFFFFFFull && db.fileSize(2) == 5);
    // a trailer written by buildDb is picked up
    db.load(writeTemp(buildDb({{"CD", 0, -1, false}, {"a.iso", 7, 0, false, 2}, {"b.bin", 5, 0, false}}, 5)), fpm::Charset::Cp1252);
    CHECK(db.fileSize(1) == (2ull << 32) + 7 && db.fileSize(2) == 5);
    // trailer on the very last record (gap to the header, not to another record)
    db.load(writeTemp(buildDb({{"CD", 0, -1, false}, {"z.iso", 1, 0, false, 3}}, 5)), fpm::Charset::Cp1252);
    CHECK(db.fileSize(1) == (3ull << 32) + 1);
}

TEST(scan_records_real_sizes_of_files_over_4_gib) {
    std::string root = freshDir("bigfile");
    std::string p = root + "/win11.iso";
    writeFile(p, "x");
    std::error_code ec;
    std::filesystem::resize_file(p, 4294967296ull + 10, ec);  // sparse: costs no disk space
    if (ec) return;  // file system without sparse/large file support: nothing to test
    fpm::Database db;
    db.create(tempPath("bigscan.fpm"), fpm::Charset::Utf8);
    fpm::scanDirectory(db, root, {});
    CHECK(db.fileSize(1) == 4294967296ull + 10);
    db.save(tempPath("bigscan.fpm"));
    fpm::Database back;
    back.load(tempPath("bigscan.fpm"));
    CHECK(back.fileSize(1) == 4294967296ull + 10 && back.subtreeBytes(0) == 4294967296ull + 10);
}

TEST(reindex_is_identical_with_any_thread_count) {
    fpm::Database db;
    db.create(tempPath("ri.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    for (int i = 0; i < 5000; ++i) db.addEntry("file" + std::to_string(i) + (i % 3 ? ".cpp" : ".pdf"), i, m);
    std::vector<uint64_t> before;
    for (uint32_t i = 0; i < db.size(); ++i) before.push_back(db.pattern1(i) | uint64_t(db.pattern2(i)) << 32);
    for (unsigned threads : {1u, 3u, 8u}) {
        db.reindex(threads, 100);  // force the parallel path on this small database
        for (uint32_t i = 0; i < db.size(); ++i)
            CHECK((db.pattern1(i) | uint64_t(db.pattern2(i)) << 32) == before[i]);
    }
    db.setPattern(46, "*.pdf");  // changes only what pattern 46 matches, via the parallel reindex
    CHECK(db.patternHits(46) == db.patternHits(45) && db.patternHits(46) > 1000);
}

TEST(contains_adds_stars_where_missing) {
    fpm::Database db;
    db.load(writeTemp(buildDb(kSample)), fpm::Charset::Cp1252);
    auto run = [&](const char* pat, bool contains) {
        fpm::SearchOptions o;
        o.pattern = pat;
        o.contains = contains;
        return db.search(o).hits;
    };
    using V = std::vector<uint32_t>;
    CHECK(run("song", false).empty());
    CHECK(run("song", true) == (V{2, 6}));       // *song*
    CHECK(run("song*", true) == (V{2, 6}));      // *song*   (back star already there)
    CHECK(run("*song", true) == (V{2, 6}));      // *song*
    CHECK(run("*ong*", true) == (V{2, 6}));      // nothing added
    CHECK(run("s?ng", true) == (V{2, 6}));       // *s?ng*: wildcards inside are kept
    CHECK(run("s?ng", false).empty());
    CHECK(run("*", true).size() == 6);           // stays a match-all (6 live records)
    CHECK(run("", true).size() == 6);            // an empty pattern becomes "*"
    CHECK(run("", false).empty());
}

TEST(search_can_be_cancelled_and_time_limited) {
    fpm::Database db;
    db.create(tempPath("cancel.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    for (int i = 0; i < 100000; ++i) db.addEntry("file" + std::to_string(i) + ".txt", 1, m);
    fpm::SearchOptions o;
    o.pattern = "*.txt";
    o.contains = true;
    fpm::SearchResult full = db.search(o);
    CHECK(full.complete && full.scanned == full.total && full.hits.size() == 100000);

    std::atomic<bool> cancel{true};  // cancelled before it starts: nothing searched, nothing reported
    o.cancel = &cancel;
    fpm::SearchResult none = db.search(o);
    CHECK(!none.complete && none.scanned == 0 && none.hits.empty());

    o.cancel = nullptr;
    o.timeBudgetMs = 1e-6;  // already over budget when the first block is taken
    fpm::SearchResult cut = db.search(o);
    CHECK(!cut.complete && cut.scanned < cut.total);

    // Whatever prefix an interrupted search covers, its hits are exactly the hits of that prefix.
    for (unsigned threads : {1u, 4u}) {
        o.timeBudgetMs = 0.3;
        o.threads = threads;
        o.minPerThread = 1000;
        fpm::SearchResult part = db.search(o);
        std::vector<uint32_t> want;
        for (uint32_t h : full.hits) if (h < part.scanned) want.push_back(h);  // range starts at entry 0
        CHECK(part.hits == want);
        CHECK(part.complete == (part.scanned == part.total));
    }

    o = {};
    o.pattern = "*.txt";
    o.maxResults = 10;
    fpm::SearchResult capped = db.search(o);
    CHECK(capped.hits.size() == 10 && capped.truncated && capped.complete);
    CHECK(!db.search(fpm::SearchOptions{"*.txt"}).truncated);
}

TEST(live_search_worker_keeps_only_the_newest_request) {
    fpm::Database db;
    db.create(tempPath("ls.fpm"), fpm::Charset::Cp1252);
    uint32_t m = db.addEntry("Disc", 0, fpm::kNoEntry);
    for (int i = 0; i < 200000; ++i) db.addEntry("file" + std::to_string(i) + (i % 2 ? ".mp3" : ".txt"), 1, m);
    fpm::LiveSearch live(db);
    auto request = [&](const char* pat) {
        fpm::SearchOptions o;
        o.pattern = pat;
        o.contains = true;
        return live.submit(o);
    };
    request("file1");
    request("file2");
    uint64_t last = request(".mp3");
    for (int i = 0; i < 4000 && live.busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(!live.busy());
    fpm::LiveSearch::Update u;
    CHECK(live.take(u));
    CHECK(u.generation == last && u.result.hits.size() == 100000 && u.result.complete);  // outdated requests left no trace
    CHECK(!live.take(u));                                                              // each result is handed out once

    request(".txt");
    live.cancelAndWait();  // after this returns the worker no longer reads the database
    CHECK(!live.busy() && !live.take(u));
    uint64_t again = request("file19");
    for (int i = 0; i < 4000 && live.busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(live.take(u) && u.generation == again && u.result.hits.size() == 11111);  // file19, file19x, ... still works
}

TEST(case_sensitive_search) {
    fpm::Database db;
    db.load(writeTemp(buildDb({{"M", 0, -1, false}, {"README", 1, 0, false}, {"Readme", 1, 0, false}, {"readme.txt", 1, 0, false},
                              {"\xC3\x9C" "ber.doc", 1, 0, false}, {"\xC3\xBC" "ber.doc", 1, 0, false}})), fpm::Charset::Utf8);
    auto run = [&](const char* pat, bool cs, bool contains = false) {
        fpm::SearchOptions o;
        o.pattern = pat;
        o.caseSensitive = cs;
        o.contains = contains;
        return db.search(o).hits;
    };
    using V = std::vector<uint32_t>;
    CHECK(run("readme", false) == (V{1, 2}));       // insensitive: README and Readme
    CHECK(run("readme", true).empty());
    CHECK(run("Readme", true) == (V{2}));           // exact, case-sensitive
    CHECK(run("README", true) == (V{1}));
    CHECK(run("Read*", true) == (V{2}));            // anchored wildcard
    CHECK(run("read", true, true) == (V{3}));       // *read* matches only readme.txt
    CHECK(run("*ead*", true) == (V{2, 3}));
    CHECK(run("read", false, true) == (V{1, 2, 3}));
    CHECK(run("R?adme", true) == (V{2}));           // '?' matches any one character, the rest is case-sensitive
    CHECK(run("\xC3\xBC" "ber.doc", false) == (V{4, 5}));  // non-ASCII letters fold too ...
    CHECK(run("\xC3\xBC" "ber.doc", true) == (V{5}));      // ... unless the search is case-sensitive
    CHECK(run("*\xC3\x9C*", true) == (V{4}));
    // the index prefilter must not hide case-sensitive hits
    fpm::Database big;
    big.create(tempPath("cs.fpm"), fpm::Charset::Cp1252);
    uint32_t m = big.addEntry("D", 0, fpm::kNoEntry);
    big.addEntry("Fpm.cpp", 1, m);
    big.addEntry("fpm.cpp", 1, m);
    fpm::SearchOptions o;
    o.pattern = "Fpm.cpp";
    o.caseSensitive = true;
    CHECK(big.search(o).hits == (V{1}));
}
