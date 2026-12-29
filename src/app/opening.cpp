#include "opening.h"
#include "helper.h"
#include "paths.h"
#include "text.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

static const ULONG_PTR k_open_message = 0x44445031;    // "DDP1"
static Handle g_turn;

static bool starts_with(std::wstring_view s, std::wstring_view with) { return s.size() >= with.size() && same_text(s.substr(0, with.size()), with); }

// Downloads, shell:Downloads, file:///D:/x ... as a path. Reads the registry, and maybe the disk.
static std::wstring real_path(const std::wstring &name) {
    std::wstring out;
    if (starts_with(name, L"file:")) {
        std::wstring p(32768, L'\0');
        DWORD n = static_cast<DWORD>(p.size());
        if (SUCCEEDED(PathCreateFromUrlW(name.c_str(), p.data(), &n, 0)) && clean_typed_path(p.c_str(), out)) return out;
        return {};
    }
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE id = nullptr;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHParseDisplayName(name.c_str(), nullptr, &id, 0, nullptr)) && id &&
        SUCCEEDED(SHGetNameFromIDList(id, SIGDN_FILESYSPATH, &p)) && p) clean_typed_path(p, out);
    CoTaskMemFree(p);
    CoTaskMemFree(id);
    if (SUCCEEDED(com)) CoUninitialize();
    return out;
}

static bool is_this_pc(std::wstring_view s) {
    return same_text(s, L"This PC") || starts_with(s, L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") || same_text(s, L"shell:MyComputerFolder");
}

OpenRequest read_open_args(int argc, wchar_t *const *argv) {
    OpenRequest r;
    std::wstring name;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--new-window") { r.new_window = true; continue; }
        if (a == L"--select") { r.select = true; continue; }
        // "/select,D:\x" or "/select, D:\x", and the older /e /n /root
        while (a.size() > 1 && a[0] == L'/' && a[1] != L'/') {
            const size_t comma = a.find(L',');
            const std::wstring_view what = std::wstring_view(a).substr(0, comma);
            if (same_text(what, L"/select")) r.select = true;
            else if (!same_text(what, L"/root") && !same_text(what, L"/e") && !same_text(what, L"/n") && !same_text(what, L"/separate")) break;
            a.erase(0, comma == std::wstring::npos ? a.size() : comma + 1);
        }
        if (!a.empty() && name.empty()) name = a;
    }
    const size_t from = name.find_first_not_of(L" \""), to = name.find_last_not_of(L" \"");
    name = from == std::wstring::npos ? std::wstring() : name.substr(from, to - from + 1);
    if (name.empty() || is_this_pc(name)) {
        r.select = false;
        return r;
    }
    if (clean_typed_path(name, r.path) && !r.path.empty()) return r;
    if (starts_with(name, L"shell:") || starts_with(name, L"::") || starts_with(name, L"file:")) {
        r.path = real_path(name);
        if (r.path.empty()) r.for_explorer = name;
        return r;
    }
    std::wstring full(32768, L'\0');           // from the folder this was started in
    full.resize(GetFullPathNameW(name.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr));
    if (!clean_typed_path(full, r.path)) r.path.clear();
    return r;
}

// ---- From one copy to the other --------------------------------------------

static std::wstring program_of(DWORD pid) {
    Handle p(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    std::wstring s(32768, L'\0');
    DWORD n = static_cast<DWORD>(s.size());
    if (!p || !QueryFullProcessImageNameW(p.get(), 0, s.data(), &n)) return {};
    s.resize(n);
    return s;
}

static HWND open_window(DWORD &pid) {
    struct Find { std::wstring program; HWND found; DWORD pid; } f = {program_of(GetCurrentProcessId()), nullptr, 0};
    // Windows come topmost first, so this is the one used last.
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto *to = reinterpret_cast<Find *>(lp);
        wchar_t cls[32] = L"";
        if (!GetClassNameW(h, cls, 32) || lstrcmpW(cls, L"FileDBMainWindow") != 0) return TRUE;
        GetWindowThreadProcessId(h, &to->pid);
        if (!same_text(program_of(to->pid), to->program)) return TRUE;
        to->found = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&f));
    pid = f.pid;
    return f.found;
}

bool hand_over(const OpenRequest &r) {
    // Several folders opened together start several copies at once: the first makes the window.
    std::wstring name = this_program();
    for (wchar_t &c : name) if (c == L'\\') c = L'/';
    CharLowerW(name.data());
    if (name.size() > 200) name.erase(0, name.size() - 200);
    g_turn = Handle(CreateMutexW(nullptr, FALSE, (L"Local\\DeepDrive:" + name).c_str()));
    if (g_turn) WaitForSingleObject(g_turn.get(), 10000);
    if (r.new_window) return false;

    DWORD pid = 0;
    HWND h = open_window(pid);
    if (!h) return false;
    AllowSetForegroundWindow(pid);
    std::wstring text = std::wstring(r.select ? L"1" : L"0") + r.path;
    COPYDATASTRUCT cd = {k_open_message, static_cast<DWORD>(text.size() * sizeof(wchar_t)), text.data()};
    DWORD_PTR answer = 0;
    const bool ok = SendMessageTimeoutW(h, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cd), SMTO_ABORTIFHUNG, 3000, &answer) && answer == 1;
    if (ok) release_turn();
    return ok;                                 // a window that hangs must not keep folders from opening
}

void release_turn() {
    if (g_turn) ReleaseMutex(g_turn.get());
    g_turn.reset();
}

bool read_handed_over(const COPYDATASTRUCT *cd, OpenRequest &r) {
    if (!cd || cd->dwData != k_open_message || cd->cbData < sizeof(wchar_t) || cd->cbData > 80000 || cd->cbData % sizeof(wchar_t)) return false;
    const std::wstring_view text(static_cast<const wchar_t *>(cd->lpData), cd->cbData / sizeof(wchar_t));
    r.select = text[0] == L'1';
    return clean_typed_path(text.substr(1), r.path);
}
