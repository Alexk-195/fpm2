// @file_purpose Declares scanDirectory, which adds a directory tree from disk to a database as a new medium.
#pragma once
#include <cstddef>
#include <functional>
#include <optional>
#include <string>

#include "fpm_db.h"

namespace fpm {

struct ScanOptions {
    std::string label;          // medium name; empty = last component of the directory
    bool skipHidden = false;    // skip entries whose name starts with '.'
    // Code page to store the names in. Unset = keep the database readable by the original
    // program (its legacy code page) and fall back to UTF-8 if names would not fit.
    std::optional<Charset> charset;
    // Called periodically with the number of records added so far and the directory being read.
    // Return false to abort the scan (already added records stay).
    std::function<bool(size_t added, const std::string& dir)> progress;
};

struct ScanResult {
    size_t added = 0;        // records added, including the medium record
    size_t unreadable = 0;   // directories that could not be listed
    size_t lossy = 0;        // characters that did not fit the database code page
    bool aborted = false;
    Charset storedAs = Charset::Utf8;  // code page the new medium was written in
    bool fellBackToUtf8 = false;       // legacy code page was tried first but names did not fit
};

// Throws std::runtime_error if `dir` is not a readable directory.
ScanResult scanDirectory(Database& db, const std::string& dir, const ScanOptions& opt);

}  // namespace fpm
