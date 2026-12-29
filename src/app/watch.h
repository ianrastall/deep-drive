// Tells the window when a folder on screen changes.
//
// A handle kept open on a folder stops other programs renaming its parents. So on
// local drives one handle on the drive's root watches everything, and the changes
// are filtered here. Network folders are watched directly.
#pragma once
#include "base.h"

class FolderWatch {
public:
    static constexpr int PANES = 2;

    // `msg` is posted with wParam = pane.
    void init(HWND hwnd, UINT msg) { hwnd_ = hwnd; msg_ = msg; }

    // Before reading a folder, on any thread. From here on no change is missed.
    void prepare(int pane, uint64_t request, const std::wstring &folder);
    // On the window's thread, once that folder is on screen.
    void commit(int pane, uint64_t request);
    // The window is about to act on a change; later ones need a new message.
    void acknowledge(int pane) { posted_[pane] = false; }

    // Windows wants to remove a drive: let go of it. True if `h` was one of ours.
    bool release(HANDLE h);

private:
    struct Volume {
        std::wstring root;                     // ends in a backslash
        bool         recursive = true;
        Handle       stop, ready, closed;
        std::atomic<HANDLE> dir{nullptr};
        std::atomic<bool>   failed{false};
    };
    struct Slot {
        std::shared_ptr<Volume> volume;
        std::wstring folder;                   // as the drive reports it
        uint64_t     request = 0;
    };
    static DWORD WINAPI thread_main(void *ctx);
    void watch(const std::shared_ptr<Volume> &v);
    void on_changes(const Volume &v, const BYTE *buf, DWORD bytes);
    void notify(int pane);
    void stop_unused();

    HWND hwnd_ = nullptr;
    UINT msg_ = 0;
    SRWLOCK lock_ = SRWLOCK_INIT;
    Slot current_[PANES], pending_[PANES];
    std::vector<std::shared_ptr<Volume>> volumes_;
    std::atomic<bool> posted_[PANES] = {};
};
