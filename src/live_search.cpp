// @file_purpose Implements LiveSearch: one worker thread, latest-request-wins, cooperative cancellation.
#include "live_search.h"

namespace fpm {

LiveSearch::LiveSearch(const Database& db) : db_(db), thread_([this] { loop(); }) {}

LiveSearch::~LiveSearch() {
    {
        std::lock_guard<std::mutex> l(mu_);
        quit_ = true;
        cancel_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

uint64_t LiveSearch::submit(SearchOptions opt) {
    std::lock_guard<std::mutex> l(mu_);
    pending_.emplace(++generation_, std::move(opt));
    cancel_ = true;  // stop the running search; the worker resets the flag when it takes the new one
    wake_.notify_one();
    return generation_;
}

void LiveSearch::cancelAndWait() {
    std::unique_lock<std::mutex> l(mu_);
    pending_.reset();
    done_.reset();
    ++generation_;  // anything still running is outdated
    cancel_ = true;
    idle_.wait(l, [&] { return !running_; });
    done_.reset();
}

bool LiveSearch::busy() const {
    std::lock_guard<std::mutex> l(mu_);
    return running_ || pending_.has_value();
}

bool LiveSearch::take(Update& out) {
    std::lock_guard<std::mutex> l(mu_);
    if (!done_) return false;
    out = std::move(*done_);
    done_.reset();
    return true;
}

void LiveSearch::loop() {
    std::unique_lock<std::mutex> l(mu_);
    for (;;) {
        wake_.wait(l, [&] { return quit_ || pending_.has_value(); });
        if (quit_) return;
        auto [gen, opt] = std::move(*pending_);
        pending_.reset();
        cancel_ = false;  // under the lock: a submit() after this point cancels this very search
        running_ = true;
        opt.cancel = &cancel_;
        l.unlock();
        SearchResult res = db_.search(opt);
        l.lock();
        running_ = false;
        if (gen == generation_) done_ = Update{gen, std::move(res)};  // otherwise outdated: drop it
        idle_.notify_all();
    }
}

}  // namespace fpm
