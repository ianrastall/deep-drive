#include "details.h"

#include <algorithm>
#include <objbase.h>
#include <propsys.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static const wchar_t k_details_arg[] = L"--internal-details", k_properties_arg[] = L"--internal-properties";
std::wstring DetailsReader::program;

// ---- This side -------------------------------------------------------------

bool DetailsReader::start() {
    return helper_.start(program.empty() ? this_program() : program, k_details_arg, BELOW_NORMAL_PRIORITY_CLASS);
}

std::vector<std::wstring> DetailsReader::read(const std::wstring &path, const std::vector<std::wstring> &properties, DWORD timeout_ms) {
    std::vector<std::wstring> out(properties.size());
    Lock l(lock_);
    if (properties.empty() || (!helper_.process && !start())) return out;
    std::wstring ask;
    for (const std::wstring &p : properties) ask += p + L"\t";
    ask += path + L"\n";
    DWORD n = 0;
    std::wstring got;
    bool ok = WriteFile(helper_.to.get(), ask.data(), static_cast<DWORD>(ask.size() * sizeof(wchar_t)), &n, nullptr) != 0;
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (ok && (got.empty() || got.back() != L'\n')) {
        DWORD ready = 0;
        if (!PeekNamedPipe(helper_.from.get(), nullptr, 0, nullptr, &ready, nullptr)) { ok = false; break; }
        if (ready < sizeof(wchar_t)) {
            if (GetTickCount64() > end) { ok = false; break; }
            WaitForSingleObject(helper_.process.get(), 1);
            continue;
        }
        size_t at = got.size();
        got.resize(at + ready / sizeof(wchar_t));
        ok = ReadFile(helper_.from.get(), got.data() + at, static_cast<DWORD>((got.size() - at) * sizeof(wchar_t)), &n, nullptr) != 0;
        got.resize(at + n / sizeof(wchar_t));
    }
    if (!ok) {
        helper_.stop();                        // a fresh one starts for the next file
        return out;
    }
    got.pop_back();
    size_t at = 0;
    for (std::wstring &v : out) {
        size_t tab = got.find(L'\t', at);
        v = got.substr(at, tab == std::wstring::npos ? tab : tab - at);
        if (tab == std::wstring::npos) break;
        at = tab + 1;
    }
    return out;
}

// ---- The helper's side -----------------------------------------------------

static std::wstring property_text(IPropertyStore *store, const std::wstring &name) {
    PROPERTYKEY key;
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring out;
    PWSTR text = nullptr;
    if (SUCCEEDED(PSGetPropertyKeyFromName(name.c_str(), &key)) && SUCCEEDED(store->GetValue(key, &v)) &&
        v.vt != VT_EMPTY && SUCCEEDED(PSFormatForDisplayAlloc(key, v, PDFF_DEFAULT, &text)) && text) {
        for (const wchar_t *p = text; *p; ++p) {
            // Windows adds invisible direction marks to dates and dimensions.
            if (*p == 0x200E || *p == 0x200F || (*p >= 0x202A && *p <= 0x202E)) continue;
            out += *p < L' ' ? L' ' : *p;
        }
        CoTaskMemFree(text);
    }
    PropVariantClear(&v);
    return out;
}

bool run_details_helper(int argc, wchar_t **argv) {
    if (argc != 2 || wcscmp(argv[1], k_details_arg) != 0) return false;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::wstring line;
    wchar_t buf[4096];
    DWORD n;
    while (ReadFile(in, buf, sizeof(buf), &n, nullptr) && n > 0) {
        line.append(buf, n / sizeof(wchar_t));
        size_t end;
        while ((end = line.find(L'\n')) != std::wstring::npos) {
            const std::wstring ask = line.substr(0, end);
            line.erase(0, end + 1);
            const std::wstring path = ask.substr(ask.rfind(L'\t') + 1);
            ComPtr<IPropertyStore> store;
            HRESULT hr = SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_BESTEFFORT, IID_PPV_ARGS(store.GetAddressOf()));
            std::wstring answer;
            size_t at = 0;
            for (size_t tab; (tab = ask.find(L'\t', at)) != std::wstring::npos; at = tab + 1) {
                if (at) answer += L'\t';
                if (SUCCEEDED(hr)) answer += property_text(store.Get(), ask.substr(at, tab - at));
            }
            answer += L'\n';
            DWORD wrote;
            if (!WriteFile(out, answer.data(), static_cast<DWORD>(answer.size() * sizeof(wchar_t)), &wrote, nullptr)) return true;
        }
    }
    return true;
}

bool show_properties(const std::vector<std::wstring> &paths) {
    std::wstring args = k_properties_arg;
    for (const std::wstring &p : paths) args += quoted_arg(p);
    if (paths.empty() || args.size() > 30000) return false;
    const std::wstring exe = this_program();
    std::wstring cmd = quoted_arg(exe).substr(1) + L" " + args;
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool run_properties_helper(int argc, wchar_t **argv) {
    if (argc < 3 || wcscmp(argv[1], k_properties_arg) != 0) return false;
    (void)OleInitialize(nullptr);
    if (argc == 3) {
        SHObjectProperties(nullptr, SHOP_FILEPATH, argv[2], nullptr);
    } else {
        std::vector<PIDLIST_ABSOLUTE> ids;
        for (int i = 2; i < argc; ++i) if (PIDLIST_ABSOLUTE id = ILCreateFromPathW(argv[i])) ids.push_back(id);
        ComPtr<IShellItemArray> items;
        ComPtr<IDataObject> data;
        if (!ids.empty() &&
            SUCCEEDED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()), const_cast<PCIDLIST_ABSOLUTE_ARRAY>(ids.data()), items.GetAddressOf())) &&
            SUCCEEDED(items->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(data.GetAddressOf())))) {
            SHMultiFileProperties(data.Get(), 0);
        }
        for (PIDLIST_ABSOLUTE id : ids) ILFree(id);
    }
    // The window belongs to another thread of this process; leave when it closes.
    const ULONGLONG started = GetTickCount64();
    for (ULONGLONG seen = 0;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 200, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        bool open = false;
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId() && IsWindowVisible(h)) *reinterpret_cast<bool *>(lp) = true;
            return TRUE;
        }, reinterpret_cast<LPARAM>(&open));
        const ULONGLONG now = GetTickCount64();
        if (open) seen = now;
        else if (seen ? now - seen > 500 : now - started > 20000) break;
    }
    return true;
}
