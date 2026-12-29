#include "catalog.h"
#include "jobs.h"
#include "journal.h"
#include "overlay.h"
#include "paths.h"
#include "text.h"

#include "fdb_format.h"

#include <algorithm>
#include <dbt.h>

static constexpr ULONGLONG k_minute = 60 * 1000;

// A new index file is made once this much is kept in memory instead.
#ifdef FDB_TEST_HOOKS
static constexpr uint32_t k_merge_added = 300;
#else
static constexpr uint32_t k_merge_added = 250000;
#endif

// ---- One drive -------------------------------------------------------------

class Follower : public std::enable_shared_from_this<Follower> {
public:
    Follower(HWND hwnd, UINT msg, uint64_t id, std::wstring file, bool writer, bool follow)
        : id(id), hwnd_(hwnd), msg_(msg), file_(std::move(file)), writer_(writer), follow_(follow),
          stop_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    void start() {
        auto *self = new std::shared_ptr<Follower>(shared_from_this());
        thread_ = Handle(CreateThread(nullptr, 0, thread_main, self, 0, nullptr));
        if (!thread_) delete self;
    }
    void stop(bool save = true) {
        save_ = save;
        stop_ = true;
        SetEvent(stop_event_.get());
    }
    bool wait(DWORD ms) { return !thread_ || WaitForSingleObject(thread_.get(), ms) == WAIT_OBJECT_0; }
    HANDLE volume() const { return volume_; }

    const uint64_t id;
private:
    static DWORD WINAPI thread_main(void *ctx) {
        std::unique_ptr<std::shared_ptr<Follower>> self(static_cast<std::shared_ptr<Follower> *>(ctx));
        SetErrorMode(SEM_FAILCRITICALERRORS);
        (*self)->run();
        return 0;
    }
    void run();
    bool connected() const;
    void follow_journal(FolderReader &reader);
    void follow_reports(FolderReader &reader);
    void publish();
    void settle(FolderReader &reader);
    void keep();                               // save, or merge into a new index file
    bool merge();
    bool pause(ULONGLONG ms) { return WaitForSingleObject(stop_event_.get(), static_cast<DWORD>(ms)) == WAIT_TIMEOUT; }
    std::wstring changes_file() const { return file_.substr(0, file_.size() - 4) + L".changes"; }
    static fdb_bool on_merge(fdb_build_phase_t, fdb_u64, fdb_u64, fdb_u64, const char *, void *self) {
        return static_cast<Follower *>(self)->stop_ ? FDB_FALSE : FDB_TRUE;
    }

    HWND hwnd_;
    UINT msg_;
    std::wstring file_, root_;
    bool writer_, follow_;
    Handle stop_event_, thread_;
    std::atomic<bool> stop_{false}, save_{true};
    std::atomic<HANDLE> volume_{nullptr};

    IndexPtr base_;
    std::unique_ptr<Overlay> over_;
    IndexState state_ = IndexState::CATCHING_UP, told_ = IndexState::AS_MADE;
    bool unsaved_ = false;
    ULONGLONG saved_at_ = 0, published_at_ = 0, merge_after_ = 0;
};

void Follower::publish() {
    const bool changed = over_ && over_->take_changed();
    if (!changed && told_ == state_ && published_at_) return;
    unsaved_ = unsaved_ || changed;
    auto u = std::make_unique<DriveUpdate>();
    u->follower = id;
    u->drive.root = root_;
    u->drive.base = base_;
    u->drive.state = told_ = state_;
    u->drive.count = over_ ? over_->count() : base_->info().entry_count;
    if (over_) over_->publish(u->drive.hidden, u->drive.recent);
    published_at_ = GetTickCount64();
    post_result(hwnd_, msg_, 0, std::move(u));
}

