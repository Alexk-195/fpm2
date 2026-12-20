// @file_purpose Declares the text UI model (state and key handling) and the frame renderer.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <chrono>

#include "fpm_db.h"
#include "live_search.h"
#include "scan.h"
#include "term.h"

namespace fpm {

struct Model {
    enum class Mode { Browse, Results, Patterns };
    enum class Prompt { None, Search, Goto, AddDir, AddLabel, EditPattern, SearchIn };

    Database* db = nullptr;
    Mode mode = Mode::Browse;
    uint32_t folder = kNoEntry;  // folder shown in Browse mode (kNoEntry = list of media)
    std::vector<uint32_t> rows;  // entries shown in the list
    size_t cursor = 0;
    size_t top = 0;
    int pageRows = 10;           // visible list rows, set by the renderer
    bool showFullPath = true;    // in search results
    uint32_t scopeRecord = kNoEntry;  // "Search in [xxx]": only below this record (kNoEntry = everything)
    bool includeChildren = false;
    bool caseSensitive = false;  // s toggles
    bool contains = false;  // like the original, "word" means the exact name; toggle with w
    bool helpVisible = false;
    size_t charsetChoice = 0;    // position in the charset cycle (0 = auto-detect)
    bool quit = false;
    std::string query;           // last search
    std::string status;
    double lastSearchMs = 0;
    size_t lastHits = 0;
    size_t lastPrehits = 0;      // records the index prefilter let through

    Prompt prompt = Prompt::None;
    std::string input;
    size_t editIndex = 0;        // pattern being edited
    std::vector<size_t> patternHits;  // records matching each pattern (Patterns mode)
    std::string pendingDir;      // directory typed in the AddDir prompt
    std::string dbPath;          // where additions are saved

    void openFolder(uint32_t f, uint32_t select = kNoEntry);
    void runSearch(const std::string& pattern);
    void leaveResults();
    void openPatterns();
    void editPattern(const std::string& text);
    void scrollIntoView();
    void goUp();
    void activate();             // Enter
    void gotoRecord(uint32_t nr);
    void cycleCharset();
    void move(long delta);
    void handleKey(const Key& k);
    void addSource(const std::string& dir, const std::string& label);
    // A source being added runs in a background ScanJob. While it runs the UI never touches the
    // database (the writer thread owns it); it only shows the progress snapshot taken by poll().
    std::unique_ptr<ScanJob> job;
    ScanProgress scanProgress;
    std::string scanLabel;       // what is being added, for the progress screen
    bool scanning() const { return job != nullptr; }
    bool poll();                 // call regularly: scan progress, live search; true if the screen changed
    void cancelScan();

    // Search while typing. The text in the search prompt is searched on a background thread
    // (after a short debounce on big databases); the list behind the prompt shows the result.
    // A live search stops after liveBudgetMs and then shows what it has so far; Enter runs the
    // complete search. Esc or an empty prompt brings back the list that was shown before.
    double liveBudgetMs = 100;
    size_t liveCap = 10000;      // hits shown by a live search; Enter shows all
    bool liveActive() const { return liveDirty || (live && live->busy()); }
    uint32_t selected() const { return cursor < rows.size() ? rows[cursor] : kNoEntry; }

private:
    struct SavedView {
        Mode mode = Mode::Browse;
        uint32_t folder = kNoEntry;
        std::vector<uint32_t> rows;
        size_t cursor = 0, top = 0;
        std::string query;
        size_t lastHits = 0, lastPrehits = 0;
        double lastSearchMs = 0;
    };
    std::unique_ptr<LiveSearch> live;
    SavedView saved;
    uint64_t liveGen = 0;
    bool liveDirty = false;      // the prompt text changed and no request was sent yet (debounce)
    bool liveShown = false;      // the list shows live results of the current prompt text
    std::string liveLine;
    std::chrono::steady_clock::time_point liveEdited;
    friend std::vector<std::string> renderFrame(Model& m, int width, int height);
    void saveView();
    void restoreView();
    void stopLive();
    void onSearchInputChanged();
    bool pollLive();
    void pollScan();
    void handlePromptKey(const Key& k);
    void submitPrompt();
};

// Renders one frame as `height` lines (each at most `width` columns, ANSI styled).
std::vector<std::string> renderFrame(Model& m, int width, int height);

// Runs the interactive UI until the user quits.
void runTui(Database& db, const std::string& dbPath);

std::string humanSize(uint64_t bytes);

}  // namespace fpm
