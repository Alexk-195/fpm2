// @file_purpose Implements the text UI model, the frame renderer and the interactive terminal loop.
#include "tui.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

#include "scan.h"

namespace fpm {

namespace {

constexpr const char* kReset = "\x1b[0m";
constexpr const char* kInverse = "\x1b[7m";
constexpr const char* kDirStyle = "\x1b[1;36m";
constexpr const char* kDimStyle = "\x1b[2m";

size_t cpCount(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

// Fits `s` into exactly `width` columns (1 column per code point). `keepTail` truncates at the
// front instead (paths are most informative at their end).
std::string fit(const std::string& s, size_t width, bool keepTail = false) {
    size_t n = cpCount(s);
    if (n <= width) return s + std::string(width - n, ' ');
    if (width == 0) return "";
    size_t keep = width - 1, skip = keepTail ? n - keep : 0, seen = 0;
    std::string out = keepTail ? "\xE2\x80\xA6" : "";
    for (size_t i = 0; i < s.size();) {
        size_t start = i;
        nextCodepoint(s, i);
        if (seen >= skip && seen < skip + keep) out.append(s, start, i - start);
        ++seen;
    }
    if (!keepTail) out += "\xE2\x80\xA6";
    return out;
}

std::string padLeft(const std::string& s, size_t width) {
    size_t n = cpCount(s);
    return n >= width ? s : std::string(width - n, ' ') + s;
}

void popCodepoint(std::string& s) {
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
    if (!s.empty()) s.pop_back();
}

const Charset kCharsetCycle[] = {Charset::Auto, Charset::Cp1251, Charset::Cp1252, Charset::Latin1, Charset::Utf8};

}  // namespace

std::string humanSize(uint64_t b) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1024 && u < 4) { v /= 1024; ++u; }
    char buf[32];
    if (u == 0) std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
    else std::snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

// ------------------------------------------------------------------ Model

void Model::scrollIntoView() {
    if (rows.empty()) { top = cursor = 0; return; }
    cursor = std::min(cursor, rows.size() - 1);
    size_t page = static_cast<size_t>(std::max(1, pageRows));
    if (cursor < top) top = cursor;
    if (cursor >= top + page) top = cursor + 1 - page;
}

void Model::openFolder(uint32_t f, uint32_t select) {
    mode = Mode::Browse;
    folder = f;
    rows = db->children(f);
    cursor = top = 0;
    if (select != kNoEntry) {
        auto it = std::find(rows.begin(), rows.end(), select);
        if (it != rows.end()) cursor = static_cast<size_t>(it - rows.begin());
    }
    scrollIntoView();
}

void Model::runSearch(const std::string& pattern) {
    if (pattern.empty()) { leaveResults(); return; }
    SearchOptions o;
    o.pattern = pattern;
    o.includeChildren = includeChildren;
    o.contains = contains;
    o.caseSensitive = caseSensitive;
    o.scope = scopeRecord;
    SearchResult r = db->search(o);
    query = pattern;
    lastHits = r.hits.size();
    lastPrehits = r.prehits;
    lastSearchMs = r.millis;
    rows = std::move(r.hits);
    mode = Mode::Results;
    cursor = top = 0;
    status.clear();
    scrollIntoView();
}

void Model::leaveResults() {
    if (mode == Mode::Results) openFolder(folder);
}

void Model::openPatterns() {
    mode = Mode::Patterns;
    rows.clear();
    patternHits.clear();
    for (uint32_t i = 0; i < Database::kPatternCount; ++i) {
        rows.push_back(i);
        patternHits.push_back(db->patternHits(i));
    }
    cursor = top = 0;
    scrollIntoView();
}

void Model::editPattern(const std::string& text) {
    stopLive();
    try {
        db->setPattern(editIndex, text);
        db->save(dbPath);
        for (size_t i = 0; i < patternHits.size(); ++i) patternHits[i] = db->patternHits(i);
        status = "Pattern " + std::to_string(editIndex) + " changed, index rebuilt, saved";
    } catch (const std::exception& e) {
        status = std::string("Error: ") + e.what();
    }
}

void Model::goUp() {
    if (mode == Mode::Patterns) openFolder(folder);
    else if (mode == Mode::Results) leaveResults();
    else if (folder != kNoEntry) openFolder(db->parent(folder), folder);
}

void Model::activate() {
    uint32_t sel = selected();
    if (sel == kNoEntry) return;
    if (mode == Mode::Patterns) {
        editIndex = sel;
        if (sel == Database::kPatternCount - 1) { status = "Pattern 63 must stay '*'"; return; }
        prompt = Prompt::EditPattern;
        input = db->pattern(sel);
        return;
    }
    if (db->isDir(sel)) openFolder(sel);
    else if (mode == Mode::Results) openFolder(db->parent(sel), sel);
}

void Model::gotoRecord(uint32_t nr) {
    if (nr < 1 || nr > db->size() || db->deleted(nr - 1)) {
        status = "No such record: " + std::to_string(nr);
        return;
    }
    openFolder(db->parent(nr - 1), nr - 1);
}

void Model::cycleCharset() {
    stopLive();
    charsetChoice = (charsetChoice + 1) % (sizeof kCharsetCycle / sizeof *kCharsetCycle);
    const Charset cs = kCharsetCycle[charsetChoice];
    db->setCharset(cs);
    status = std::string("Charset: ") + charsetName(cs);
    if (cs == Charset::Auto) status += " -> " + db->charsetSummary();
}

void Model::move(long delta) {
    if (rows.empty()) return;
    long c = static_cast<long>(cursor) + delta;
    c = std::max(0L, std::min(c, static_cast<long>(rows.size()) - 1));
    cursor = static_cast<size_t>(c);
    scrollIntoView();
}

void Model::addSource(const std::string& dir, const std::string& label) {
    if (dbPath.empty()) { status = "No database file to save to"; return; }
    stopLive();
    ScanOptions so;
    so.label = label;
    so.saveTo = dbPath;
    so.discardOnCancel = true;
    try {
        job = std::make_unique<ScanJob>(*db, dir, so);
        scanLabel = dir;
        scanProgress = job->progress();
    } catch (const std::exception& e) {
        status = std::string("Error: ") + e.what();
    }
}

void Model::cancelScan() {
    if (job) {
        job->cancel();
        status = "Cancelling...";
    }
}

bool Model::poll() {
    if (job) {
        pollScan();
        return true;
    }
    return pollLive();
}

void Model::pollScan() {
    scanProgress = job->progress();
    if (!job->finished()) return;
    uint32_t first = job->firstEntry();
    std::string error;
    ScanResult r;
    try {
        r = job->wait();
    } catch (const std::exception& e) {
        error = e.what();
    }
    job.reset();  // the writer thread is gone: the database is ours again
    if (!error.empty()) {
        status = "Error: " + error;
        openFolder(folder);
    } else if (r.aborted) {
        status = "Scan cancelled, nothing was added";
        openFolder(folder);
    } else {
        openFolder(kNoEntry, first);
        status = "Added " + std::to_string(r.added) + " records, saved to " + dbPath;
        if (r.fellBackToUtf8) status += "  (stored as UTF-8: names did not fit the old code page)";
        if (r.unreadable) status += "  (" + std::to_string(r.unreadable) + " unreadable dirs)";
    }
}

void Model::saveView() {
    saved.mode = mode;
    saved.folder = folder;
    saved.rows = rows;
    saved.cursor = cursor;
    saved.top = top;
    saved.query = query;
    saved.lastHits = lastHits;
    saved.lastPrehits = lastPrehits;
    saved.lastSearchMs = lastSearchMs;
}

void Model::restoreView() {
    mode = saved.mode;
    folder = saved.folder;
    rows = saved.rows;  // a copy: the prompt may stay open and need the baseline again
    cursor = saved.cursor;
    top = saved.top;
    query = saved.query;
    lastHits = saved.lastHits;
    lastPrehits = saved.lastPrehits;
    lastSearchMs = saved.lastSearchMs;
    liveShown = false;
    scrollIntoView();
}

// Ends live searching: nothing may still read the database afterwards.
void Model::stopLive() {
    liveDirty = false;
    if (live) live->cancelAndWait();
}

void Model::onSearchInputChanged() {
    if (input.empty()) {
        stopLive();
        if (liveShown) restoreView();
        return;
    }
    liveDirty = true;
    liveEdited = std::chrono::steady_clock::now();
}

bool Model::pollLive() {
    if (prompt != Prompt::Search) return false;
    bool changed = false;
    if (liveDirty) {
        const auto debounce = std::chrono::milliseconds(db->size() > 200000 ? 30 : 0);
        if (std::chrono::steady_clock::now() - liveEdited >= debounce) {
            liveDirty = false;
            if (!live) live = std::make_unique<LiveSearch>(*db);
            SearchOptions o;
            o.pattern = input;
            o.contains = contains;
            o.caseSensitive = caseSensitive;
            o.includeChildren = includeChildren;
            o.scope = scopeRecord;
            o.maxResults = liveCap;
            o.timeBudgetMs = liveBudgetMs;
            liveGen = live->submit(o);
        }
    }
    LiveSearch::Update u;
    if (live && live->take(u) && u.generation == liveGen) {
        const uint32_t selectedId = selected();
        SearchResult& r = u.result;
        if (!liveShown) liveShown = true;
        rows = std::move(r.hits);
        mode = Mode::Results;
        query = input;
        lastHits = rows.size();
        lastPrehits = r.prehits;
        lastSearchMs = r.millis;
        auto it = std::lower_bound(rows.begin(), rows.end(), selectedId);  // keep the cursor on the same record
        cursor = selectedId != kNoEntry && it != rows.end() && *it == selectedId ? static_cast<size_t>(it - rows.begin()) : std::min(cursor, rows.empty() ? 0 : rows.size() - 1);
        char buf[200];
        if (!r.complete) {
            std::snprintf(buf, sizeof buf, "live: %zu hits so far, stopped after %.0f ms (%.0f%% searched) - Enter = full search",
                          rows.size(), liveBudgetMs, r.total ? 100.0 * static_cast<double>(r.scanned) / static_cast<double>(r.total) : 100.0);
        } else if (r.truncated) {
            std::snprintf(buf, sizeof buf, "live: first %zu hits - Enter = all hits", rows.size());
        } else {
            std::snprintf(buf, sizeof buf, "live: %zu hits in %.1f ms, prehits: %zu", rows.size(), r.millis, r.prehits);
        }
        liveLine = buf;
        scrollIntoView();
        changed = true;
    }
    return changed;
}

void Model::submitPrompt() {
    std::string text = input;
    Prompt p = prompt;
    if (p == Prompt::Search) {  // the complete search replaces the preview
        stopLive();
        liveShown = false;
        saved.rows.clear();
    }
    prompt = Prompt::None;
    input.clear();
    switch (p) {
        case Prompt::Search: runSearch(text); break;
        case Prompt::Goto:
            if (!text.empty()) gotoRecord(static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10)));
            break;
        case Prompt::AddDir:
            if (text.empty()) break;
            pendingDir = text;
            prompt = Prompt::AddLabel;
            break;
        case Prompt::AddLabel: addSource(pendingDir, text); break;
        case Prompt::EditPattern: editPattern(text); break;
        case Prompt::SearchIn: {
            uint32_t nr = static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
            if (nr == 0) {
                scopeRecord = kNoEntry;
                status = "Searching the whole database";
            } else if (nr > db->size() || db->deleted(nr - 1)) {
                status = "No such record: " + std::to_string(nr);
            } else {
                scopeRecord = nr - 1;
                status = "Searching below [" + std::to_string(nr) + "] " + db->fullPath(nr - 1);
            }
            break;
        }
        case Prompt::None: break;
    }
}

