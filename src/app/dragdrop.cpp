// Dragging files out of the lists and the folder tree, and dropping files on them,
// between the panes and to and from other programs.
#include "app.h"
#include "drops.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <shldisp.h>
#include <shlobj.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static bool g_dragging = false;                // a drag that started in this window

// Another program's drag that a running operation still needs
struct Borrowed { ComPtr<IDataObjectAsyncCapability> source; DWORD effect; };
static std::unordered_map<uint64_t, Borrowed> g_borrowed;

// ---- Where the mouse is ----------------------------------------------------

namespace {
struct Spot {
    std::wstring folder;                       // where a drop would go, empty = nowhere
    int          pane = -1, row = -1;          // the folder's row, if it is one in a list
    HTREEITEM    node = nullptr;
    int          tab = -1;                     // of `pane`
    HWND         scroll = nullptr;             // the control under the mouse
};
}

static bool shown(HWND h) { return (GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE) != 0; }

static bool over(HWND h, POINT screen, POINT &client) {
    RECT r;
    if (!shown(h) || !GetClientRect(h, &r)) return false;
    client = screen;
    ScreenToClient(h, &client);
    return PtInRect(&r, client);
}

static Spot find_spot(POINT screen) {
    Spot s;
    POINT at;
    if (over(app.tree, screen, at)) {
        s.scroll = app.tree;
        s.node = tree_hit(at, s.folder);
        return s;
    }
    for (Pane &p : app.panes) {
        if (over(p.strip, screen, at)) {
            s.pane = p.index();
            s.tab = tab_at(p, at);
            if (s.tab >= 0) s.folder = tab_folder(p, s.tab);
            return s;
        }
        if (!over(p.list, screen, at)) continue;
        s.scroll = p.list;
        s.pane = p.index();
        if (!p.rows) return s;
        LVHITTESTINFO hit = {};
        hit.pt = at;
        const int i = ListView_HitTest(p.list, &hit);
        std::wstring scratch;
        // In Details only the name stands for the folder. The rest of its row belongs to the
        // folder on screen, or there would often be nowhere to drop into that one.
        const bool on_name = i >= 0 && (p.icons || pane_over_name(p, i, at));
        if (on_name && static_cast<uint32_t>(i) < p.rows->count() &&
            (p.rows->kind == Listing::DRIVES || p.rows->row(static_cast<uint32_t>(i), scratch).folder)) {
            s.folder = p.rows->path(static_cast<uint32_t>(i));
            s.row = i;
        } else if (p.rows->kind == Listing::FOLDER && !p.searching) {
            s.folder = p.path;
        }
        return s;
    }
    return s;
}

// ---- What the user sees while dragging -------------------------------------

static void mark_row(int pane, int row) {
    for (Pane &p : app.panes) {
        const int want = p.index() == pane ? row : -1, had = std::exchange(p.drop_row, want);
        if (had == want) continue;
        if (had >= 0) ListView_RedrawItems(p.list, had, had);
        if (want >= 0) ListView_RedrawItems(p.list, want, want);
    }
}

static std::wstring shown_name(const std::wstring &folder) { return leaf_name(folder); }

// The words Windows shows beside the drag picture.
static void describe(IDataObject *data, DWORD effect, const std::wstring &folder) {
    HGLOBAL mem = GlobalAlloc(GHND, sizeof(DROPDESCRIPTION));
    if (!mem) return;
    auto *d = static_cast<DROPDESCRIPTION *>(GlobalLock(mem));
    d->type = effect & DROPEFFECT_MOVE ? DROPIMAGE_MOVE : effect & DROPEFFECT_COPY ? DROPIMAGE_COPY : DROPIMAGE_INVALID;
    if (effect) {
        lstrcpynW(d->szMessage, effect & DROPEFFECT_MOVE ? L"Move to %1" : L"Copy to %1", MAX_PATH);
        lstrcpynW(d->szInsert, shown_name(folder).c_str(), MAX_PATH);
    }
    GlobalUnlock(mem);
    FORMATETC f = {static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_DROPDESCRIPTION)), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m = {};
    m.tymed = TYMED_HGLOBAL;
    m.hGlobal = mem;
    if (FAILED(data->SetData(&f, &m, TRUE))) GlobalFree(mem);
}