void Follower::run() {
    auto fail = [&](std::wstring why) {
        if (stop_) return;
        auto u = std::make_unique<DriveUpdate>();
        u->follower = id;
        u->problem = std::move(why);
        post_result(hwnd_, msg_, 0, std::move(u));
    };
    std::wstring error;
    base_ = SearchIndex::open(file_, &error);
    if (!base_) return fail(error);
    fdb_entry_view_t root;
    if (fdb_get_entry(base_->get(), 0, &root) != FDB_OK) return fail(L"The search index is damaged. Index the drive again to search it.");
    root_ = to_wide(std::string_view(root.name, root.name_len));
    if (root_.ends_with(L':')) root_ += L'\\';
    const fdb_info_t &info = base_->info();
    if (root_.size() >= 3 && root_[1] == L':') {
        const std::wstring drive = root_.substr(0, 3);
        const UINT kind = GetDriveTypeW(drive.c_str());
        DWORD serial = 0;
        if (!GetVolumeInformationW(drive.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0)) return fail({});   // not connected
        follow_ = follow_ && (kind == DRIVE_FIXED || kind == DRIVE_REMOVABLE);
        if (info.volume_serial && serial != info.volume_serial) {
            return fail(L"The drive at " + drive + L" is not the one that was indexed. Index it to search it.");
        }
        follow_ = follow_ && info.has_dates && info.root_count == 1 && !info.filtered;
    } else {
        follow_ = false;                       // a network folder
    }
    if (!follow_) {
        state_ = IndexState::AS_MADE;
        publish();
        return;
    }

    over_ = std::make_unique<Overlay>(base_);
    if (over_->load(changes_file()) && over_->missed) state_ = IndexState::MISSED;
    publish();                                 // as of when Deep Drive last ran: useful at once
    unsaved_ = false;
    saved_at_ = GetTickCount64();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const IndexState first = state_;
    for (;;) {
        {
            FolderReader reader(root_.substr(0, 3));
            if (over_->uses_refs()) follow_journal(reader);
            else follow_reports(reader);
        }
        volume_ = nullptr;
        if (stop_ || over_->damaged() || !connected()) break;
        // Something refuses to work, such as a journal that was turned off. What is known
        // can still be searched.
        state_ = IndexState::AS_MADE;
        publish();
        if (!pause(k_minute)) break;
        state_ = over_->missed ? IndexState::MISSED : first;
    }
    if (over_->damaged()) return fail(L"The search index is damaged or cannot be read. Index the drive again to search it.");
    if (writer_ && save_ && unsaved_ && over_->settled()) over_->save(changes_file());
    fail({});                                  // unless asked to stop: the drive has gone
}

bool Follower::connected() const {
    return GetVolumeInformationW(root_.substr(0, 3).c_str(), nullptr, 0, nullptr, nullptr, nullptr, nullptr, 0) != 0;
}

// Look at every folder that changed. Shows what it has now and then if that takes long.
void Follower::settle(FolderReader &reader) {
    while (!stop_ && !over_->damaged() && !over_->settle(reader, 1500, stop_)) {
        if (GetTickCount64() - published_at_ > 3000) publish();
    }
}

void Follower::keep() {
    if (!writer_ || !over_->settled() || stop_) return;
    const ULONGLONG now = GetTickCount64();
    const uint32_t all = base_->info().entry_count;
    if ((over_->added() > k_merge_added || over_->hidden() > k_merge_added + all / 3) && now >= merge_after_) {
        merge_after_ = now + 30 * k_minute;
        if (merge()) return;
    }
    // Often enough that catching up stays quick, seldom enough not to matter.
    if (unsaved_ && now - saved_at_ >= 10 * k_minute) {
        unsaved_ = !over_->save(changes_file());
        saved_at_ = now;
    }
}

bool Follower::merge() {
    const std::wstring fresh = file_ + L".merged";
    fdb_build_opts_t opts = {};
    opts.on_progress = on_merge;
    opts.progress_data = this;
    if (over_->write_merged(fresh, &opts) != FDB_OK || stop_ || !replace_index_file(fresh, file_, base_)) {
        DeleteFileW(fresh.c_str());
        return false;
    }
    IndexPtr base = SearchIndex::open(file_);
    if (!base) return false;                   // go on with the old one, which is still open
    const bool missed = over_->missed;
    base_ = std::move(base);
    over_ = std::make_unique<Overlay>(base_);
    over_->missed = missed;
    unsaved_ = !over_->save(changes_file());   // the old changes no longer fit
    published_at_ = 0;
    publish();
    return true;
}

