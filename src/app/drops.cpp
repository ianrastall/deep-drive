#include "drops.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <shlobj.h>

HGLOBAL make_hdrop(const std::vector<std::wstring> &paths) {
    std::wstring list;
    for (const std::wstring &f : paths) {
        list += f;
        list += L'\0';
    }
    list += L'\0';
    const size_t bytes = list.size() * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GHND, sizeof(DROPFILES) + bytes);
    if (!mem) return nullptr;
    auto *d = static_cast<DROPFILES *>(GlobalLock(mem));
    d->pFiles = sizeof(DROPFILES);
    d->fWide = TRUE;
    memcpy(d + 1, list.data(), bytes);
    GlobalUnlock(mem);
    return mem;
}

std::vector<std::wstring> read_hdrop(HGLOBAL mem) {
    std::vector<std::wstring> out;
    auto drop = static_cast<HDROP>(mem);
    const UINT n = drop ? DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) : 0;
    for (UINT i = 0; i < n; ++i) {
        std::wstring f(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
        f.resize(DragQueryFileW(drop, i, f.data(), static_cast<UINT>(f.size())));
        // Only full paths: anything else would mean something different here than it did there.
        std::wstring clean;
        if (clean_typed_path(f, clean) && !clean.empty()) out.push_back(std::move(clean));
    }
    return out;
}

static FORMATETC format(UINT id) { return {static_cast<CLIPFORMAT>(id), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}; }

static HRESULT set_data(IDataObject *data, UINT id, HGLOBAL mem) {
    if (!mem) return E_OUTOFMEMORY;
    FORMATETC f = format(id);
    STGMEDIUM m = {};
    m.tymed = TYMED_HGLOBAL;
    m.hGlobal = mem;
    HRESULT hr = data->SetData(&f, &m, TRUE);
    if (FAILED(hr)) GlobalFree(mem);
    return hr;
}

HRESULT make_file_data(const std::vector<std::wstring> &paths, IDataObject **out) {
    // Windows' own, because it stores whatever the drag picture and the target add to it.
    HRESULT hr = SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(out));
    if (FAILED(hr)) return hr;
    hr = set_data(*out, CF_HDROP, make_hdrop(paths));
    if (FAILED(hr)) {
        (*out)->Release();
        *out = nullptr;
    }
    return hr;
}

bool has_files(IDataObject *data) {
    FORMATETC f = format(CF_HDROP);
    return data && data->QueryGetData(&f) == S_OK;
}

std::vector<std::wstring> files_in(IDataObject *data) {
    FORMATETC f = format(CF_HDROP);
    STGMEDIUM m = {};
    if (!data || FAILED(data->GetData(&f, &m))) return {};
    std::vector<std::wstring> out;
    if (m.tymed == TYMED_HGLOBAL) out = read_hdrop(m.hGlobal);
    ReleaseStgMedium(&m);
    return out;
}

void set_dword(IDataObject *data, const wchar_t *name, DWORD value) {
    HGLOBAL mem = GlobalAlloc(GHND, sizeof(DWORD));
    if (!mem) return;
    *static_cast<DWORD *>(GlobalLock(mem)) = value;
    GlobalUnlock(mem);
    set_data(data, RegisterClipboardFormatW(name), mem);
}

static bool is_or_contains(const std::wstring &outer, const std::wstring &inner) {
    if (inner.size() < outer.size() || !same_text(std::wstring_view(inner).substr(0, outer.size()), outer)) return false;
    return inner.size() == outer.size() || outer.back() == L'\\' || inner[outer.size()] == L'\\';
}

DWORD drop_effect(const std::vector<std::wstring> &files, const std::wstring &folder, DWORD keys, DWORD allowed) {
    if (folder.empty() || files.empty()) return DROPEFFECT_NONE;
    bool same_drive = true, all_here = true;
    const std::wstring_view root = std::wstring_view(folder).substr(0, root_length(folder));
    for (const std::wstring &f : files) {
        if (f.empty() || is_or_contains(f, folder)) return DROPEFFECT_NONE;      // into itself
        if (!same_text(std::wstring_view(f).substr(0, root_length(f)), root)) same_drive = false;
        if (all_here && !same_text(parent_path(f), folder)) all_here = false;
    }
    const bool ctrl = keys & MK_CONTROL, shift = keys & MK_SHIFT;
    if ((ctrl && shift) || (keys & MK_ALT)) return DROPEFFECT_NONE;              // shortcuts: not supported
    if (ctrl) return allowed & DROPEFFECT_COPY;
    // Dropped where it already is: most likely a slip of the hand.
    if (all_here) return DROPEFFECT_NONE;
    if (shift) return allowed & DROPEFFECT_MOVE;
    const DWORD first = same_drive ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    return allowed & first ? first : allowed & (DROPEFFECT_COPY | DROPEFFECT_MOVE);
}
