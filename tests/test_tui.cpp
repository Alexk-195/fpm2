// @file_purpose Unit tests for key decoding, the UI model (navigation, search, prompts, adding sources) and frame rendering.
#include <algorithm>
#include <chrono>
#include <thread>

#include "check.h"
#include "term.h"
#include "test_util.h"
#include "tui.h"

using namespace testutil;
using fpm::Key;
using fpm::KeyType;

namespace {

std::vector<Key> decode(const std::string& bytes, bool flushAtEnd = true) {
    fpm::KeyDecoder d;
    std::vector<Key> keys;
    Key k;
    for (unsigned char b : bytes)
        if (d.feed(b, k)) keys.push_back(k);
    if (flushAtEnd && d.flush(k)) keys.push_back(k);
    return keys;
}

Key ch(char c) { return Key{KeyType::Char, static_cast<uint32_t>(c)}; }

// Plain text of a rendered line: ANSI sequences removed.
std::string plain(const std::string& line) {
    std::string out;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\x1b') {
            while (i < line.size() && !std::isalpha(static_cast<unsigned char>(line[i]))) ++i;
        } else {
            out += line[i];
        }
    }
    return out;
}

size_t columns(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

// Waits for a background scan started by the model to finish and lets the model collect it.
void waitForScan(fpm::Model& m) {
    for (int i = 0; i < 4000 && m.scanning(); ++i) {
        m.poll();
        if (m.scanning()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Lets the background live search finish and hands its result to the model.
void waitForLive(fpm::Model& m) {
    for (int i = 0; i < 4000; ++i) {
        m.poll();
        if (!m.liveActive()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    m.poll();
}

struct Fixture {
    fpm::Database db;
    fpm::Model m;
    explicit Fixture(const std::string& dbFile = "") {
        std::vector<Rec> recs = {
            {"CD1", 0, -1, false},       {"Music", 0, 0, false},      {"Song.MP3", 100, 1, false},
            {"Other.mp3", 7, 1, false},  {"readme.txt", 7, 0, false}, {"CD2", 0, -1, false},
            {"song2.mp3", 200, 5, false}};
        db.load(writeFile(tempPath("tui.fpm"), buildDb(recs)), fpm::Charset::Cp1252);
        m.db = &db;
        m.dbPath = dbFile.empty() ? tempPath("tui_add.fpm") : dbFile;
        m.openFolder(fpm::kNoEntry);
        m.pageRows = 5;
        m.contains = true;  // most tests type bare words
    }
    void keys(const std::string& s) { for (char c : s) m.handleKey(ch(c)); }
    void press(KeyType t) { m.handleKey(Key{t, 0}); }
};

}  // namespace

TEST(keydecoder_basic_keys) {
    auto k = decode("\x1b[A\x1b[B\x1b[C\x1b[D");
    CHECK(k.size() == 4 && k[0].type == KeyType::Up && k[1].type == KeyType::Down &&
          k[2].type == KeyType::Right && k[3].type == KeyType::Left);
    k = decode("\x1b[5~\x1b[6~\x1b[H\x1b[F\x1b[3~\x1b[1~\x1b[4~");
    CHECK(k.size() == 7 && k[0].type == KeyType::PageUp && k[1].type == KeyType::PageDown &&
          k[2].type == KeyType::Home && k[3].type == KeyType::End && k[4].type == KeyType::Delete &&
          k[5].type == KeyType::Home && k[6].type == KeyType::End);
    k = decode("\x1bOA\x1bOH");
    CHECK(k.size() == 2 && k[0].type == KeyType::Up && k[1].type == KeyType::Home);
    k = decode("\r\x7f\t");
    CHECK(k.size() == 3 && k[0].type == KeyType::Enter && k[1].type == KeyType::Backspace && k[2].type == KeyType::Tab);
}

TEST(keydecoder_escape_and_text) {
    auto k = decode("\x1b");  // lone ESC only becomes a key after the idle flush
    CHECK(k.size() == 1 && k[0].type == KeyType::Escape);
    CHECK(decode("\x1b", false).empty());
    k = decode("\x1b[A\x1b");
    CHECK(k.size() == 2 && k[1].type == KeyType::Escape);
    k = decode("a\xD1\x8F\xE2\x82\xAC");  // a, Cyrillic ya, euro sign
    CHECK(k.size() == 3 && k[0].cp == 'a' && k[1].cp == 0x44F && k[2].cp == 0x20AC);
    k = decode("\x1bx");  // Alt+x arrives as ESC x: the key itself is kept
    CHECK(k.size() == 1 && k[0].type == KeyType::Char && k[0].cp == 'x');
    k = decode("\x1b[99;5Zq");  // unknown CSI sequences are swallowed whole
    CHECK(k.size() == 1 && k[0].cp == 'q');
}

TEST(model_browse_navigation) {
    Fixture f;
    CHECK(f.m.rows == (std::vector<uint32_t>{0, 5}));  // media list
    f.press(KeyType::Down);
    CHECK(f.m.selected() == 5);
    f.press(KeyType::Down);  // clamps at the end
    CHECK(f.m.selected() == 5);
    f.press(KeyType::Up);
    f.press(KeyType::Enter);  // open CD1
    CHECK(f.m.folder == 0 && f.m.rows == (std::vector<uint32_t>{1, 4}));
    f.press(KeyType::Right);  // open Music
    CHECK(f.m.folder == 1 && f.m.rows == (std::vector<uint32_t>{2, 3}));
    f.press(KeyType::Backspace);
    CHECK(f.m.folder == 0 && f.m.selected() == 1);  // cursor returns to the folder we left
    f.press(KeyType::Left);
    CHECK(f.m.folder == fpm::kNoEntry && f.m.selected() == 0);
    f.press(KeyType::Left);  // already at the top: nothing happens
    CHECK(f.m.folder == fpm::kNoEntry);
    f.press(KeyType::End);
    CHECK(f.m.selected() == 5);
    f.press(KeyType::Home);
    CHECK(f.m.selected() == 0);
}

TEST(model_scrolling_keeps_cursor_visible) {
    fpm::Database db;
    std::vector<Rec> recs = {{"M", 0, -1, false}};
    for (int i = 0; i < 50; ++i) recs.push_back({"f" + std::to_string(i), 1, 0, false});
    db.load(writeFile(tempPath("scroll.fpm"), buildDb(recs)), fpm::Charset::Cp1252);
    fpm::Model m;
    m.db = &db;
    m.openFolder(0);
    m.pageRows = 10;
    for (int i = 0; i < 25; ++i) m.handleKey(Key{KeyType::Down, 0});
    CHECK(m.cursor == 25 && m.cursor >= m.top && m.cursor < m.top + 10);
    m.handleKey(Key{KeyType::PageDown, 0});
    CHECK(m.cursor == 34 && m.cursor < m.top + 10);
    m.handleKey(Key{KeyType::End, 0});
    CHECK(m.cursor == 49 && m.top == 40);
    m.handleKey(Key{KeyType::Home, 0});
    CHECK(m.cursor == 0 && m.top == 0);
}

TEST(model_search_flow) {
    Fixture f;
    f.keys("/mp3");
    CHECK(f.m.prompt == fpm::Model::Prompt::Search && f.m.input == "mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.mode == fpm::Model::Mode::Results);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}) && f.m.lastHits == 3);
    f.press(KeyType::Down);  // select Other.mp3
    f.press(KeyType::Enter);  // jump to its folder with it selected
    CHECK(f.m.mode == fpm::Model::Mode::Browse && f.m.folder == 1 && f.m.selected() == 3);

    f.keys("/music");  // searching for a folder name; Enter opens the folder itself
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{1}));
    f.press(KeyType::Enter);
    CHECK(f.m.mode == fpm::Model::Mode::Browse && f.m.folder == 1);

    f.keys("/zzzz");
    f.press(KeyType::Enter);
    CHECK(f.m.mode == fpm::Model::Mode::Results && f.m.rows.empty());
    f.press(KeyType::Escape);
    CHECK(f.m.mode == fpm::Model::Mode::Browse && f.m.folder == 1);
}

TEST(model_search_scope_and_options) {
    Fixture f;
    f.m.openFolder(0);
    f.keys("f");  // scope = the folder being shown (CD1)
    CHECK(f.m.scopeRecord == 0);
    f.keys("/mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3}));  // song2.mp3 on CD2 is out of scope
    f.press(KeyType::Escape);
    f.keys("f");
    f.keys("i");  // matching folders list their content
    f.keys("/music");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{1, 2, 3}));
}

TEST(model_prompt_editing) {
    Fixture f;
    f.keys("/ab");
    f.m.handleKey(Key{KeyType::Char, 0x44F});  // Cyrillic ya
    CHECK(f.m.input == "ab\xD1\x8F");
    f.press(KeyType::Backspace);                // removes the whole code point
    CHECK(f.m.input == "ab");
    f.m.handleKey(Key{KeyType::Char, 21});     // Ctrl-U clears
    CHECK(f.m.input.empty());
    f.keys("zz");
    f.press(KeyType::Escape);                   // cancel: no search, no mode change
    CHECK(f.m.prompt == fpm::Model::Prompt::None && f.m.mode == fpm::Model::Mode::Browse);
    f.keys("/q");                               // 'q' types text inside a prompt, it must not quit
    CHECK(!f.m.quit && f.m.input == "q");
    f.press(KeyType::Escape);
    f.keys("q");
    CHECK(f.m.quit);
}

TEST(model_goto_record) {
    Fixture f;
    f.keys("g3");
    f.press(KeyType::Enter);  // record 3 = Song.MP3 inside Music
    CHECK(f.m.folder == 1 && f.m.selected() == 2);
    f.keys("g99");
    f.press(KeyType::Enter);
    CHECK(f.m.status.find("No such record") == 0 && f.m.folder == 1);
}

TEST(model_add_source_saves_database) {
    std::string root = freshDir("tui_src");
    writeFile(root + "/one.txt", "1");
    std::string dbFile = tempPath("tui_add2.fpm");
    std::remove(dbFile.c_str());
    Fixture f(dbFile);
    size_t before = f.db.size();
    f.keys("a");
    CHECK(f.m.prompt == fpm::Model::Prompt::AddDir);
    f.keys(root);
    f.press(KeyType::Enter);
    CHECK(f.m.prompt == fpm::Model::Prompt::AddLabel);
    f.keys("Fresh");
    f.press(KeyType::Enter);
    waitForScan(f.m);
    CHECK(f.db.size() == before + 2);
    CHECK(f.m.status.find("Added 2 records") == 0);
    CHECK(f.m.folder == fpm::kNoEntry && f.db.name(f.m.selected()) == "Fresh");
    fpm::Database back;
    back.load(dbFile, fpm::Charset::Cp1252);
    CHECK(back.size() == before + 2 && back.fullPath(static_cast<uint32_t>(before) + 1) == "Fresh/one.txt");

    f.keys("a");
    f.keys("/does/not/exist");
    f.press(KeyType::Enter);
    f.press(KeyType::Enter);
    CHECK(f.m.status.find("Error:") == 0);
}

TEST(model_charset_cycle_changes_names) {
    fpm::Database db;
    db.load(writeFile(tempPath("cs.fpm"), buildDb({{"M\xFCller", 0, -1, false}})), fpm::Charset::Cp1252);
    fpm::Model m;
    m.db = &db;
    m.openFolder(fpm::kNoEntry);
    CHECK(db.name(0) == "M\xC3\xBCller");
    m.handleKey(ch('c'));  // Auto -> cp1251
    CHECK(db.charset() == fpm::Charset::Cp1251 && db.name(0) != "M\xC3\xBCller");
    CHECK(m.status.find("1251") != std::string::npos);
}

TEST(render_frame_geometry) {
    Fixture f;
    for (auto [w, h] : {std::pair<int, int>{80, 24}, {40, 10}, {120, 8}, {20, 6}}) {
        auto lines = fpm::renderFrame(f.m, w, h);
        CHECK(static_cast<int>(lines.size()) == h);
        for (const std::string& l : lines) CHECK(columns(plain(l)) == static_cast<size_t>(w));
    }
}

TEST(render_frame_content) {
    Fixture f;
    auto lines = fpm::renderFrame(f.m, 80, 12);
    CHECK(plain(lines[0]).find("FPM2 engine v5") != std::string::npos);
    CHECK(plain(lines[0]).find("file v4") != std::string::npos);  // the fixture file is written as v4
    CHECK(plain(lines[0]).find("7 records") != std::string::npos);
    CHECK(plain(lines[1]).find("(all media)") != std::string::npos);
    CHECK(plain(lines[2]).find("CD1/") != std::string::npos && plain(lines[2]).find("2 items") != std::string::npos);
    CHECK(lines[2].find("\x1b[7m") != std::string::npos);  // cursor row is highlighted

    f.keys("/mp3");
    f.press(KeyType::Enter);
    lines = fpm::renderFrame(f.m, 80, 12);
    CHECK(plain(lines[1]).find("3 hits") != std::string::npos);
    CHECK(f.m.lastPrehits >= 3 && f.m.lastPrehits <= f.db.size());
    CHECK(plain(lines[1]).find("prehits: " + std::to_string(f.m.lastPrehits)) != std::string::npos);
    CHECK(plain(lines[2]).find("CD1/Music/Song.MP3") != std::string::npos);  // full path in results
    CHECK(plain(lines[2]).find("100 B") != std::string::npos);
    f.keys("p");  // names only
    lines = fpm::renderFrame(f.m, 80, 12);
    CHECK(plain(lines[2]).find("CD1/Music") == std::string::npos && plain(lines[2]).find("Song.MP3") != std::string::npos);

    f.press(KeyType::Escape);
    f.keys("?");
    lines = fpm::renderFrame(f.m, 80, 20);
    CHECK(plain(lines[2]).find("Navigation") != std::string::npos);
    f.keys("x");  // any key closes help
    CHECK(!f.m.helpVisible);
}

TEST(render_long_names_are_truncated_keeping_the_tail) {
    fpm::Database db;
    std::string longName(200, 'a');
    db.load(writeFile(tempPath("long.fpm"), buildDb({{"M", 0, -1, false}, {longName + ".mp3", 1, 0, false}})), fpm::Charset::Cp1252);
    fpm::Model m;
    m.db = &db;
    m.openFolder(fpm::kNoEntry);
    m.query = "mp3";
    m.mode = fpm::Model::Mode::Results;
    m.rows = {1};
    auto lines = fpm::renderFrame(m, 60, 10);
    std::string row = plain(lines[2]);
    CHECK(columns(row) == 60);
    CHECK(row.find(".mp3") != std::string::npos && row.find("\xE2\x80\xA6") != std::string::npos);
}

TEST(render_empty_database_hints_at_adding) {
    fpm::Database db;
    db.create(tempPath("empty.fpm"), fpm::Charset::Utf8);
    fpm::Model m;
    m.db = &db;
    m.openFolder(fpm::kNoEntry);
    auto lines = fpm::renderFrame(m, 80, 10);
    CHECK(plain(lines[2]).find("add a source") != std::string::npos);
}

TEST(human_size) {
    CHECK(fpm::humanSize(0) == "0 B");
    CHECK(fpm::humanSize(1023) == "1023 B");
    CHECK(fpm::humanSize(1024) == "1.0 KB");
    CHECK(fpm::humanSize(5ull * 1024 * 1024 * 1024) == "5.0 GB");
}

TEST(model_charset_cycle_is_per_model) {
    // The cycle position lives in the model, not in a hidden global: a second model starts at Auto again.
    fpm::Database db;
    db.load(writeFile(tempPath("cs2.fpm"), buildDb({{"M", 0, -1, false}})), fpm::Charset::Cp1252);
    fpm::Model a, b;
    a.db = b.db = &db;
    a.handleKey(ch('c'));
    CHECK(a.status.find("1251") != std::string::npos);
    a.handleKey(ch('c'));
    CHECK(a.status.find("1252") != std::string::npos);
    b.handleKey(ch('c'));
    CHECK(b.status.find("1251") != std::string::npos);
    for (int i = 0; i < 3; ++i) b.handleKey(ch('c'));  // 1252, Latin-1, UTF-8 ... then Auto again
    b.handleKey(ch('c'));
    CHECK(b.status.find("Auto") != std::string::npos && b.charsetChoice == 0);
}

TEST(model_patterns_view_edit_and_save) {
    std::string dbFile = tempPath("tui_pat.fpm");
    Fixture f(dbFile);
    f.keys("P");
    CHECK(f.m.mode == fpm::Model::Mode::Patterns && f.m.rows.size() == 64 && f.m.patternHits.size() == 64);
    auto lines = fpm::renderFrame(f.m, 80, 12);
    CHECK(plain(lines[1]).find("Index patterns") != std::string::npos);
    CHECK(plain(lines[2]).find("[ 0]") != std::string::npos && plain(lines[2]).find("7 records") != std::string::npos);
    f.keys("/");  // entry-list keys are inert here
    CHECK(f.m.prompt == fpm::Model::Prompt::None);

    for (int i = 0; i < 54; ++i) f.press(KeyType::Down);  // the fixture file has "*" everywhere
    f.press(KeyType::Enter);
    CHECK(f.m.prompt == fpm::Model::Prompt::EditPattern && f.m.input == "*" && f.m.editIndex == 54);
    f.press(KeyType::Backspace);
    f.keys("*song*");
    f.press(KeyType::Enter);
    CHECK(f.m.status.find("Pattern 54 changed") == 0);
    CHECK(f.db.pattern(54) == "*SONG*" && f.m.patternHits[54] == 2);  // Song.MP3, song2.mp3
    fpm::Database back;
    back.load(dbFile, fpm::Charset::Cp1252);
    CHECK(back.pattern(54) == "*SONG*");  // saved immediately

    f.press(KeyType::End);                // pattern 63 is fixed
    f.press(KeyType::Enter);
    CHECK(f.m.prompt == fpm::Model::Prompt::None && f.m.status.find("63") != std::string::npos);

    f.press(KeyType::Escape);
    CHECK(f.m.mode == fpm::Model::Mode::Browse);
}

TEST(model_plain_words_match_whole_name_like_the_original) {
    Fixture f;
    f.m.contains = false;
    f.keys("/mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows.empty());            // no file is named exactly "mp3"
    f.press(KeyType::Escape);
    f.keys("/song.mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2}));
    f.press(KeyType::Escape);
    f.keys("/*mp3");                    // explicit wildcard: names ending in mp3
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));
    f.press(KeyType::Escape);
    f.keys("w");                        // toggle: bare words match anywhere
    CHECK(f.m.contains && f.m.status.find("Contains") == 0);
    f.keys("/mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));
    auto lines = fpm::renderFrame(f.m, 100, 12);
    CHECK(plain(lines[lines.size() - 3]).find("[x] contains (w)") != std::string::npos);
}

TEST(model_search_in_record_number) {
    Fixture f;
    f.keys("n");
    CHECK(f.m.prompt == fpm::Model::Prompt::SearchIn && f.m.input.empty());
    f.keys("6");  // record 6 = CD2
    f.press(KeyType::Enter);
    CHECK(f.m.scopeRecord == 5);
    f.keys("/mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{6}));  // only song2.mp3 below CD2
    auto lines = fpm::renderFrame(f.m, 100, 12);
    CHECK(plain(lines[lines.size() - 3]).find("search in: [6] CD2") != std::string::npos);

    f.keys("n");  // prompt starts with the current value
    CHECK(f.m.input == "6");
    f.press(KeyType::Backspace);
    f.keys("99");
    f.press(KeyType::Enter);
    CHECK(f.m.scopeRecord == 5 && f.m.status.find("No such record: 99") == 0);  // unchanged on error
    f.keys("n");
    f.m.handleKey(Key{KeyType::Char, 21});
    f.keys("0");
    f.press(KeyType::Enter);
    CHECK(f.m.scopeRecord == fpm::kNoEntry);
    f.keys("/mp3");
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));
}

TEST(render_option_line_shows_the_switches) {
    Fixture f;
    auto opt = [&] { auto l = fpm::renderFrame(f.m, 100, 12); return plain(l[l.size() - 3]); };
    CHECK(opt().find("[x] full path (p)") != std::string::npos);
    CHECK(opt().find("[ ] children (i)") != std::string::npos);
    CHECK(opt().find("[x] contains (w)") != std::string::npos);  // the fixture enables it
    CHECK(opt().find("search in: all") != std::string::npos);
    f.keys("pi");
    CHECK(opt().find("[ ] full path (p)") != std::string::npos && opt().find("[x] children (i)") != std::string::npos);
    f.keys("P");
    CHECK(plain(fpm::renderFrame(f.m, 100, 12)[9]).find("full path") == std::string::npos);  // not shown for patterns
}

TEST(live_search_follows_the_typed_text) {
    Fixture f;
    f.keys("/");
    CHECK(f.m.prompt == fpm::Model::Prompt::Search && f.m.rows == (std::vector<uint32_t>{0, 5}));  // nothing typed: list unchanged
    using V = std::vector<uint32_t>;
    f.keys("m");
    CHECK(f.m.liveActive());  // the request is pending until the next poll
    waitForLive(f.m);
    CHECK(f.m.mode == fpm::Model::Mode::Results && f.m.rows == (V{1, 2, 3, 4, 6}));  // names containing "m"
    f.keys("p");
    waitForLive(f.m);
    CHECK(f.m.rows == (V{2, 3, 6}));
    f.keys("3");
    waitForLive(f.m);
    CHECK(f.m.rows == (V{2, 3, 6}) && f.m.prompt == fpm::Model::Prompt::Search);
    f.press(KeyType::Backspace);
    waitForLive(f.m);
    CHECK(f.m.input == "mp" && f.m.rows == (V{2, 3, 6}));
    auto lines = fpm::renderFrame(f.m, 100, 12);
    CHECK(plain(lines[1]).find("live: 3 hits") != std::string::npos);
    CHECK(plain(lines[2]).find("CD1/Music/Song.MP3") != std::string::npos);  // results are listed behind the prompt
    f.press(KeyType::Enter);                                                 // the full search keeps the results
    CHECK(f.m.prompt == fpm::Model::Prompt::None && f.m.mode == fpm::Model::Mode::Results && f.m.rows == (V{2, 3, 6}));
    CHECK(!f.m.liveActive());
}

TEST(live_search_escape_and_empty_prompt_restore_the_previous_list) {
    Fixture f;
    f.m.openFolder(0);          // rows {1 Music, 4 readme.txt}
    f.press(KeyType::Down);     // cursor on readme.txt
    f.keys("/m");
    waitForLive(f.m);
    CHECK(f.m.mode == fpm::Model::Mode::Results);
    f.press(KeyType::Escape);
    CHECK(f.m.prompt == fpm::Model::Prompt::None && f.m.mode == fpm::Model::Mode::Browse && f.m.folder == 0);
    CHECK(f.m.rows == (std::vector<uint32_t>{1, 4}) && f.m.selected() == 4);
    CHECK(!f.m.liveActive());

    f.keys("/mp");
    waitForLive(f.m);
    f.press(KeyType::Backspace);
    f.press(KeyType::Backspace);  // empty again: back to the folder listing, prompt stays open
    CHECK(f.m.prompt == fpm::Model::Prompt::Search && f.m.input.empty());
    CHECK(f.m.mode == fpm::Model::Mode::Browse && f.m.rows == (std::vector<uint32_t>{1, 4}));
    f.keys("s");              // typing again works after that
    waitForLive(f.m);
    CHECK(f.m.mode == fpm::Model::Mode::Results);
    f.press(KeyType::Escape);
    CHECK(f.m.mode == fpm::Model::Mode::Browse && f.m.rows == (std::vector<uint32_t>{1, 4}));
}

TEST(live_search_results_can_be_browsed_while_typing) {
    Fixture f;
    f.keys("/m");
    waitForLive(f.m);
    CHECK(f.m.selected() == 1);
    f.press(KeyType::Down);
    f.press(KeyType::Down);
    CHECK(f.m.selected() == 3);
    f.keys("p");  // narrower result list: the cursor stays on the same record
    waitForLive(f.m);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}) && f.m.selected() == 3);
    f.press(KeyType::End);
    CHECK(f.m.selected() == 6);
    f.press(KeyType::Home);
    CHECK(f.m.selected() == 2);
}