static DWORD ask_copy_or_move(POINT at, const std::wstring &folder, DWORD usual, DWORD can) {
    enum { COPY = 1, MOVE, CANCEL };
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (can & DROPEFFECT_COPY ? 0u : MF_GRAYED), COPY, (L"&Copy to " + shown_name(folder)).c_str());
    AppendMenuW(m, MF_STRING | (can & DROPEFFECT_MOVE ? 0u : MF_GRAYED), MOVE, (L"&Move to " + shown_name(folder)).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CANCEL, L"Cancel");
    if (usual) SetMenuDefaultItem(m, usual & DROPEFFECT_MOVE ? MOVE : COPY, FALSE);
    SetForegroundWindow(app.hwnd);             // or the menu would not close on a click elsewhere
    const int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, app.hwnd, nullptr);
    DestroyMenu(m);
    return id == COPY ? DROPEFFECT_COPY : id == MOVE ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
}

// ---- Dropping --------------------------------------------------------------

// Some programs drag files that they delete as soon as Drop returns, such as files just
// taken out of an archive. Those have to wait, as they do for Explorer.
static void wait_for(uint64_t op) {
    while (app.running.count(op)) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, INFINITE, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(m.wParam));
                return;
            }
            dispatch_message(m);
        }
    }
}

void drop_on_op_done(uint64_t op, bool all_done) {
    auto it = g_borrowed.find(op);
    if (it == g_borrowed.end()) return;
    Borrowed b = std::move(it->second);
    g_borrowed.erase(it);
    b.source->EndOperation(all_done ? S_OK : E_ABORT, nullptr, b.effect);
}

namespace {
class DropTarget final : public IDropTarget {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        *out = iid == IID_IUnknown || iid == IID_IDropTarget ? static_cast<IDropTarget *>(this) : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }     // lives as long as the program
    STDMETHODIMP_(ULONG) Release() override { return 1; }

