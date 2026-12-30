#include "fileops.h"
#include "jobs.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static std::wstring path_of(IShellItem *item) {
    PWSTR p = nullptr;
    if (!item || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return {};
    std::wstring s = p;
    CoTaskMemFree(p);
    return s;
}

namespace {
// Hears from Windows about each item as it is done.
class Recorder final : public IFileOperationProgressSink {
public:
    explicit Recorder(OpResult &r) : r_(r) {}

    STDMETHODIMP QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IFileOperationProgressSink) {
            *out = static_cast<IFileOperationProgressSink *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // Lives on do_file_op's stack, which outlasts the operation.
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }

    STDMETHODIMP PreCopyItem(DWORD, IShellItem *i, IShellItem *f, LPCWSTR n) override { return before(i, f, n); }
    STDMETHODIMP PreMoveItem(DWORD, IShellItem *i, IShellItem *f, LPCWSTR n) override { return before(i, f, n); }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem *i, LPCWSTR) override { from_ = path_of(i); existed_.clear(); return S_OK; }
    STDMETHODIMP PreDeleteItem(DWORD, IShellItem *i) override { from_ = path_of(i); return S_OK; }
    STDMETHODIMP PreNewItem(DWORD, IShellItem *, LPCWSTR) override { existed_.clear(); return S_OK; }

    STDMETHODIMP PostCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *made) override {
        return after(Change::CREATED, hr, made);
    }
    STDMETHODIMP PostMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *made) override {
        return after(Change::MOVED, hr, made);
    }
    STDMETHODIMP PostRenameItem(DWORD, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *made) override {
        return after(Change::MOVED, hr, made);
    }
    STDMETHODIMP PostDeleteItem(DWORD, IShellItem *, HRESULT hr, IShellItem *made) override {
        return after(Change::RECYCLED, hr, made);      // `made` is null if deleted for good
    }
    STDMETHODIMP PostNewItem(DWORD, IShellItem *, LPCWSTR, LPCWSTR, DWORD, HRESULT hr, IShellItem *made) override {
        return after(Change::CREATED, hr, made);
    }

    STDMETHODIMP StartOperations() override { return S_OK; }
    STDMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    STDMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    STDMETHODIMP ResetTimer() override { return S_OK; }
    STDMETHODIMP PauseTimer() override { return S_OK; }
    STDMETHODIMP ResumeTimer() override { return S_OK; }

private:
    HRESULT before(IShellItem *item, IShellItem *folder, LPCWSTR name) {
        from_ = path_of(item);
        std::wstring to = join_path(path_of(folder), name && *name ? std::wstring(name) : leaf_name(from_));
        DWORD a = GetFileAttributesW(long_path(to).c_str());
        existed_ = a != INVALID_FILE_ATTRIBUTES ? to : std::wstring();
        merged_ = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
        return S_OK;
    }
    HRESULT after(Change::Type type, HRESULT hr, IShellItem *made) {
        if (FAILED(hr) || !made) return S_OK;
        std::wstring to = path_of(made);
        if (to.empty()) return S_OK;
        r_.made = to;
        // It took the place of something that was there: undoing it would lose both.
        if (type != Change::RECYCLED && !existed_.empty() && same_text(existed_, to)) r_.replaced += !merged_;   // a merged folder reports its files one by one
        else r_.changes.push_back({type, type == Change::CREATED ? std::wstring() : from_, to});
        return S_OK;
    }
    OpResult &r_;
    std::wstring from_, existed_;
    bool merged_ = false;
};
}

std::vector<Change> outermost(std::vector<Change> c) {
    std::vector<std::wstring> tops;
    std::stable_sort(c.begin(), c.end(), [](const Change &a, const Change &b) { return a.to.size() < b.to.size(); });
    std::erase_if(c, [&](const Change &x) {
        for (const std::wstring &t : tops) {
            if (x.to.size() > t.size() && x.to[t.size()] == L'\\' && same_text(std::wstring_view(x.to).substr(0, t.size()), t)) return true;
        }
        // Only folders can cover others; skipping files keeps this quick for long lists.
        DWORD a = GetFileAttributesW(long_path(x.to).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) tops.push_back(x.to);
        return false;
    });
    return c;
}

