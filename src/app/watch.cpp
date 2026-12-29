#include "watch.h"
#include "paths.h"
#include "text.h"

#include <dbt.h>

namespace { struct Start { FolderWatch *self; std::shared_ptr<void> volume; }; }

// Where a folder really is, and which root to watch for it.
static void locate(const std::wstring &folder, std::wstring &real, std::wstring &root, bool &recursive) {
    real = folder;
    recursive = false;
    Handle h(CreateFileW(long_path(folder).c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (h) {
        std::wstring buf(32768, L'\0');
        DWORD n = GetFinalPathNameByHandleW(h.get(), buf.data(), static_cast<DWORD>(buf.size()), VOLUME_NAME_DOS);
        if (n > 4 && n < buf.size()) {
            buf.resize(n);
            // "\\?\D:\x"; "\\?\UNC\..." is a network folder and keeps its own path
            if (buf.size() >= 7 && buf[5] == L':') {
                std::wstring path = buf.substr(4), drive = path.substr(0, 3), mount(32768, L'\0');
                bool plain = GetVolumePathNameW(path.c_str(), mount.data(), static_cast<DWORD>(mount.size())) &&
                             same_text(mount.c_str(), drive);
                if (plain && GetDriveTypeW(drive.c_str()) != DRIVE_REMOTE) {
                    real = std::move(path);
                    root = std::move(drive);
                    recursive = true;
                    return;
                }
            }
        }
    }
    root = folder.back() == L'\\' ? folder : folder + L"\\";
}

void FolderWatch::prepare(int pane, uint64_t request, const std::wstring &folder) {
    if (folder.empty()) {
        Lock l(lock_);
        if (request >= pending_[pane].request) pending_[pane] = Slot{nullptr, {}, request};
        return;
    }
    std::wstring real, root;
    bool recursive;
    locate(folder, real, root, recursive);

    std::shared_ptr<Volume> v;
    {
        Lock l(lock_);
        if (request < pending_[pane].request) return;
        for (auto &x : volumes_) {
            if (x->recursive == recursive && !x->failed && same_text(x->root, root)) v = x;
        }
        if (!v) {
            v = std::make_shared<Volume>();
            v->root = root;
            v->recursive = recursive;
            v->stop   = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            v->ready  = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            v->closed = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            auto *s = new Start{this, v};
            Handle t(CreateThread(nullptr, 128 * 1024, thread_main, s, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
            if (!t) {
                delete s;
                return;
            }
            volumes_.push_back(v);
        }
        pending_[pane] = Slot{v, real, request};
    }
    WaitForSingleObject(v->ready.get(), 2000);
}

void FolderWatch::commit(int pane, uint64_t request) {
    Lock l(lock_);
    if (pending_[pane].request != request) return;
    current_[pane] = pending_[pane];
    stop_unused();
}

void FolderWatch::stop_unused() {
    for (size_t i = volumes_.size(); i-- > 0;) {
        bool used = false;
        for (int p = 0; p < PANES; ++p) used = used || current_[p].volume == volumes_[i] || pending_[p].volume == volumes_[i];
        if (used) continue;
        SetEvent(volumes_[i]->stop.get());
        volumes_.erase(volumes_.begin() + static_cast<ptrdiff_t>(i));
    }
}

bool FolderWatch::release(HANDLE h) {
    std::shared_ptr<Volume> v;
    {
        Lock l(lock_);
        for (size_t i = 0; i < volumes_.size(); ++i) {
            if (volumes_[i]->dir != h) continue;
            v = volumes_[i];
            volumes_.erase(volumes_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }
    if (!v) return false;
    SetEvent(v->stop.get());
    WaitForSingleObject(v->closed.get(), 1000);
    return true;
}

DWORD WINAPI FolderWatch::thread_main(void *ctx) {
    std::unique_ptr<Start> s(static_cast<Start *>(ctx));
    s->self->watch(std::static_pointer_cast<Volume>(s->volume));
    return 0;
}

void FolderWatch::watch(const std::shared_ptr<Volume> &v) {
    const DWORD what = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
                       FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
    Handle dir(CreateFileW(long_path(v->root).c_str(), FILE_LIST_DIRECTORY,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    HDEVNOTIFY device = nullptr;
    if (dir) {
        v->dir = dir.get();
        DEV_BROADCAST_HANDLE f = {};
        f.dbch_size = sizeof(f);
        f.dbch_devicetype = DBT_DEVTYP_HANDLE;
        f.dbch_handle = dir.get();
        device = RegisterDeviceNotificationW(hwnd_, &f, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    // 64 KB is the most a network drive accepts.
    std::vector<DWORD> buf(16 * 1024);
    const DWORD size = static_cast<DWORD>(buf.size() * sizeof(DWORD));
    while (dir && event) {
        OVERLAPPED ov = {};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        if (!ReadDirectoryChangesW(dir.get(), buf.data(), size, v->recursive, what, nullptr, &ov, nullptr)) break;
        SetEvent(v->ready.get());
        HANDLE both[2] = {v->stop.get(), event.get()};
        bool stop = WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0;
        if (stop) CancelIoEx(dir.get(), &ov);
        DWORD got = 0;
        bool ok = GetOverlappedResult(dir.get(), &ov, &got, TRUE) != 0;
        if (stop || !ok) break;
        on_changes(*v, reinterpret_cast<const BYTE *>(buf.data()), got);
    }
    bool stopped = WaitForSingleObject(v->stop.get(), 0) == WAIT_OBJECT_0;
    if (device) UnregisterDeviceNotification(device);
    v->failed = true;
    v->dir = nullptr;
    dir.reset();
    SetEvent(v->ready.get());
    SetEvent(v->closed.get());
    // The folder or its drive has probably gone; have the window look.
    if (!stopped) on_changes(*v, nullptr, 0);
}

void FolderWatch::notify(int pane) {
    if (!posted_[pane].exchange(true)) PostMessageW(hwnd_, msg_, static_cast<WPARAM>(pane), 0);
}

// `bytes` is 0 when there were too many changes to list.
void FolderWatch::on_changes(const Volume &v, const BYTE *buf, DWORD bytes) {
    Lock l(lock_);
    for (int p = 0; p < PANES; ++p) {
        for (const Slot *s : {&current_[p], &pending_[p]}) {
            if (s->volume.get() != &v) continue;
            bool hit = bytes == 0;
            for (DWORD at = 0; !hit && bytes;) {
                const auto *r = reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(buf + at);
                std::wstring_view name(r->FileName, r->FileNameLength / sizeof(wchar_t));
                // Compare "root + name" with the folder without building the string.
                std::wstring_view folder = s->folder;
                std::wstring_view rel = folder.size() > v.root.size() ? folder.substr(v.root.size()) : std::wstring_view();
                size_t slash = name.rfind(L'\\');
                std::wstring_view parent = slash == std::wstring_view::npos ? std::wstring_view() : name.substr(0, slash);
                if (same_text(parent, rel)) hit = true;
                // The folder itself, or one above it, was renamed or deleted.
                else if ((r->Action == FILE_ACTION_REMOVED || r->Action == FILE_ACTION_RENAMED_OLD_NAME) &&
                         rel.size() >= name.size() && same_text(rel.substr(0, name.size()), name) &&
                         (rel.size() == name.size() || rel[name.size()] == L'\\')) hit = true;
                // Possibly an 8.3 short name for our folder.
                else if (parent.find(L'~') != std::wstring_view::npos) hit = true;
                if (r->NextEntryOffset == 0) break;
                at += r->NextEntryOffset;
            }
            if (hit) notify(p);
        }
    }
}
