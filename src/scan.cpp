// @file_purpose Implements ScanJob: a file-walker thread feeding a bounded queue and a writer thread that appends to the database.
#include "scan.h"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace fpm {

namespace fs = std::filesystem;

namespace {

std::string utf8(const fs::path& p) {
    auto u = p.u8string();  // std::string in C++17, std::u8string in C++20
    return std::string(u.begin(), u.end());
}

// What the walker tells the writer, in depth-first order: the writer keeps the stack of open
// directories itself, so the walker never needs to know database indices.
struct Event {
    enum Kind : uint8_t { Enter, File, Leave } kind;
    uint64_t size;
    std::string name;
};
using Batch = std::vector<Event>;
constexpr size_t kBatchEvents = 512;

// Bounded queue of batches: the walker blocks when the writer falls behind (limits memory).
class BatchQueue {
public:
    bool push(Batch&& b) {
        std::unique_lock<std::mutex> l(m_);
        notFull_.wait(l, [&] { return q_.size() < kMaxBatches || closed_; });
        if (closed_) return false;
        q_.push_back(std::move(b));
        notEmpty_.notify_one();
        return true;
    }
    bool pop(Batch& out) {  // false once closed and drained
        std::unique_lock<std::mutex> l(m_);
        notEmpty_.wait(l, [&] { return !q_.empty() || closed_; });
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        notFull_.notify_one();
        return true;
    }
    void close() {
        std::lock_guard<std::mutex> l(m_);
        closed_ = true;
        notFull_.notify_all();
        notEmpty_.notify_all();
    }

private:
    static constexpr size_t kMaxBatches = 32;
    std::mutex m_;
    std::condition_variable notFull_, notEmpty_;
    std::deque<Batch> q_;
    bool closed_ = false;
};

}  // namespace

ScanJob::ScanJob(Database& db, const std::string& dir, ScanOptions opt) : db_(db), opt_(std::move(opt)) {
    std::error_code ec;
    fs::path root = fs::absolute(fs::u8path(dir), ec);
    if (ec || !fs::is_directory(root, ec)) throw std::runtime_error("Not a directory: " + dir);
    root_ = utf8(root);
    label_ = opt_.label;
    if (label_.empty()) {
        fs::path leaf = root.lexically_normal();
        if (leaf.filename().empty()) leaf = leaf.parent_path();
        label_ = utf8(leaf.filename());
        if (label_.empty()) label_ = utf8(root.root_name()) + "/";
    }
    first_ = static_cast<uint32_t>(db_.size());
    start_ = std::chrono::steady_clock::now();
    dir_ = root_;
    thread_ = std::thread([this] { run(); });
}

ScanJob::~ScanJob() {
    cancel();
    if (thread_.joinable()) thread_.join();
}

void ScanJob::cancel() {
    cancel_ = true;
    std::lock_guard<std::mutex> l(mu_);
    if (activeQueue_) static_cast<BatchQueue*>(activeQueue_)->close();  // wake a blocked walker
}

bool ScanJob::waitFor(std::chrono::milliseconds d) const {
    std::unique_lock<std::mutex> l(doneMu_);
    return doneCv_.wait_for(l, d, [&] { return finished_.load(); });
}

ScanProgress ScanJob::progress() const {
    ScanProgress p;
    p.found = found_;
    p.added = added_;
    {
        std::lock_guard<std::mutex> l(mu_);
        p.dir = dir_;
        p.note = note_;
    }
    p.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    return p;
}

ScanResult ScanJob::wait() {
    if (thread_.joinable()) thread_.join();
    if (error_) std::rethrow_exception(error_);
    return result_;
}