void forget_recycled(std::vector<std::vector<Change>> &undo, const std::vector<std::wstring> &emptied) {
    for (std::vector<Change> &one : undo) {
        std::erase_if(one, [&](const Change &c) {
            return c.type == Change::RECYCLED && std::any_of(emptied.begin(), emptied.end(), [&](const std::wstring &root) {
                return same_text(std::wstring_view(c.to).substr(0, root.size()), root);
            });
        });
    }
    std::erase_if(undo, [](const std::vector<Change> &one) { return one.empty(); });
}

static HRESULT empty_bin([[maybe_unused]] HWND owner, const std::wstring &root) {
#ifdef FDB_TEST_HOOKS
    // A test window sees the real Recycle Bin, and empties only what the test names.
    wchar_t may[8] = L"";
    if (GetEnvironmentVariableW(L"FDB_TEST_QUIET", nullptr, 0) &&
        (!GetEnvironmentVariableW(L"FDB_TEST_BIN", may, 8) || root != may)) return S_OK;
#endif
    // Asked before. Windows shows its progress if it takes long.
    const HRESULT hr = SHEmptyRecycleBinW(owner, root.c_str(), SHERB_NOCONFIRMATION | SHERB_NOSOUND);
    // It also fails if another program was faster.
    SHQUERYRBINFO left = {};
    left.cbSize = sizeof(left);
    return FAILED(hr) && SUCCEEDED(SHQueryRecycleBinW(root.c_str(), &left)) && left.i64NumItems == 0 ? S_OK : hr;
}