TEST(live_search_uses_the_contains_option) {
    Fixture f;
    f.m.contains = false;
    f.keys("/mp3");
    waitForLive(f.m);
    CHECK(f.m.rows.empty());  // no file is named exactly "mp3"
    f.press(KeyType::Escape);
    f.keys("/*mp3");
    waitForLive(f.m);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));  // old style: the pattern as typed
    f.press(KeyType::Escape);
    f.m.contains = true;
    f.keys("/mp3");
    waitForLive(f.m);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));  // stars added in front and back
    f.press(KeyType::Escape);
    f.keys("/s?ng");
    waitForLive(f.m);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 6}));     // *s?ng*
}

TEST(live_search_stops_at_its_time_budget_and_enter_finishes_the_job) {
    Fixture f;
    f.m.liveBudgetMs = 1e-6;  // over budget before the first block
    f.keys("/mp3");
    waitForLive(f.m);
    auto lines = fpm::renderFrame(f.m, 120, 12);
    CHECK(plain(lines[1]).find("stopped after") != std::string::npos && plain(lines[1]).find("Enter = full search") != std::string::npos);
    f.press(KeyType::Enter);  // the complete search has no budget
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));
    auto done = fpm::renderFrame(f.m, 100, 12);
    CHECK(plain(done[1]).find("3 hits") != std::string::npos && plain(done[1]).find("stopped") == std::string::npos);
}