void Follower::follow_journal(FolderReader &reader) {
    Journal journal(root_);
    fdb_journal_t j;
    if (!journal || !fdb_query_journal(root_.c_str(), &j) || j.id == 0) return;
    volume_ = journal.volume();
    DEV_BROADCAST_HANDLE f = {};
    f.dbch_size = sizeof(f);
    f.dbch_devicetype = DBT_DEVTYP_HANDLE;
    f.dbch_handle = journal.volume();
    HDEVNOTIFY device = RegisterDeviceNotificationW(hwnd_, &f, DEVICE_NOTIFY_WINDOW_HANDLE);

    auto lost = [&] {
        if (!fdb_query_journal(root_.c_str(), &j) || j.id == 0) return false;
        over_->journal_id = j.id;
        over_->position = j.next;
        over_->missed = true;
        unsaved_ = true;
        state_ = IndexState::MISSED;
        return true;
    };
    bool ok = true;
    if (j.id != over_->journal_id || over_->position < j.first || over_->position > j.next) ok = lost();
    while (ok && !stop_ && !over_->damaged()) {
        const ULONGLONG began = GetTickCount64();
        std::vector<uint64_t> folders;
        uint64_t at = over_->position;
        Journal::Result r;
        while ((r = journal.read(over_->journal_id, at, folders)) == Journal::MORE && !stop_ && folders.size() < 1000000) { }
        if (r == Journal::FAILED) break;
        if (r == Journal::LOST) {
            ok = lost();
            continue;
        }
        for (const uint64_t ref : folders) over_->folder_changed(ref);
        settle(reader);
        if (stop_ && !over_->settled()) break;                         // what was saved last still holds
        if (over_->position != at) {
            over_->position = at;
            unsaved_ = true;
        }
        if (r == Journal::END) {
            if (state_ == IndexState::CATCHING_UP) state_ = IndexState::LIVE;
            publish();
            keep();
        } else {
            continue;
        }
        // Never busy for more than about a tenth of the time.
        if (!pause(std::clamp<ULONGLONG>((GetTickCount64() - began) * 10, 200, k_minute))) break;
        if (!journal.wait(over_->journal_id, over_->position, stop_event_.get()) && !stop_ &&
            GetLastError() != ERROR_JOURNAL_ENTRY_DELETED && GetLastError() != ERROR_JOURNAL_NOT_ACTIVE) break;
        if (!pause(150)) break;                                         // changes come in groups
    }
    volume_ = nullptr;
    if (device) UnregisterDeviceNotification(device);
}