void Model::handlePromptKey(const Key& k) {
    const bool searching = prompt == Prompt::Search;
    auto cancelPrompt = [&] {
        if (searching) {
            stopLive();
            if (liveShown) restoreView();
            saved.rows.clear();
        }
        prompt = Prompt::None;
        input.clear();
    };
    switch (k.type) {
        case KeyType::Enter: submitPrompt(); break;
        case KeyType::Escape: cancelPrompt(); break;
        case KeyType::Backspace: popCodepoint(input); if (searching) onSearchInputChanged(); break;
        case KeyType::Char:
            if (k.cp == 21) { input.clear(); if (searching) onSearchInputChanged(); }  // Ctrl-U
            else if (k.cp == 3) cancelPrompt();
            else if (k.cp >= 32) { appendUtf8(input, k.cp); if (searching) onSearchInputChanged(); }
            break;
        // The live results can be browsed while typing.
        case KeyType::Up: if (searching) move(-1); break;
        case KeyType::Down: if (searching) move(1); break;
        case KeyType::PageUp: if (searching) move(-std::max(1, pageRows - 1)); break;
        case KeyType::PageDown: if (searching) move(std::max(1, pageRows - 1)); break;
        case KeyType::Home: if (searching) move(-static_cast<long>(rows.size())); break;
        case KeyType::End: if (searching) move(static_cast<long>(rows.size())); break;
        default: break;
    }
}