    STDMETHODIMP DragEnter(IDataObject *data, DWORD keys, POINTL pt, DWORD *effect) override {
        data_ = data;
        files_ = has_files(data) ? files_in(data) : std::vector<std::wstring>();
        right_ = keys & MK_RBUTTON;
        spot_ = Spot();
        shown_ = ~0u;
        since_ = scrolled_ = GetTickCount64();
        status_ = status_text();
        if (!helper_) CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(helper_.GetAddressOf()));
        const DWORD allowed = *effect;
        *effect = hover(keys, pt, allowed);
        POINT p = {pt.x, pt.y};
        if (helper_) helper_->DragEnter(app.hwnd, data, &p, *effect);
        return S_OK;
    }
    STDMETHODIMP DragOver(DWORD keys, POINTL pt, DWORD *effect) override {
        *effect = hover(keys, pt, *effect);
        POINT p = {pt.x, pt.y};
        if (helper_) helper_->DragOver(&p, *effect);
        return S_OK;
    }
    STDMETHODIMP DragLeave() override {
        if (helper_) helper_->DragLeave();
        if (data_ && shown_ != ~0u) describe(data_.Get(), DROPEFFECT_NONE, {});
        finish();
        return S_OK;
    }
    STDMETHODIMP Drop(IDataObject *data, DWORD keys, POINTL pt, DWORD *effect) override {
        const DWORD allowed = *effect;
        POINT p = {pt.x, pt.y};
        // Some programs only make the files once they are dropped.
        files_ = has_files(data) ? files_in(data) : std::vector<std::wstring>();
        DWORD want = hover(keys, pt, allowed);
        if (helper_) helper_->Drop(data, &p, want);
        const std::wstring folder = spot_.folder;
        const int pane = spot_.pane >= 0 ? spot_.pane : app.active;
        FileOp op;
        op.sources = std::move(files_);
        op.folder = folder;
        op.pane = pane;
        const bool right = right_;
        finish();
        if (right) {
            const DWORD can = drop_effect(op.sources, folder, MK_CONTROL, allowed) | drop_effect(op.sources, folder, MK_SHIFT, allowed);
            want = can ? ask_copy_or_move(p, folder, want, can) : DROPEFFECT_NONE;
        }
        *effect = want;
        if (!want) return S_OK;
        op.kind = want & DROPEFFECT_MOVE ? OpKind::MOVE : OpKind::COPY;
        if (op.kind == OpKind::MOVE) std::erase_if(op.sources, [&](const std::wstring &s) { return same_text(parent_path(s), folder); });

        // Windows moves the files itself. Were MOVE reported, the program they came from
        // would delete its originals, so the convention is to report nothing.
        if (op.kind == OpKind::MOVE) {
            *effect = DROPEFFECT_NONE;
            set_dword(data, CFSTR_LOGICALPERFORMEDDROPEFFECT, DROPEFFECT_MOVE);
        }
        set_dword(data, CFSTR_PERFORMEDDROPEFFECT, *effect);

        const bool ours = g_dragging;
        ComPtr<IDataObjectAsyncCapability> async;
        BOOL can_wait = FALSE;
        if (!ours && SUCCEEDED(data->QueryInterface(IID_PPV_ARGS(async.GetAddressOf()))) &&
            SUCCEEDED(async->GetAsyncMode(&can_wait)) && can_wait && SUCCEEDED(async->StartOperation(nullptr))) {
            const DWORD result = *effect;
            g_borrowed[start_op(std::move(op))] = {std::move(async), result};
        } else {
            const uint64_t id = start_op(std::move(op));
            if (!ours) wait_for(id);
        }
        return S_OK;
    }

private:
    DWORD hover(DWORD keys, POINTL pt, DWORD allowed) {
        const POINT screen = {pt.x, pt.y};
        Spot s = find_spot(screen);
        const ULONGLONG now = GetTickCount64();
        if (s.node != spot_.node || s.tab != spot_.tab || s.pane != spot_.pane) since_ = now;
        // Resting on a tab brings it to the front.
        if (s.tab >= 0 && now - since_ > 600) {
            since_ = now + 3600000;
            tab_select(app.panes[s.pane], s.tab);
        }
        // Resting on a folder in the tree opens it.
        if (s.node && now - since_ > 800) {
            since_ = now + 3600000;
            TreeView_Expand(app.tree, s.node, TVE_EXPAND);
        }
        auto_scroll(s.scroll, screen, now);

        // Working it out again for every movement would be slow with many files.
        if (s.folder != spot_.folder || keys != keys_ || allowed != allowed_ || shown_ == ~0u) {
            const DWORD e = drop_effect(files_, s.folder, keys, allowed);
            if (e != shown_ || s.folder != spot_.folder) {
                describe(data_.Get(), e, s.folder);
                set_status(e ? (e & DROPEFFECT_MOVE ? L"Move " : L"Copy ") + with_commas(files_.size()) +
                               (files_.size() == 1 ? L" item to " : L" items to ") + s.folder : status_);
            }
            shown_ = e;
        }
        keys_ = keys;
        allowed_ = allowed;
        mark_row(s.pane, shown_ ? s.row : -1);
        TreeView_SelectDropTarget(app.tree, shown_ ? s.node : nullptr);
        spot_ = std::move(s);
        return shown_;
    }
    void auto_scroll(HWND h, POINT screen, ULONGLONG now) {
        if (!h || now - scrolled_ < 80) return;
        RECT r;
        GetClientRect(h, &r);
        if (HWND header = h != app.tree ? ListView_GetHeader(h) : nullptr; header && shown(header)) {
            RECT hr;
            GetWindowRect(header, &hr);
            r.top += hr.bottom - hr.top;
        }
        ScreenToClient(h, &screen);
        const int edge = scale(22);
        const int way = screen.y < r.top + edge ? -1 : screen.y > r.bottom - edge ? 1 : 0;
        if (!way) return;
        scrolled_ = now;
        if (h == app.tree) SendMessageW(h, WM_VSCROLL, way < 0 ? SB_LINEUP : SB_LINEDOWN, 0);
        else ListView_Scroll(h, 0, way * scale(ListView_GetView(h) == LV_VIEW_DETAILS ? 44 : 60));
    }
    void finish() {
        mark_row(-1, -1);
        TreeView_SelectDropTarget(app.tree, nullptr);
        if (shown_ != ~0u) set_status(status_);
        data_.Reset();
        files_.clear();
        spot_ = Spot();
    }

    ComPtr<IDataObject> data_;
    ComPtr<IDropTargetHelper> helper_;
    std::vector<std::wstring> files_;
    std::wstring status_;                      // to put back afterwards
    Spot      spot_;
    DWORD     shown_ = ~0u, keys_ = 0, allowed_ = 0;
    bool      right_ = false;
    ULONGLONG since_ = 0, scrolled_ = 0;
};
}