TEST(live_search_caps_the_number_of_hits_shown) {
    Fixture f;
    f.m.liveCap = 2;
    f.keys("/mp3");
    waitForLive(f.m);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3}));
    auto lines = fpm::renderFrame(f.m, 100, 12);
    CHECK(plain(lines[1]).find("first 2 hits") != std::string::npos);
    f.press(KeyType::Enter);
    CHECK(f.m.rows == (std::vector<uint32_t>{2, 3, 6}));  // Enter shows everything
}

TEST(model_case_sensitive_toggle_applies_to_live_and_full_search) {
    std::vector<Rec> recs = {{"M", 0, -1, false}, {"README", 1, 0, false}, {"Readme", 1, 0, false}, {"readme", 1, 0, false}};
    fpm::Database db;
    db.load(writeFile(tempPath("cs_tui.fpm"), buildDb(recs)), fpm::Charset::Cp1252);
    fpm::Model m;
    m.db = &db;
    m.openFolder(fpm::kNoEntry);
    using V = std::vector<uint32_t>;
    for (char ch : std::string("/readme")) m.handleKey(Key{KeyType::Char, static_cast<uint32_t>(ch)});
    waitForLive(m);
    CHECK(m.rows == (V{1, 2, 3}));
    m.handleKey(Key{KeyType::Escape, 0});
    m.handleKey(Key{KeyType::Char, 's'});
    CHECK(m.caseSensitive && m.status.find("Case-sensitive") == 0);
    for (char ch : std::string("/Readme")) m.handleKey(Key{KeyType::Char, static_cast<uint32_t>(ch)});
    waitForLive(m);
    CHECK(m.rows == (V{2}));
    m.handleKey(Key{KeyType::Enter, 0});
    CHECK(m.rows == (V{2}));
    auto lines = fpm::renderFrame(m, 110, 12);
    CHECK(plain(lines[lines.size() - 3]).find("[x] case (s)") != std::string::npos);
}
