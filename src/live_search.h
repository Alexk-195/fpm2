// @file_purpose Declares LiveSearch, a background worker that runs the newest search request and drops outdated ones (search while typing).
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

#include "fpm_db.h"

namespace fpm {

// Runs searches on its own thread so the UI never waits for one. Latest request wins: a new
// submit() cancels the running search (cooperatively, between blocks) and replaces any queued
// one. The Database is only read; whoever wants to change it must call cancelAndWait() first.
class LiveSearch {
public:
    explicit LiveSearch(const Database& db);
    ~LiveSearch();
    LiveSearch(const LiveSearch&) = delete;
    LiveSearch& operator=(const LiveSearch&) = delete;

    // Returns the generation number of this request. `opt.cancel` is set by the worker.
    uint64_t submit(SearchOptions opt);
    // Cancels the running search, drops a queued one and returns when the worker is idle and
    // no longer touches the database. Results of cancelled requests are discarded.
    void cancelAndWait();
    bool busy() const;  // a search is queued or running

    struct Update {
        uint64_t generation = 0;
        SearchResult result;
    };
    // Takes the result of the newest finished request, if there is one that was not taken yet.
    bool take(Update& out);

private:
    void loop();

    const Database& db_;
    mutable std::mutex mu_;
    std::condition_variable wake_, idle_;
    std::optional<std::pair<uint64_t, SearchOptions>> pending_;
    std::optional<Update> done_;
    std::atomic<bool> cancel_{false};
    uint64_t generation_ = 0;
    bool running_ = false;
    bool quit_ = false;
    std::thread thread_;
};

}  // namespace fpm