void Model::handleKey(const Key& k) {
    if (job) {  // while a source is being added only cancelling is possible
        if (k.type == KeyType::Escape || (k.type == KeyType::Char && (k.cp == 'q' || k.cp == 'Q' || k.cp == 3))) cancelScan();
        return;
    }
    if (prompt != Prompt::None) { handlePromptKey(k); return; }
    if (helpVisible) { helpVisible = false; return; }
    status.clear();
    if (mode == Mode::Patterns && k.type == KeyType::Escape) { goUp(); return; }
    switch (k.type) {
        case KeyType::Up: move(-1); break;
        case KeyType::Down: move(1); break;
        case KeyType::PageUp: move(-std::max(1, pageRows - 1)); break;
        case KeyType::PageDown: move(std::max(1, pageRows - 1)); break;
        case KeyType::Home: move(-static_cast<long>(rows.size())); break;
        case KeyType::End: move(static_cast<long>(rows.size())); break;
        case KeyType::Enter:
        case KeyType::Right: activate(); break;
        case KeyType::Left:
        case KeyType::Backspace: goUp(); break;
        case KeyType::Escape: leaveResults(); break;
        case KeyType::Char:
            switch (k.cp) {
                case 'q': case 'Q': case 3: quit = true; break;
                case 'e': if (mode == Mode::Patterns) activate(); break;
                case 'P': if (mode != Mode::Patterns) openPatterns(); break;
                default: break;
            }
            if (mode == Mode::Patterns) break;  // the keys below only make sense for the entry list
            switch (k.cp) {
                case '/': prompt = Prompt::Search; input.clear(); saveView(); liveShown = false; break;
                case 'g': prompt = Prompt::Goto; input.clear(); break;
                case 'a': prompt = Prompt::AddDir; input.clear(); break;
                case 'c': cycleCharset(); break;
                case 'f':  // toggle: search only below the folder being shown
                    if (scopeRecord != kNoEntry) scopeRecord = kNoEntry;
                    else if (folder != kNoEntry) scopeRecord = folder;
                    status = scopeRecord != kNoEntry ? "Search scope: below " + db->fullPath(scopeRecord) : std::string("Search scope: whole database");
                    break;
                case 'n': prompt = Prompt::SearchIn; input = scopeRecord == kNoEntry ? "" : std::to_string(db->number(scopeRecord)); break;
                case 'i': includeChildren = !includeChildren; status = includeChildren ? "Matching folders list their contents" : "Only matching entries are listed"; break;
                case 'w': contains = !contains; status = contains ? "Contains: * is added at the front and back of the search text where missing" : "Search text is used exactly as typed (whole name must match, like the original program)"; break;
                case 's': caseSensitive = !caseSensitive; status = caseSensitive ? "Case-sensitive search" : "Case-insensitive search"; break;
                case 'p': showFullPath = !showFullPath; break;
                case 'j': move(1); break;
                case 'k': move(-1); break;
                case '?': case 'h': helpVisible = true; break;
                default: break;
            }
            break;
        default: break;
    }
}

