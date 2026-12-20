// @file_purpose Declares ScanJob, which adds a directory tree to a database from two threads (file walker + database writer), and a blocking scanDirectory wrapper.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "fpm_db.h"

namespace fpm {

struct ScanOptions {
    std::string label;          // medium name; empty = last component of the directory
    bool skipHidden = false;    // skip entries whose name starts with '.'
    // Code page to store the names in. Unset = keep the database readable by the original
    // program (its legacy code page) and fall back to UTF-8 if names would not fit.
    std::optional<Charset> charset;
    // Only used by the blocking scanDirectory(): called about every 100 ms with the number of
    // records added so far and the directory being read. Return false to abort the scan
    // (records already added stay unless discardOnCancel is set).
    std::function<bool(size_t added, const std::string& dir)> progress;
    std::string saveTo;         // if not empty, save the database here when the scan is done
    bool discardOnCancel = false;  // a cancelled scan removes the partial medium (and saves nothing)
};

struct ScanResult {
    size_t added = 0;        // records added, including the medium record
    size_t unreadable = 0;   // directories that could not be listed
    size_t lossy = 0;        // characters that did not fit the database code page
    bool aborted = false;
    Charset storedAs = Charset::Utf8;  // code page the new medium was written in
    bool fellBackToUtf8 = false;       // legacy code page was tried first but names did not fit
};

struct ScanProgress {
    size_t found = 0;    // entries seen by the file walker
    size_t added = 0;    // entries already written to the database
    std::string dir;     // directory the walker is in
    std::string note;    // e.g. "Saving database..."
    double seconds = 0;
};

// A scan running in the background. One thread walks the file system and queues entries, a
// second one appends them to the database, so reading the disk and building the index overlap. The Database must not be used by anyone else until
// finished() is true. The destructor cancels the job and waits for its threads.
class ScanJob {
public:
    // Validates `dir` synchronously (throws std::runtime_error if it is not a directory),
    // then starts the threads.
    ScanJob(Database& db, const std::string& dir, ScanOptions opt);
    ~ScanJob();
    ScanJob(const ScanJob&) = delete;
    ScanJob& operator=(const ScanJob&) = delete;

    void cancel();
    bool finished() const { return finished_.load(); }
    bool waitFor(std::chrono::milliseconds d) const;  // true if the job has finished
    ScanProgress progress() const;                    // safe to call at any time from any thread
    uint32_t firstEntry() const { return first_; }    // index of the new medium (valid once started)
    // Waits for the end, joins the threads and returns the result; rethrows a failure that
    // happened in the background (e.g. a save error). Call at most once.
    ScanResult wait();

private:
    void run();

    Database& db_;
    ScanOptions opt_;
    std::string root_, label_;
    uint32_t first_ = 0;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> finished_{false};
    std::atomic<size_t> found_{0}, added_{0}, unreadable_{0}, lossy_{0};
    mutable std::mutex mu_;                    // guards dir_, note_, activeQueue_
    std::string dir_, note_;
    void* activeQueue_ = nullptr;              // BatchQueue*, set while a pass runs
    mutable std::mutex doneMu_;
    mutable std::condition_variable doneCv_;
    std::chrono::steady_clock::time_point start_;
    ScanResult result_;
    std::exception_ptr error_;
    std::thread thread_;
};

// Blocking convenience wrapper around ScanJob (used by the command line and tests).
ScanResult scanDirectory(Database& db, const std::string& dir, const ScanOptions& opt);

}  // namespace fpm
