#include "showfile.h"
#include "explorer.h"
#include "helper.h"
#include "jobs.h"
#include "opening.h"
#include "paths.h"

#include <exdisp.h>
#include <objbase.h>
#include <servprov.h>
#include <shlguid.h>
#include <shlobj.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static HANDLE g_end;                           // set when the window closes
static std::atomic<int> g_count{0};

namespace {
struct Wanted {
    HWND hwnd = nullptr;
    ComPtr<IShellFolder> folder;
    std::vector<std::wstring> paths;
    ULONGLONG at = 0;                          // when the last one was named
};

// What follows does as little as Windows needs to get from the list to SelectItem.
template <class... I>
class Counted : public I... {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
protected:
    virtual ~Counted() = default;
    template <class T> HRESULT give(void **out, T *p) {
        *out = p;
        AddRef();
        return S_OK;
    }
private:
    std::atomic<ULONG> refs_{1};
};

class View final : public Counted<IShellView> {
public:
    explicit View(std::shared_ptr<Wanted> w) : w_(std::move(w)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (!out) return E_POINTER;
        if (id == IID_IUnknown || id == IID_IOleWindow || id == IID_IShellView) return give(out, static_cast<IShellView *>(this));
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND *h) override { return h ? (*h = w_->hwnd, S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG *) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE EnableModeless(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UIActivate(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateViewWindow(IShellView *, LPCFOLDERSETTINGS, IShellBrowser *, RECT *, HWND *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DestroyViewWindow() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentInfo(LPFOLDERSETTINGS f) override {
        if (!f) return E_POINTER;
        *f = {FVM_DETAILS, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SaveViewState() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SelectItem(PCUITEMID_CHILD item, SVSIF how) override {
        w_->at = GetTickCount64();
        if (!item || !(how & SVSI_SELECT)) return S_OK;
        STRRET name;
        PWSTR path = nullptr;
        if (SUCCEEDED(w_->folder->GetDisplayNameOf(item, SHGDN_FORPARSING, &name)) && SUCCEEDED(StrRetToStrW(&name, item, &path)) && path) {
            if (how & SVSI_DESELECTOTHERS) w_->paths.clear();
            if (w_->paths.size() < 10000) w_->paths.emplace_back(path);
        }
        CoTaskMemFree(path);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetItemObject(UINT, REFIID, void **out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
private:
    std::shared_ptr<Wanted> w_;
};

class Window final : public Counted<IWebBrowserApp, IServiceProvider, IShellBrowser> {
public:
    explicit Window(std::shared_ptr<Wanted> w) : w_(std::move(w)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (!out) return E_POINTER;
        if (id == IID_IUnknown || id == IID_IDispatch || id == IID_IWebBrowser || id == IID_IWebBrowserApp) return give(out, static_cast<IWebBrowserApp *>(this));
        if (id == IID_IServiceProvider) return give(out, static_cast<IServiceProvider *>(this));
        if (id == IID_IOleWindow || id == IID_IShellBrowser) return give(out, static_cast<IShellBrowser *>(this));
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // IDispatch
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *n) override { return n ? (*n = 0, S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *) override { return DISP_E_UNKNOWNNAME; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS *, VARIANT *, EXCEPINFO *, UINT *) override { return DISP_E_MEMBERNOTFOUND; }
    // IWebBrowserApp
    HRESULT STDMETHODCALLTYPE GoBack() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoForward() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoHome() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoSearch() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Navigate(BSTR, VARIANT *, VARIANT *, VARIANT *, VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh2(VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Application(IDispatch **d) override { return self(d); }
    HRESULT STDMETHODCALLTYPE get_Parent(IDispatch **d) override { return self(d); }
    HRESULT STDMETHODCALLTYPE get_Container(IDispatch **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Document(IDispatch **d) override { return self(d); }
    HRESULT STDMETHODCALLTYPE get_TopLevelContainer(VARIANT_BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Type(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Left(LONG *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Left(LONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Top(LONG *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Top(LONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Width(LONG *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Width(LONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Height(LONG *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Height(LONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_LocationName(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_LocationURL(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Busy(VARIANT_BOOL *b) override { return no(b); }
    HRESULT STDMETHODCALLTYPE Quit() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ClientToWindow(int *, int *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE PutProperty(BSTR, VARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetProperty(BSTR, VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Name(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_HWND(SHANDLE_PTR *h) override { return h ? (*h = reinterpret_cast<LONG_PTR>(w_->hwnd), S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE get_FullName(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Path(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Visible(VARIANT_BOOL *b) override { return yes(b); }
    HRESULT STDMETHODCALLTYPE put_Visible(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_StatusBar(VARIANT_BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_StatusBar(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_StatusText(BSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_StatusText(BSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_ToolBar(int *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_ToolBar(int) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_MenuBar(VARIANT_BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_MenuBar(VARIANT_BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_FullScreen(VARIANT_BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_FullScreen(VARIANT_BOOL) override { return E_NOTIMPL; }
    // IServiceProvider
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID what, REFIID id, void **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (what == SID_STopLevelBrowser || what == SID_SShellBrowser) return QueryInterface(id, out);
        if (what == SID_SFolderView) {
            ComPtr<IShellView> v;
            v.Attach(new View(w_));
            return v->QueryInterface(id, out);
        }
        return E_NOINTERFACE;
    }
    // IShellBrowser
    HRESULT STDMETHODCALLTYPE GetWindow(HWND *h) override { return h ? (*h = w_->hwnd, S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStatusTextSB(LPCOLESTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnableModelessSB(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE TranslateAcceleratorSB(MSG *, WORD) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE BrowseObject(PCUIDLIST_RELATIVE, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetViewStateStream(DWORD, IStream **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetControlWindow(UINT, HWND *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryActiveShellView(IShellView **v) override { return v ? (*v = new View(w_), S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE OnViewWindowActive(IShellView *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override { return E_NOTIMPL; }
private:
    static HRESULT yes(VARIANT_BOOL *b) { return b ? (*b = VARIANT_TRUE, S_OK) : E_POINTER; }
    static HRESULT no(VARIANT_BOOL *b) { return b ? (*b = VARIANT_FALSE, S_OK) : E_POINTER; }
    HRESULT self(IDispatch **d) { return d ? QueryInterface(IID_IDispatch, reinterpret_cast<void **>(d)) : E_POINTER; }
    std::shared_ptr<Wanted> w_;
};

struct Job {
    HWND hwnd;
    UINT msg;
    std::wstring folder;
};
}

static VARIANT as_variant(PCIDLIST_ABSOLUTE id) {
    VARIANT v;
    VariantInit(&v);
    const UINT n = ILGetSize(id);
    if (SAFEARRAY *a = SafeArrayCreateVector(VT_UI1, 0, n)) {
        void *to;
        if (SUCCEEDED(SafeArrayAccessData(a, &to))) {
            memcpy(to, id, n);
            SafeArrayUnaccessData(a);
        }
        v.vt = VT_ARRAY | VT_UI1;
        v.parray = a;
    }
    return v;
}

static void wait_for_selection(const Job &job) {
    // Explorer keeps the list, and may be slow to answer; that is why this is not on the window's thread.
    ComPtr<IShellWindows> list;
    auto wanted = std::make_shared<Wanted>();
    wanted->hwnd = job.hwnd;
    PIDLIST_ABSOLUTE id = ILCreateFromPathW(job.folder.c_str());
    if (!id || FAILED(SHBindToObject(nullptr, id, nullptr, IID_PPV_ARGS(wanted->folder.GetAddressOf()))) ||
        FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(list.GetAddressOf())))) {
        ILFree(id);
        return;
    }
    ComPtr<IDispatch> window;
    window.Attach(new Window(wanted));
    long pending = 0, cookie = 0;
    VARIANT where = as_variant(id), nothing;
    VariantInit(&nothing);
    // The two calls belong together: this one says which folder, the next which window. Explorer
    // matches them by the window's thread, and only looks at windows that are visible.
    list->RegisterPending(static_cast<long>(GetWindowThreadProcessId(job.hwnd, nullptr)), &where, &nothing, SWC_BROWSER, &pending);
    if (SUCCEEDED(list->Register(window.Get(), static_cast<long>(reinterpret_cast<LONG_PTR>(job.hwnd)), SWC_BROWSER, &cookie))) {
        list->OnNavigate(cookie, &where);
        const ULONGLONG until = GetTickCount64() + 22000;
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            if (now >= until || (wanted->at && now - wanted->at > 150)) break;
            if (MsgWaitForMultipleObjects(1, &g_end, FALSE, wanted->at ? 50 : 1000, QS_ALLINPUT) == WAIT_OBJECT_0) break;
            for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
        }
        list->Revoke(cookie);
    }
    if (pending && pending != cookie) list->Revoke(pending);
    VariantClear(&where);
    CoDisconnectObject(window.Get(), 0);
    ILFree(id);
    if (wanted->paths.empty()) return;
    auto r = std::make_unique<OpenRequest>();
    r->path = wanted->paths[0];
    r->select = true;
    for (size_t i = 1; i < wanted->paths.size(); ++i) r->also.push_back(leaf_name(wanted->paths[i]));
    post_result(job.hwnd, job.msg, 0, std::move(r));
}

static DWORD WINAPI wait_thread(void *arg) {
    const std::unique_ptr<Job> job(static_cast<Job *>(arg));
    // Only then do other programs' requests come here.
    if (ExplorerSwitch(this_program()).is_on() && SUCCEEDED(OleInitialize(nullptr))) {
        wait_for_selection(*job);
        OleUninitialize();
    }
    --g_count;
    return 0;
}

void expect_selection(HWND hwnd, UINT msg, const std::wstring &folder) {
    if (folder.empty()) return;
    if (!g_end) g_end = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_end || g_count >= 16) return;
    ++g_count;
    auto job = std::make_unique<Job>(Job{hwnd, msg, folder});
    Handle t(CreateThread(nullptr, 0, wait_thread, job.get(), 0, nullptr));
    if (t) (void)job.release();
    else --g_count;
}

void end_expecting() {
    if (!g_end) return;
    SetEvent(g_end);
    for (int i = 0; g_count > 0 && i < 50; ++i) Sleep(10);     // to be taken off the list
}