// --------------------------------------------------------------- rendering

namespace {

std::string sizeColumn(const Database& db, uint32_t i) {
    if (db.isDir(i)) return std::to_string(db.childCount(i)) + " items";
    return humanSize(db.fileSize(i));
}

std::vector<std::string> helpLines() {
    return {
        "  Navigation",
        "    Up/Down  PgUp/PgDn  Home/End   move        Enter/Right  open folder",
        "    Left/Backspace  parent folder              Esc  leave search results",
        "  Search",
        "    /   search as you type (results appear behind the prompt, Up/Down browse them,",
        "        Enter = complete search, Esc = back). * any run, ? one char, the WHOLE name must match",
        "        (like the original: use *mp3* to find names containing mp3)",
        "    w   toggle contains: a * is added at the front and back where missing (a?c -> *a?c*)",
        "    f   toggle: search only below the folder being shown",
        "    n   search only below record number N (0 = everything); shown on the options line",
        "    i   toggle: a matching folder also lists its contents",
        "    s   toggle: case-sensitive search (default: upper/lower case are the same)",
        "    p   toggle: full path / name only in results",
        "    g   go to record number",
        "  Database",
        "    a   add a source: scan a directory into this database (saved immediately)",
        "    c   cycle character set of stored names (Auto, 1251, 1252, Latin-1, UTF-8)",
        "    P   show / edit the 64 index patterns (changing one rebuilds the index and saves)",
        "  q   quit        ?   this help (any key closes it)",
    };
}

}  // namespace