static HRESULT item_for(const std::wstring &path, ComPtr<IShellItem> &out) {
    return SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

static HRESULT queue(IFileOperation *op, const FileOp &rq) {
    ComPtr<IShellItem> folder, item;
    HRESULT hr = S_OK;
    if (!rq.folder.empty() && FAILED(hr = item_for(rq.folder, folder))) return hr;
    switch (rq.kind) {
        case OpKind::NEW_FOLDER:
            return op->NewItem(folder.Get(), FILE_ATTRIBUTE_DIRECTORY, rq.name.c_str(), nullptr, nullptr);
        case OpKind::RENAME:
            if (FAILED(hr = item_for(rq.sources[0], item))) return hr;
            return op->RenameItem(item.Get(), rq.name.c_str(), nullptr);
        case OpKind::UNDO:
            for (auto c = rq.undo.rbegin(); c != rq.undo.rend(); ++c) {
                if (FAILED(hr = item_for(c->to, item))) return hr;
                if (c->type == Change::CREATED) {
                    hr = op->DeleteItem(item.Get(), nullptr);
                } else {
                    if (FAILED(hr = item_for(parent_path(c->from), folder))) return hr;
                    hr = op->MoveItem(item.Get(), folder.Get(), leaf_name(c->from).c_str(), nullptr);
                }
                if (FAILED(hr)) return hr;
            }
            return S_OK;
        default:
            for (const std::wstring &s : rq.sources) {
                // Nothing has been done yet, so stopping here leaves everything as it was.
                if (FAILED(hr = item_for(s, item))) return hr;
                if (rq.kind == OpKind::COPY) hr = op->CopyItem(item.Get(), folder.Get(), nullptr, nullptr);
                else if (rq.kind == OpKind::MOVE) hr = op->MoveItem(item.Get(), folder.Get(), nullptr, nullptr);
                else hr = op->DeleteItem(item.Get(), nullptr);
                if (FAILED(hr)) return hr;
            }
            return S_OK;
    }
}

OpResult do_file_op(HWND owner, const FileOp &rq, bool quiet) {
    OpResult r;
    r.kind = rq.kind;
    r.pane = rq.pane;
    r.id = rq.id;
    r.asked = rq.kind == OpKind::UNDO ? rq.undo.size() : rq.kind == OpKind::NEW_FOLDER ? 1 : rq.sources.size();

    ComPtr<IFileOperation> op;
    Recorder rec(r);
    DWORD cookie = 0;
    // Other companies' "copy hooks" are left out: they run inside this program.
    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT | FOFX_NOCOPYHOOKS;
    if (rq.kind == OpKind::RECYCLE || rq.kind == OpKind::UNDO) flags |= FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING;
    if (rq.kind == OpKind::DELETE_FOREVER) flags &= ~static_cast<DWORD>(FOF_ALLOWUNDO);
    // Copying into the same folder makes "name - Copy", as in Explorer.
    if (rq.kind == OpKind::COPY && !rq.sources.empty() && same_text(parent_path(rq.sources[0]), rq.folder)) flags |= FOF_RENAMEONCOLLISION;
    if (rq.kind == OpKind::NEW_FOLDER) flags |= FOF_RENAMEONCOLLISION;
    if (quiet) flags |= FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;

    if (r.asked == 0) return r;
    if (rq.kind == OpKind::EMPTY_BIN) {
        for (const std::wstring &root : rq.sources) {
            const HRESULT e = empty_bin(owner, root);
            if (SUCCEEDED(e)) r.emptied.push_back(root);
            else r.message += (r.message.empty() ? L"The Recycle Bin of " : L", ") + root.substr(0, 2);
        }
        if (!r.message.empty()) r.message += L" could not be emptied completely. A file in it may be in use.";
        r.items = rq.items;
        r.bytes = rq.bytes;
        return r;
    }
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = op->SetOperationFlags(flags);
    if (SUCCEEDED(hr) && owner) hr = op->SetOwnerWindow(owner);
    if (SUCCEEDED(hr)) hr = op->Advise(&rec, &cookie);
    if (SUCCEEDED(hr)) hr = queue(op.Get(), rq);
    BOOL aborted = FALSE;
    if (SUCCEEDED(hr)) {
        hr = op->PerformOperations();
        op->GetAnyOperationsAborted(&aborted);
    }
    if (cookie) op->Unadvise(cookie);

    if (rq.kind == OpKind::UNDO && SUCCEEDED(hr) && !aborted) {
        // The bin keeps a small "$I" note beside each deleted "$R" item.
        for (const Change &c : rq.undo) {
            std::wstring leaf = leaf_name(c.to);
            if (c.type == Change::RECYCLED && leaf.compare(0, 2, L"$R") == 0) {
                DeleteFileW(long_path(join_path(parent_path(c.to), L"$I" + leaf.substr(2))).c_str());
            }
        }
    }
    r.changes = outermost(std::move(r.changes));

    const HRESULT user_cancelled = static_cast<HRESULT>(0x80270000);   // COPYENGINE_E_USER_CANCELLED
    r.stopped = aborted || hr == user_cancelled || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (FAILED(hr) && !r.stopped) {
        wchar_t buf[512];
        DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                 static_cast<DWORD>(hr), 0, buf, 512, nullptr);
        while (n > 0 && buf[n - 1] <= L' ') n--;
        swprintf(buf + n, 512 - n, L"%ls(0x%08lX)", n ? L" " : L"Windows could not do this ", static_cast<unsigned long>(hr));
        r.message = buf;
    }
    return r;
}

namespace { struct Job { HWND near_window, notify; UINT msg; FileOp op; bool quiet; }; }

void start_file_op(HWND near_window, HWND notify, UINT msg, FileOp op, bool quiet) {
    auto main = [](void *ctx) -> DWORD {
        std::unique_ptr<Job> j(static_cast<Job *>(ctx));
        HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        // Owning Windows' dialogs from the main window would tie both threads'
        // input together, so an unseen window in the same place owns them.
        RECT w = {};
        if (j->near_window) GetWindowRect(j->near_window, &w);
        HWND owner = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"Deep Drive", WS_POPUP, (w.left + w.right) / 2,
                                     (w.top + w.bottom) / 2, 0, 0, nullptr, nullptr, nullptr, nullptr);
        auto r = std::make_unique<OpResult>(do_file_op(owner, j->op, j->quiet));
        if (owner) DestroyWindow(owner);
        if (SUCCEEDED(com)) CoUninitialize();
        post_result(j->notify, j->msg, 0, std::move(r));
        return 0;
    };
    auto *j = new Job{near_window, notify, msg, std::move(op), quiet};
    Handle t(CreateThread(nullptr, 0, main, j, 0, nullptr));
    if (!t) {
        auto r = std::make_unique<OpResult>();
        r->kind = j->op.kind;
        r->id = j->op.id;
        r->message = L"Windows could not start the operation.";
        delete j;
        post_result(notify, msg, 0, std::move(r));
    }
}