static DropTarget &target() {
    static auto *t = new DropTarget();
    return *t;
}

void drops_init() { RegisterDragDrop(app.hwnd, &target()); }
void drops_end() { RevokeDragDrop(app.hwnd); }

// ---- Dragging --------------------------------------------------------------

void drag_files(HWND from, const std::vector<std::wstring> &paths) {
    ComPtr<IDataObject> data;
    if (paths.empty() || g_dragging || FAILED(make_file_data(paths, data.GetAddressOf()))) return;
    g_dragging = true;
    DWORD effect = DROPEFFECT_NONE;
    // The originals are never deleted here, whatever the other program reports: one that
    // moves files does so itself, and one that only copied them must not cost any.
    SHDoDragDrop(from, data.Get(), nullptr, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, &effect);
    g_dragging = false;
}

#ifdef FDB_TEST_HOOKS
// Acts out a drag without a mouse. Text: "x y keys allowed steps|file|file..."; returns the
// effect of hovering, or after a drop the one reported, plus 0x100.
LRESULT drop_rehearsal(const COPYDATASTRUCT *cd) {
    std::wstring text(static_cast<const wchar_t *>(cd->lpData), cd->cbData / sizeof(wchar_t));
    POINTL pt = {};
    DWORD keys = 0, allowed = 0, effect;
    int steps = 0;
    swscanf(text.c_str(), L"%ld %ld %lu %lu %d", &pt.x, &pt.y, &keys, &allowed, &steps);
    std::vector<std::wstring> files;
    for (size_t a = text.find(L'|'); a != std::wstring::npos;) {
        size_t b = text.find(L'|', a + 1);
        files.push_back(text.substr(a + 1, b == std::wstring::npos ? b : b - a - 1));
        a = b;
    }
    ComPtr<IDataObject> data;
    if (FAILED(make_file_data(files, data.GetAddressOf()))) return -1;
    g_dragging = cd->dwData & 1;               // 1 = from this window, 2 = drop, 4 = leave
    effect = allowed;
    target().DragEnter(data.Get(), keys, pt, &effect);
    for (int i = 0; i < steps; ++i) {
        effect = allowed;
        target().DragOver(keys, pt, &effect);
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) dispatch_message(m);
        Sleep(20);
    }
    LRESULT out = static_cast<LRESULT>(effect);
    if (cd->dwData & 2) {
        effect = allowed;
        target().Drop(data.Get(), keys, pt, &effect);
        out = static_cast<LRESULT>(0x100 | effect);
    } else if (cd->dwData & 4) {
        target().DragLeave();
    }
    g_dragging = false;
    return out;
}
#endif