namespace {

// Progress screen shown while a ScanJob owns the database: reads nothing from it.
std::vector<std::string> renderScanning(const Model& m, size_t W, int height) {
    const ScanProgress& p = m.scanProgress;
    std::vector<std::string> body;
    char buf[160];
    body.push_back("");
    body.push_back("  Adding source: " + m.scanLabel);
    body.push_back("");
    body.push_back("  Reading:  " + p.dir);
    std::snprintf(buf, sizeof buf, "  Found %zu entries, added %zu to the database   %.1f s   %.0f entries/s",
                  p.found, p.added, p.seconds, p.seconds > 0 ? static_cast<double>(p.added) / p.seconds : 0.0);
    body.push_back(buf);
    if (!p.note.empty()) body.push_back("  " + p.note);
    std::vector<std::string> out;
    out.push_back(std::string(kInverse) + fit(" FPM2 | " + std::filesystem::path(m.dbPath).filename().string() + " | adding a source", W) + kReset);
    for (int i = 1; i < height - 1; ++i) {
        size_t k = static_cast<size_t>(i - 1);
        out.push_back(fit(k < body.size() ? body[k] : "", W, k == 3));
    }
    out.push_back(std::string(kInverse) + fit(m.status.empty() ? "Esc = cancel (nothing is added)" : m.status, W) + kReset);
    return out;
}

}  // namespace

std::vector<std::string> renderFrame(Model& m, int width, int height) {
    width = std::max(width, 20);
    height = std::max(height, 6);
    const size_t W = static_cast<size_t>(width);
    if (m.scanning()) return renderScanning(m, W, height);
    const Database& db = *m.db;
    m.pageRows = height - 5;
    m.scrollIntoView();

    std::vector<std::string> out;
    std::string file = std::filesystem::path(db.path()).filename().string();
    std::string head = " FPM2 engine v" + std::to_string(Database::kEngineVersion) + " | " + file + " | file v" + std::to_string(db.formatVersion()) + " | " +
                       std::to_string(db.liveCount()) + " records | " + db.charsetSummary();
    out.push_back(std::string(kInverse) + fit(head, W) + kReset);

    std::string loc;
    if (m.mode == Model::Mode::Results && m.liveShown && m.prompt == Model::Prompt::Search) {
        loc = "Search \"" + m.input + "\": " + m.liveLine;
    } else if (m.mode == Model::Mode::Results) {
        char ms[32];
        std::snprintf(ms, sizeof ms, "%.1f", m.lastSearchMs);
        loc = "Search \"" + m.query + "\": " + std::to_string(m.lastHits) + " hits in " + ms + " ms, prehits: " + std::to_string(m.lastPrehits) + "  Esc = back";
    } else if (m.mode == Model::Mode::Patterns) {
        loc = "Index patterns (the original program's search index)  Enter/e = edit, Esc = back";
    } else {
        loc = "Location: " + (m.folder == kNoEntry ? std::string("(all media)") : db.fullPath(m.folder));
    }
    out.push_back(fit(loc, W, m.mode == Model::Mode::Browse));

    const size_t listRows = static_cast<size_t>(m.pageRows);
    if (m.helpVisible) {
        std::vector<std::string> help = helpLines();
        for (size_t r = 0; r < listRows; ++r) out.push_back(fit(r < help.size() ? help[r] : "", W));
    } else {
        const size_t sizeW = 11;
        for (size_t r = 0; r < listRows; ++r) {
            size_t idx = m.top + r;
            if (idx >= m.rows.size()) {
                out.push_back(fit(r == 0 && m.rows.empty() ? (m.mode == Model::Mode::Results ? "  (no matches)" : "  (empty - press 'a' to add a source)") : "", W));
                continue;
            }
            uint32_t e = m.rows[idx];
            if (m.mode == Model::Mode::Patterns) {
                std::string line = " [" + padLeft(std::to_string(e), 2) + "]  " + fit(db.pattern(e), 28) + padLeft(std::to_string(m.patternHits[idx]) + " records", 16);
                if (e == Database::kPatternCount - 1) line += "  (fixed)";
                line = fit(line, W);
                out.push_back(idx == m.cursor ? std::string(kInverse) + line + kReset : line);
                continue;
            }
            std::string num = padLeft(std::to_string(db.number(e)), 7);
            bool full = m.mode == Model::Mode::Results && m.showFullPath;
            std::string name = full ? db.fullPath(e) : db.name(e);
            if (db.isDir(e) && !full) name += "/";
            size_t nameW = W > 12 + sizeW ? W - 12 - sizeW : 8;
            std::string line = " " + num + "  " + fit(name, nameW, full) + " " + padLeft(sizeColumn(db, e), sizeW);
            line = fit(line, W);
            if (idx == m.cursor) out.push_back(std::string(kInverse) + line + kReset);
            else if (db.isDir(e)) out.push_back(std::string(kDirStyle) + line + kReset);
            else out.push_back(line);
        }
    }

    // Option line: the same switches as the original's checkboxes.
    auto box = [](bool on, const char* label, const char* key) { return std::string(on ? "[x] " : "[ ] ") + label + " (" + key + ")  "; };
    std::string opts = " ";
    if (m.mode != Model::Mode::Patterns) {
        opts += box(m.showFullPath, "full path", "p") + box(m.includeChildren, "children", "i") + box(m.contains, "contains", "w") + box(m.caseSensitive, "case", "s");
        opts += "search in: " + (m.scopeRecord == kNoEntry ? std::string("all") : "[" + std::to_string(db.number(m.scopeRecord)) + "] " + db.name(m.scopeRecord)) + " (n/f)";
    }
    out.push_back(std::string(kDimStyle) + fit(opts, W) + kReset);

    std::string detail;
    if (m.mode == Model::Mode::Patterns) {
        if (uint32_t sel = m.selected(); sel != kNoEntry)
            detail = "Pattern " + std::to_string(sel) + " matches " + std::to_string(m.patternHits[m.cursor]) + " of " + std::to_string(db.liveCount()) + " records";
    } else if (uint32_t sel = m.selected(); sel != kNoEntry) {
        detail = "[" + std::to_string(db.number(sel)) + "] " + db.fullPath(sel);
        if (db.isDir(sel)) detail += "  -  " + std::to_string(db.childCount(sel)) + " items, " + humanSize(db.subtreeBytes(sel));
        else detail += "  -  " + std::to_string(db.fileSize(sel)) + " bytes";
    }
    out.push_back(std::string(kDimStyle) + fit(detail, W, true) + kReset);

    std::string foot;
    switch (m.prompt) {
        case Model::Prompt::Search: foot = "Search: " + m.input + "_" + (m.liveActive() ? "   ..." : ""); break;
        case Model::Prompt::Goto: foot = "Go to record #: " + m.input + "_"; break;
        case Model::Prompt::AddDir: foot = "Add source - directory to scan: " + m.input + "_"; break;
        case Model::Prompt::AddLabel: foot = "Medium label (empty = folder name): " + m.input + "_"; break;
        case Model::Prompt::SearchIn: foot = "Search in record # (0 = everything): " + m.input + "_"; break;
        case Model::Prompt::EditPattern: foot = "Pattern " + std::to_string(m.editIndex) + " (* any run, ? one char): " + m.input + "_"; break;
        case Model::Prompt::None:
            foot = !m.status.empty() ? m.status
                 : m.mode == Model::Mode::Patterns ? std::string("Enter/e edit pattern  Esc back  q quit")
                 : "/ search  Enter open  Bksp up  a add source  P patterns  c charset  ? help  q quit";
    }
    out.push_back(std::string(m.prompt != Model::Prompt::None ? kInverse : "") + fit(foot, W, m.prompt != Model::Prompt::None) + kReset);
    return out;
}