void ScanJob::run() {
    try {
        // Walker thread: reads directories and file sizes, emits events.
        auto pass = [&](Charset cs) {
            db_.setWriteCharset(cs);
            added_ = 0;
            found_ = 0;
            lossy_ = 0;
            BatchQueue queue;
            {
                std::lock_guard<std::mutex> l(mu_);
                activeQueue_ = &queue;
            }
            if (cancel_) queue.close();

            std::thread walker([&] {
                Batch batch;
                auto emit = [&](Event::Kind k, uint64_t size, std::string name) {
                    batch.push_back({k, size, std::move(name)});
                    ++found_;
                    if (batch.size() >= kBatchEvents) {
                        Batch full;
                        full.swap(batch);
                        return queue.push(std::move(full));
                    }
                    return !cancel_.load();
                };
                // returns false when the scan was cancelled
                std::function<bool(const fs::path&)> walk = [&](const fs::path& dir) {
                    std::error_code ec;
                    struct Item { std::string name; fs::directory_entry e; };
                    std::vector<Item> items;
                    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
                         !ec && it != end; it.increment(ec))
                        items.push_back({utf8(it->path().filename()), *it});
                    if (ec) ++unreadable_;
                    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
                    for (Item& item : items) {
                        if (cancel_) return false;
                        const fs::directory_entry& e = item.e;
                        std::string name = std::move(item.name);
                        if (opt_.skipHidden && !name.empty() && name[0] == '.') continue;
                        std::error_code se;
                        // The entry type comes from the directory listing for free; every extra
                        // stat() per file is measurable on large trees, so ask for as little as possible.
                        // Symlinks are recorded as plain files: following them could loop forever.
                        const bool link = e.is_symlink(se);
                        if (!link && e.is_directory(se)) {
                            {
                                std::lock_guard<std::mutex> l(mu_);
                                dir_ = utf8(e.path());
                            }
                            if (!emit(Event::Enter, 0, std::move(name))) return false;
                            if (!walk(e.path())) return false;
                            if (!emit(Event::Leave, 0, {})) return false;
                        } else {
                            uintmax_t sz = 0;
                            if (link || e.is_regular_file(se)) {
                                sz = link ? fs::file_size(e.path(), se) : e.file_size(se);  // a link: size of its target
                                if (se) sz = 0;
                            }
                            if (!emit(Event::File, sz, std::move(name))) return false;
                        }
                    }
                    return true;
                };
                if (emit(Event::Enter, 0, label_) && walk(fs::u8path(root_)) && !batch.empty()) queue.push(std::move(batch));
                queue.close();
            });

            // Writer (this thread): appends to the database in the order received.
            std::vector<uint32_t> open;  // indices of the currently open directories
            Batch b;
            size_t lossy = 0;
            try {
                while (!cancel_ && queue.pop(b)) {
                    for (Event& ev : b) {
                        if (ev.kind == Event::Leave) {
                            open.pop_back();
                            continue;
                        }
                        uint32_t parent = open.empty() ? kNoEntry : open.back();
                        uint32_t idx = db_.addEntry(ev.name, ev.size, parent, &lossy);
                        if (ev.kind == Event::Enter) open.push_back(idx);
                        ++added_;
                    }
                    lossy_ = lossy;
                }
            } catch (...) {
                queue.close();  // never leave the walker blocked on a full queue
                walker.join();
                throw;
            }
            lossy_ = lossy;
            queue.close();  // unblocks the walker if we stopped early
            walker.join();
            {
                std::lock_guard<std::mutex> l(mu_);
                activeQueue_ = nullptr;
            }
        };

        const bool explicitCs = opt_.charset && *opt_.charset != Charset::Auto;
        Charset want = explicitCs ? *opt_.charset : db_.preferredWriteCharset();
        pass(want);
        result_.storedAs = want;
        // Not asked for a specific code page: never silently lose characters. Redo the medium
        // as UTF-8 (the scan is cheap compared to losing the names).
        if (!explicitCs && lossy_ > 0 && want != Charset::Utf8 && !cancel_) {
            {
                std::lock_guard<std::mutex> l(mu_);
                note_ = "Names do not fit the old code page, redoing as UTF-8...";
            }
            db_.removeFrom(first_);
            pass(Charset::Utf8);
            result_.storedAs = Charset::Utf8;
            result_.fellBackToUtf8 = true;
            lossy_ = 0;
        }
        result_.added = added_;
        result_.unreadable = unreadable_;
        result_.lossy = lossy_;
        result_.aborted = cancel_;
        if (cancel_ && opt_.discardOnCancel && db_.size() > first_) {
            db_.removeFrom(first_);
            result_.added = 0;
        } else if (!opt_.saveTo.empty() && !(cancel_ && opt_.discardOnCancel)) {
            {
                std::lock_guard<std::mutex> l(mu_);
                note_ = "Saving database...";
            }
            db_.save(opt_.saveTo);
        }
    } catch (...) {
        error_ = std::current_exception();
    }
    {
        std::lock_guard<std::mutex> l(doneMu_);
        finished_ = true;
    }
    doneCv_.notify_all();
}

ScanResult scanDirectory(Database& db, const std::string& dir, const ScanOptions& opt) {
    ScanJob job(db, dir, opt);
    if (opt.progress && !opt.progress(0, dir)) job.cancel();
    while (!job.waitFor(std::chrono::milliseconds(100))) {
        if (opt.progress) {
            ScanProgress p = job.progress();
            if (!opt.progress(p.added, p.dir)) job.cancel();
        }
    }
    if (opt.progress) {
        ScanProgress p = job.progress();
        opt.progress(p.added, p.dir);
    }
    return job.wait();
}

}  // namespace fpm
