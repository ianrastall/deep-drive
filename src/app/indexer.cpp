#include "indexer.h"
#include "details.h"
#include "jobs.h"
#include "paths.h"
#include "text.h"

static const wchar_t k_helper_arg[] = L"--internal-elevated-index";

// What the helper writes to a small file for the window to read.
struct ProgressPacket {
    uint32_t magic;
    int32_t  phase;
    uint64_t files, folders, queued;
    uint32_t job;                              // of those the helper was given
    uint32_t failed;                           // one bit per job before it
};
static const uint32_t k_packet_magic = 0x46444252u;

static const DWORD k_share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

static bool is_ntfs_drive(const std::wstring &path) {
    if (path.size() != 3 || path[1] != L':') return false;
    wchar_t fs[32] = L"";
    return GetVolumeInformationW(path.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, 32) && wcscmp(fs, L"NTFS") == 0;
}

static bool can_read_volume(const std::wstring &drive) {
    std::wstring dev = L"\\\\.\\" + drive.substr(0, 2);
    return static_cast<bool>(Handle(CreateFileW(dev.c_str(), GENERIC_READ, k_share_all, nullptr, OPEN_EXISTING, 0, nullptr)));
}

bool Indexer::start(HWND hwnd, UINT progress_msg, UINT done_msg, std::vector<IndexJob> jobs) {
    if (running() || jobs.empty()) return false;
    hwnd_ = hwnd;
    progress_msg_ = progress_msg;
    done_msg_ = done_msg;
    jobs_ = std::move(jobs);
    left_ = jobs_.size();
    now_ = 0;
    cancel_ = false;
    progress_ = IndexProgress();
    progress_.target = jobs_[0].target;
    started_ = job_started_ = fdb_now_us();
    thread_ = Handle(CreateThread(nullptr, 0, thread_main, this, 0, nullptr));
    return running();
}

void Indexer::cancel_and_wait(DWORD ms) {
    if (!running()) return;
    cancel_ = true;
    WaitForSingleObject(thread_.get(), ms);
}

IndexProgress Indexer::progress() {
    Lock l(lock_);
    return progress_;
}

void Indexer::set_progress(const IndexProgress &p) {
    {
        Lock l(lock_);
        progress_ = p;
    }
    PostMessageW(hwnd_, progress_msg_, 0, 0);
}

fdb_bool Indexer::on_progress(fdb_build_phase_t phase, fdb_u64 files, fdb_u64 folders, fdb_u64 queued,
                              const char *, void *self) {
    auto *ix = static_cast<Indexer *>(self);
    if (ix->cancel_) return FDB_FALSE;
    ix->set_progress({phase, files, folders, queued, ix->jobs_[ix->now_].target});
    return FDB_TRUE;
}

DWORD WINAPI Indexer::thread_main(void *self) {
    static_cast<Indexer *>(self)->run();
    return 0;
}

void Indexer::done(size_t job, fdb_status_t status, std::wstring message) {
    auto r = std::make_unique<IndexResult>();
    const fdb_u64 now = fdb_now_us();
    r->target = jobs_[job].target;
    r->left = --left_;
    r->status = status;
    r->message = std::move(message);
    r->seconds = static_cast<double>(now - job_started_) / 1e6;
    job_started_ = now;
    post_result(hwnd_, done_msg_, 0, std::move(r));
}

void Indexer::run() {
    std::vector<size_t> fast, here;
    for (size_t i = 0; i < jobs_.size(); ++i) {
        (is_ntfs_drive(jobs_[i].target) && !can_read_volume(jobs_[i].target) ? fast : here).push_back(i);
    }
    if (!fast.empty() && !run_elevated(fast)) {
        int answer = MessageBoxW(hwnd_,
            L"Fast drive indexing reads the NTFS Master File Table, which needs administrator permission.\n\n"
            L"Would you like to run a normal folder-by-folder scan instead?\n"
            L"(On large mechanical hard drives this takes much longer.)",
            L"Deep Drive", MB_YESNO | MB_ICONQUESTION);
        if (answer == IDYES) here.insert(here.begin(), fast.begin(), fast.end());
        else for (size_t i : fast) done(i, FDB_ERR_CANCELLED, {});
        job_started_ = fdb_now_us();
    }
    for (size_t i : here) run_here(i);
}

void Indexer::run_here(size_t job) {
    if (cancel_) return done(job, FDB_ERR_CANCELLED, {});
    now_ = job;
    const std::string root = to_utf8(jobs_[job].target), out = to_utf8(jobs_[job].out_file);
    const char *roots[1] = {root.c_str()};
    fdb_build_opts_t opts = {};
    opts.on_progress = on_progress;
    opts.progress_data = this;
    char err[512] = "";
    const fdb_status_t st = fdb_build(out.c_str(), roots, 1, &opts, nullptr, err, sizeof(err));
    done(job, st, st == FDB_OK ? std::wstring() : to_wide(err[0] ? err : fdb_status_str(st)));
}