void runTui(Database& db, const std::string& dbPath) {
    Terminal term;
    Model m;
    m.db = &db;
    m.dbPath = dbPath;
    m.openFolder(kNoEntry);

    auto draw = [&] {
        int rows, cols;
        term.size(rows, cols);
        std::vector<std::string> lines = renderFrame(m, cols, rows);
        std::string frame;
        for (size_t i = 0; i < lines.size() && static_cast<int>(i) < rows; ++i)
            frame += "\x1b[" + std::to_string(i + 1) + ";1H" + lines[i];
        term.write(frame);
    };

    int lastRows = 0, lastCols = 0;
    draw();
    while (!m.quit) {
        // Waiting for a key doubles as the refresh timer: a running scan is redrawn about
        // every 200 ms, independent of how fast the scan itself goes.
        Key k = term.readKey(m.liveActive() ? 25 : 200);
        int rows, cols;
        term.size(rows, cols);
        bool resized = rows != lastRows || cols != lastCols;
        lastRows = rows;
        lastCols = cols;
        bool wasScanning = m.scanning();
        if (k.type != KeyType::None) m.handleKey(k);
        bool changed = m.poll();
        if (k.type == KeyType::None && !resized && !wasScanning && !changed) continue;
        draw();
    }
}

}  // namespace fpm