// Drives without a journal (exFAT, FAT): Windows reports changes while this runs. What
// happened before is found by comparing the whole drive, quietly.
void Follower::follow_reports(FolderReader &reader) {
    const DWORD what = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
                       FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;
    Handle dir(CreateFileW(long_path(root_).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!dir || !event) return;
    volume_ = dir.get();
    DEV_BROADCAST_HANDLE f = {};
    f.dbch_size = sizeof(f);
    f.dbch_devicetype = DBT_DEVTYP_HANDLE;
    f.dbch_handle = dir.get();
    HDEVNOTIFY device = RegisterDeviceNotificationW(hwnd_, &f, DEVICE_NOTIFY_WINDOW_HANDLE);

    std::vector<DWORD> buf(1024 * 1024 / 4);
    OVERLAPPED ov = {};
    auto listen = [&] {
        ov = {};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        return ReadDirectoryChangesW(dir.get(), buf.data(), static_cast<DWORD>(buf.size() * 4), TRUE, what, nullptr, &ov, nullptr) != 0;
    };
    const std::string root = to_utf8(root_);
    bool checking = true;
    const ULONGLONG check_from = GetTickCount64() + 3000;               // let the start pass first
    over_->start_check();
    publish();
    bool listening = listen();
    while (listening && !stop_ && !over_->damaged()) {
        HANDLE both[2] = {stop_event_.get(), event.get()};
        const ULONGLONG now = GetTickCount64();
        const DWORD ms = !checking ? INFINITE : now < check_from ? static_cast<DWORD>(check_from - now) : 0;
        const DWORD woke = WaitForMultipleObjects(2, both, FALSE, ms);
        if (woke == WAIT_OBJECT_0) break;
        if (woke == WAIT_OBJECT_0 + 1) {
            DWORD got = 0;
            if (!GetOverlappedResult(dir.get(), &ov, &got, FALSE)) break;
            if (got == 0) {                    // too many to list
                checking = true;
                over_->start_check();
            }
            for (DWORD at = 0; got > 0;) {
                const auto *r = reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(reinterpret_cast<const BYTE *>(buf.data()) + at);
                std::string path = root;
                if (!path.ends_with('\\')) path += '\\';
                path += to_utf8({r->FileName, r->FileNameLength / sizeof(wchar_t)});
                if (r->Action == FILE_ACTION_MODIFIED) over_->folder_changed(path);   // nothing happens if it is a file
                const size_t cut = path.rfind('\\');
                over_->folder_changed(path.substr(0, cut));
                if (r->NextEntryOffset == 0) break;
                at += r->NextEntryOffset;
            }
            listening = listen();
            const ULONGLONG began = GetTickCount64();
            settle(reader);
            publish();
            keep();
            if (!pause(std::clamp<ULONGLONG>((GetTickCount64() - began) * 10, 300, k_minute))) break;
            continue;
        }
        // A few folders at a time, at the lowest priority the disk has.
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        const bool more = over_->queue_check(50);
        settle(reader);
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        if (!more && over_->settled()) {
            checking = false;
            if (state_ == IndexState::CATCHING_UP) state_ = IndexState::LIVE;
            publish();
        } else if (GetTickCount64() - published_at_ > 10000) {
            publish();
        }
    }
    if (listening) {
        DWORD got;
        CancelIoEx(dir.get(), &ov);
        GetOverlappedResult(dir.get(), &ov, &got, TRUE);
    }
    volume_ = nullptr;
    if (device) UnregisterDeviceNotification(device);
}

// ---- All of them -----------------------------------------------------------

Catalog::~Catalog() { stop(0); }

void Catalog::init(std::wstring folder, std::wstring old_file) {
    folder_ = std::move(folder);
    old_file_ = std::move(old_file);
}

static const wchar_t k_old[] = L"old";

std::wstring Catalog::file_of(const std::wstring &target) const {
    if (target.size() >= 2 && target[1] == L':') {
        std::wstring letter(1, target[0]);
        CharUpperW(letter.data());
        return folder_ + L"\\" + letter + L".fdb";
    }
    std::wstring lower = target;
    CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
    wchar_t name[32];
    swprintf(name, 32, L"\\net-%08x.fdb", fdb_crc32c(0, lower.data(), lower.size() * sizeof(wchar_t)));
    return folder_ + name;
}

std::wstring Catalog::new_file(const std::wstring &target) const { return file_of(target) + L".building"; }

void Catalog::start(const std::wstring &name, const std::wstring &file) {
    static uint64_t last_id = 0;
    Entry &e = entries_[name];
    e = Entry();
    // An index from before 0.6 has no dates and no place in the journal to go on from.
    e.follower = std::make_shared<Follower>(hwnd_, msg_, ++last_id, file, static_cast<bool>(writer_), name != k_old);
    e.follower->start();
}

// Files in a folder, without their paths.
static std::vector<std::wstring> files_like(const std::wstring &folder, const wchar_t *pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((folder + L"\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do out.push_back(fd.cFileName); while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

bool Catalog::may_write() {
    if (writer_) return true;
    CreateDirectoryW(folder_.c_str(), nullptr);
    writer_ = Handle(CreateFileW((folder_ + L"\\in use").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    if (!writer_) return false;
    // Left behind if Deep Drive was stopped while making a file
    for (const wchar_t *pattern : {L"*.building", L"*.merged", L"*.changes.tmp"}) {
        for (const std::wstring &f : files_like(folder_, pattern)) DeleteFileW((folder_ + L"\\" + f).c_str());
    }
    for (const std::wstring &f : files_like(folder_, L"*.fdb.old")) recover_index_file(folder_ + L"\\" + f.substr(0, f.size() - 4));
    return true;
}

std::wstring Catalog::name_of(const std::wstring &file) {
    const std::wstring leaf = leaf_name(file);
    return leaf.substr(0, leaf.rfind(L'.'));
}

void Catalog::open(HWND hwnd, UINT msg) {
    hwnd_ = hwnd;
    msg_ = msg;
    may_write();
    auto running = [&](const std::wstring &name) {
        auto it = entries_.find(name);
        return it != entries_.end() && (it->second.drive.base || (it->second.follower && !it->second.follower->wait(0)));
    };
    for (const std::wstring &file : files_like(folder_, L"*.fdb")) {
        // Such a pattern also finds longer extensions.
        if (file.ends_with(L".fdb") && !running(name_of(file))) start(name_of(file), folder_ + L"\\" + file);
    }
    if (!running(k_old) && GetFileAttributesW(old_file_.c_str()) != INVALID_FILE_ATTRIBUTES) start(k_old, old_file_);
}

void Catalog::rebuild() {
    std::vector<DriveIndex> drives;
    for (const auto &[name, e] : entries_) {
        if (!e.drive.base) continue;
        // The old file, until its drive has one of its own.
        bool twice = false;
        for (const auto &[other, o] : entries_) {
            twice = twice || (name == k_old && other != k_old && o.drive.base && !o.drive.root.empty() && !e.drive.root.empty() &&
                              same_text(o.drive.root.substr(0, 3), e.drive.root.substr(0, 3)));
        }
        if (!twice) drives.push_back(e.drive);
    }
    set_ = std::make_shared<const IndexSet>(std::move(drives));
}

bool Catalog::on_update(const DriveUpdate &u) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        Entry &e = it->second;
        if (!e.follower || e.follower->id != u.follower) continue;
        const bool had = e.drive.base != nullptr;
        const bool same = had && u.drive.base == e.drive.base && !u.drive.recent && !e.drive.recent && !u.drive.hidden && !e.drive.hidden;
        e.drive = u.drive;
        e.problem = u.problem;
        // Without a drive there is nothing to follow; look again when one appears.
        if (!u.drive.base && u.problem.empty()) entries_.erase(it);
        if (had || u.drive.base) rebuild();
        return !same && (had || u.drive.base);
    }
    return false;
}

std::wstring Catalog::problem() const {
    for (const auto &[name, e] : entries_) if (!e.problem.empty()) return e.problem;
    return {};
}

std::wstring Catalog::indexed_there(const std::wstring &target) const {
    for (const DriveIndex &d : set_->drives()) if (same_text(file_of(d.root), file_of(target))) return d.root;
    return {};
}

bool Catalog::install(const std::wstring &target) {
    const std::wstring file = file_of(target), name = name_of(file), fresh = file + L".building";
    IndexPtr in_use;
    if (auto it = entries_.find(name); it != entries_.end()) {
        in_use = it->second.drive.base;
        if (it->second.follower) {
            it->second.follower->stop(false);
            it->second.follower->wait(5000);
        }
        entries_.erase(it);
    }
    const bool ok = replace_index_file(fresh, file, in_use);
    if (ok) DeleteFileW((file.substr(0, file.size() - 4) + L".changes").c_str());
    else DeleteFileW(fresh.c_str());
    in_use.reset();
    rebuild();
    open();
    return ok;
}

void Catalog::give_up(const IndexPtr &damaged) {
    for (auto &[name, e] : entries_) {
        if (!e.drive.base || e.drive.base != damaged) continue;
        if (e.follower) e.follower->stop();
        e.follower.reset();
        e.problem = L"The search index of " + e.drive.root + L" is damaged or cannot be read. Index the drive again to search it.";
        e.drive = DriveIndex();
        rebuild();
        return;
    }
}

bool Catalog::release(HANDLE volume) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (!it->second.follower || !volume || it->second.follower->volume() != volume) continue;
        it->second.follower->stop();
        it->second.follower->wait(2000);
        entries_.erase(it);
        rebuild();
        return true;
    }
    return false;
}

void Catalog::stop(DWORD ms) {
    for (auto &[name, e] : entries_) if (e.follower) e.follower->stop();
    const ULONGLONG until = GetTickCount64() + ms;
    for (auto &[name, e] : entries_) {
        const ULONGLONG now = GetTickCount64();
        if (e.follower) e.follower->wait(now < until ? static_cast<DWORD>(until - now) : 0);
    }
    entries_.clear();
    writer_.reset();
}