bool Indexer::run_elevated(const std::vector<size_t> &jobs) {
    wchar_t temp[MAX_PATH + 1] = L"";
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    GetTempPathW(MAX_PATH + 1, temp);
    // A name that nobody can guess, and so prepare
    GUID made_up = {};
    wchar_t name[40] = L"";
    if (FAILED(CoCreateGuid(&made_up)) || !StringFromGUID2(made_up, name, 40)) return false;
    const std::wstring base = std::wstring(temp) + L"fdb_prog_" + name;
    const std::wstring progress_file = base + L".bin", cancel_file = base + L".cancel";
    DeleteFileW(progress_file.c_str());
    DeleteFileW(cancel_file.c_str());
    std::wstring args = k_helper_arg + quoted_arg(progress_file) + quoted_arg(cancel_file);
    for (size_t i : jobs) args += quoted_arg(jobs_[i].out_file) + quoted_arg(jobs_[i].target);

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;
    job_started_ = fdb_now_us();               // answering the question took no part of it

    size_t told = 0;
    auto tell = [&](size_t until, uint32_t failed) {
        for (; told < until && told < jobs.size(); ++told) {
            const bool bad = failed >> told & 1;
            done(jobs[told], !bad ? FDB_OK : cancel_ ? FDB_ERR_CANCELLED : FDB_ERR_IO, bad ? L"The administrator scan failed." : L"");
        }
    };
    Handle process(sei.hProcess);
    while (WaitForSingleObject(process.get(), 100) == WAIT_TIMEOUT) {
        if (cancel_) Handle(CreateFileW(cancel_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr));
        Handle f(CreateFileW(progress_file.c_str(), GENERIC_READ, k_share_all, nullptr, OPEN_EXISTING, 0, nullptr));
        ProgressPacket p;
        DWORD got = 0;
        if (f && ReadFile(f.get(), &p, sizeof(p), &got, nullptr) && got == sizeof(p) && p.magic == k_packet_magic && p.job < jobs.size()) {
            tell(p.job, p.failed);
            set_progress({static_cast<fdb_build_phase_t>(p.phase), p.files, p.folders, p.queued, jobs_[jobs[p.job]].target});
        }
    }
    DWORD code = ~0u;                          // one bit for each job that failed
    GetExitCodeProcess(process.get(), &code);
    DeleteFileW(progress_file.c_str());
    DeleteFileW(cancel_file.c_str());
    tell(jobs.size(), code);
    return true;
}

// ---- The helper process ----------------------------------------------------

struct HelperState { const wchar_t *progress, *cancel; uint32_t job, failed; };

static bool helper_cancelled(const HelperState &h) { return GetFileAttributesW(h.cancel) != INVALID_FILE_ATTRIBUTES; }

static fdb_bool on_helper_progress(fdb_build_phase_t phase, fdb_u64 files, fdb_u64 folders, fdb_u64 queued,
                                   const char *, void *ctx) {
    auto *s = static_cast<HelperState *>(ctx);
    if (helper_cancelled(*s)) return FDB_FALSE;
    ProgressPacket p = {k_packet_magic, static_cast<int32_t>(phase), files, folders, queued, s->job, s->failed};
    // This runs as administrator: it writes only to a file of its own, never through a link to another one.
    Handle h(CreateFileW(s->progress, GENERIC_WRITE | FILE_READ_ATTRIBUTES, k_share_all, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION is = {};
    const bool own = h && GetFileInformationByHandle(h.get(), &is) && is.nNumberOfLinks == 1 && !(is.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
    DWORD wrote;
    if (own) WriteFile(h.get(), &p, sizeof(p), &wrote, nullptr);
    return FDB_TRUE;
}

// Arguments: progress file, cancel file, then an index file and what to index, repeated.
bool run_index_helper(int argc, wchar_t **argv, int &exit_code) {
    if (argc < 6 || wcscmp(argv[1], k_helper_arg) != 0) return false;
    HelperState state = {argv[2], argv[3], 0, 0};
    for (int i = 4; i + 1 < argc && state.job < 32; i += 2, ++state.job) {
        const std::string out = to_utf8(argv[i]), root = to_utf8(argv[i + 1]);
        const char *roots[1] = {root.c_str()};
        fdb_build_opts_t opts = {};
        opts.on_progress = on_helper_progress;
        opts.progress_data = &state;
        if (helper_cancelled(state) || fdb_build(out.c_str(), roots, 1, &opts, nullptr, nullptr, 0) != FDB_OK) state.failed |= 1u << state.job;
    }
    exit_code = static_cast<int>(state.failed);
    return true;
}
