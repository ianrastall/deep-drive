// Builds a search index in the background. Whole NTFS drives are read through a
// helper process that asks for administrator rights.
#pragma once
#include "base.h"

struct IndexProgress {
    fdb_build_phase_t phase = FDB_PHASE_CRAWL;
    uint64_t files = 0, folders = 0, queued = 0;
    std::wstring target;
};

struct IndexJob { std::wstring target, out_file; };

// One for each job, as soon as it is done.
struct IndexResult {
    std::wstring target;
    size_t       left = 0;                     // jobs still to do
    fdb_status_t status = FDB_ERR_CANCELLED;
    std::wstring message;
    double       seconds = 0;
};

class Indexer {
public:
    // Posts `progress_msg` as it goes and `done_msg` with an IndexResult for each job.
    // Asks for permission at most once.
    bool start(HWND hwnd, UINT progress_msg, UINT done_msg, std::vector<IndexJob> jobs);
    void cancel() { cancel_ = true; }
    void finished() { thread_.reset(); }       // after the last done_msg
    bool running() const { return static_cast<bool>(thread_); }
    void cancel_and_wait(DWORD ms);
    IndexProgress progress();
    double seconds() const { return static_cast<double>(fdb_now_us() - started_) / 1e6; }
private:
    static DWORD WINAPI thread_main(void *self);
    static fdb_bool on_progress(fdb_build_phase_t, fdb_u64, fdb_u64, fdb_u64, const char *, void *self);
    void run();
    void run_here(size_t job);
    bool run_elevated(const std::vector<size_t> &jobs);   // false if permission was refused
    void done(size_t job, fdb_status_t status, std::wstring message);
    void set_progress(const IndexProgress &p);

    HWND hwnd_ = nullptr;
    UINT progress_msg_ = 0, done_msg_ = 0;
    std::vector<IndexJob> jobs_;
    size_t left_ = 0, now_ = 0;
    fdb_u64 job_started_ = 0;
    Handle thread_;
    std::atomic<bool> cancel_{false};
    SRWLOCK lock_ = SRWLOCK_INIT;
    IndexProgress progress_;
    fdb_u64 started_ = 0;
};

// Runs the helper if that is what this process was started for.
bool run_index_helper(int argc, wchar_t **argv, int &exit_code);
