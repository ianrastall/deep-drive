#include "shellmenu.h"
#include "gui_theme.h"
#include "jobs.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static const wchar_t k_menu_arg[] = L"--internal-menu";
enum { WM_HELPER_ASK = WM_APP + 1, WM_HELPER_SHOW, WM_HELPER_CANCEL };

// What the window sends, one item a line:
//   W                 load the add-ons, for later
//   D X               dark, Shift down
//   Hverb,verb        verbs to hand back
//   Ppath  Ffolder    what it is about
//   1 2               the commands that follow go after Open, after Copy
//   Mflags\tid\ttext  Sflags\ttext  E      a command, a submenu, its end
//   Nwindow           who gets the focus back
//   G                 the end
// The helper answers "ready <window>", then one of "closed", "own <id>", "verb <verb>", "run <verb>".

// ---- The window's side -----------------------------------------------------

struct ShellMenu::Standby {
    HelperProcess helper;
    SRWLOCK pipes = SRWLOCK_INIT;              // one request at a time
    SRWLOCK state = SRWLOCK_INIT;
    bool dead = false, let_go = false;

    bool ensure() {
        Lock l(state);
        if (dead) return false;
        if (!helper.process && !helper.start(this_program(), k_menu_arg, NORMAL_PRIORITY_CLASS)) dead = true;
        return !dead;
    }
    void kill() {
        Lock l(state);
        dead = true;
        if (helper.process && !let_go) TerminateProcess(helper.process.get(), 1);
    }
    void release() {
        Lock l(state);
        dead = let_go = true;
        helper.let_go();
    }
};

std::shared_ptr<ShellMenu::Standby> ShellMenu::standby() {
    Lock l(lock_);
    if (!now_) now_ = std::make_shared<Standby>();
    return now_;
}

void ShellMenu::drop(const std::shared_ptr<Standby> &s) {
    Lock l(lock_);
    if (now_ == s) now_.reset();
}

void ShellMenu::warm() {
    run_in_background([this, s = standby()] {
        Lock l(s->pipes);
        if (s->helper.process) return;
        if (!s->ensure() || !s->helper.write(L"W\nG\n")) drop(s);
    });
}

static void write_menu(HMENU m, std::wstring &out) {
    for (int i = 0, n = m ? GetMenuItemCount(m) : 0; i < n; ++i) {
        wchar_t text[1024] = L"";
        GetMenuStringW(m, static_cast<UINT>(i), text, 1024, MF_BYPOSITION);
        MENUITEMINFOW mi = {};
        mi.cbSize = sizeof(mi);
        mi.fMask = MIIM_STATE | MIIM_FTYPE | MIIM_ID | MIIM_SUBMENU;
        GetMenuItemInfoW(m, static_cast<UINT>(i), TRUE, &mi);
        // These bits mean the same in AppendMenu.
        const UINT flags = (mi.fState & (MFS_GRAYED | MFS_CHECKED)) | (mi.fType & MFT_SEPARATOR);
        if (mi.hSubMenu) {
            out += L"S" + std::to_wstring(flags) + L"\t" + text + L"\n";
            write_menu(mi.hSubMenu, out);
            out += L"E\n";
        } else {
            out += L"M" + std::to_wstring(flags) + L"\t" + std::to_wstring(mi.wID) + L"\t" + text + L"\n";
        }
    }
}

uint64_t ShellMenu::ask(const ShellMenuAsk &a) {
    std::wstring text;
    if (a.dark) text += L"D\n";
    if (a.extended) text += L"X\n";
    text += L"H" + a.handled + L"\nN" + std::to_wstring(reinterpret_cast<uintptr_t>(hwnd_)) + L"\n1\n";
    write_menu(a.after_open, text);
    text += L"2\n";
    write_menu(a.after_copy, text);
    if (a.after_open) DestroyMenu(a.after_open);
    if (a.after_copy) DestroyMenu(a.after_copy);
    if (!a.folder.empty()) text += L"F" + a.folder + L"\n";
    for (const std::wstring &p : a.paths) text += L"P" + p + L"\n";
    text += L"G\n";

    const uint64_t request = ++last_;
    run_in_background([this, s = standby(), request, text = std::move(text), hwnd = hwnd_, msg = msg_] {
        auto tell = [&](MenuEvent e) {
            e.request = request;
            e.pid = s->helper.pid;
            post_result(hwnd, msg, 0, std::make_unique<MenuEvent>(std::move(e)));
        };
        Lock l(s->pipes);
        std::wstring line;
        MenuEvent e;
        bool ok = s->ensure() && s->helper.write(text) && s->helper.read_line(line) && line.starts_with(L"ready ");
        if (ok) {
            e.news = MenuNews::READY;
            e.helper = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(line.c_str() + 6, nullptr, 10)));
            tell(e);
            ok = s->helper.read_line(line);
        }
        if (ok) {
            const size_t space = std::min(line.find(L' '), line.size());
            const std::wstring what = line.substr(0, space);
            e.verb = line.substr(std::min(space + 1, line.size()));
            if (what == L"closed") e.news = MenuNews::CLOSED;
            else if (what == L"own") { e.news = MenuNews::OWN; e.id = static_cast<int>(wcstol(e.verb.c_str(), nullptr, 10)); }
            else if (what == L"verb") e.news = MenuNews::HANDLED;
            else if (what == L"run") e.news = MenuNews::RUNNING;
            else ok = false;
        }
        if (!ok) {
            e.news = MenuNews::FAILED;
            s->kill();
        }
        // It may be busy for a long time, with a window of its own; the next menu gets another.
        if (e.news == MenuNews::RUNNING) s->release();
        if (e.news == MenuNews::RUNNING || !ok) drop(s);
        tell(e);
    });
    return request;
}

void ShellMenu::show(const MenuEvent &r, POINT at) {
    AllowSetForegroundWindow(r.pid);
    PostMessageW(r.helper, WM_HELPER_SHOW, static_cast<WPARAM>(at.x), at.y);
}
void ShellMenu::cancel(const MenuEvent &r) { PostMessageW(r.helper, WM_HELPER_CANCEL, 0, 0); }

void ShellMenu::give_up() {
    std::shared_ptr<Standby> s;
    {
        Lock l(lock_);
        s = std::exchange(now_, nullptr);
    }
    if (s) s->kill();
}
void ShellMenu::end() { give_up(); }

// ---- The helper's side -----------------------------------------------------

namespace {
struct Request {
    bool warm = false, dark = false, extended = false;
    std::wstring handled, folder;
    std::vector<std::wstring> paths;
    std::vector<std::wstring> own[2];          // lines as they came
    HWND window = nullptr;
};

enum : UINT { SHELL_FIRST = 0x2000, SHELL_LAST = 0x7FFF };

struct HelperState {
    HWND hwnd = nullptr;
    HelperProcess pipes;                       // only `from` and `to`
    std::atomic<bool> running{false};
    std::unique_ptr<Request> request;
    ComPtr<IContextMenu>  menu;
    ComPtr<IContextMenu2> menu2;
    ComPtr<IContextMenu3> menu3;
    HMENU popup = nullptr;
} g;
}

static HMENU read_menu(const std::vector<std::wstring> &lines) {
    std::vector<HMENU> stack = {CreatePopupMenu()};
    for (const std::wstring &l : lines) {
        if (l[0] == L'E') {
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        const wchar_t *p = l.c_str() + 1;
        wchar_t *end;
        const UINT flags = wcstoul(p, &end, 10);
        UINT_PTR id = 0;
        if (l[0] == L'M' && *end) id = wcstoul(end + 1, &end, 10);
        const wchar_t *text = *end ? end + 1 : L"";
        if (l[0] == L'S') {
            HMENU sub = CreatePopupMenu();
            AppendMenuW(stack.back(), flags | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), text);
            stack.push_back(sub);
        } else {
            AppendMenuW(stack.back(), flags, id, text);
        }
    }
    return stack[0];
}

static bool is_line(HMENU m, int i) {
    MENUITEMINFOW mi = {};
    mi.cbSize = sizeof(mi);
    mi.fMask = MIIM_FTYPE;
    return GetMenuItemInfoW(m, static_cast<UINT>(i), TRUE, &mi) && (mi.fType & MFT_SEPARATOR);
}

// Moves the items of `from` into `to` at `at`; returns the place after them.
static int move_items(HMENU from, HMENU to, int at) {
    while (GetMenuItemCount(from) > 0) {
        wchar_t text[1024] = L"";
        MENUITEMINFOW mi = {};
        mi.cbSize = sizeof(mi);
        mi.fMask = MIIM_STATE | MIIM_FTYPE | MIIM_ID | MIIM_SUBMENU | MIIM_STRING;
        mi.dwTypeData = text;
        mi.cch = 1024;
        GetMenuItemInfoW(from, 0, TRUE, &mi);
        RemoveMenu(from, 0, MF_BYPOSITION);
        InsertMenuItemW(to, static_cast<UINT>(at++), TRUE, &mi);
    }
    DestroyMenu(from);
    return at;
}

static void tidy_lines(HMENU m) {
    for (int i = GetMenuItemCount(m) - 1; i >= 0; --i) {
        if (is_line(m, i) && (i == 0 || i == GetMenuItemCount(m) - 1 || is_line(m, i - 1))) DeleteMenu(m, static_cast<UINT>(i), MF_BYPOSITION);
    }
}

static std::wstring verb_of(UINT id) {
    if (!g.menu || id < SHELL_FIRST || id > SHELL_LAST) return {};
    wchar_t wide[256] = L"";
    if (SUCCEEDED(g.menu->GetCommandString(id - SHELL_FIRST, GCS_VERBW, nullptr, reinterpret_cast<char *>(wide), 255)) && wide[0]) return wide;
    char narrow[256] = "";
    if (SUCCEEDED(g.menu->GetCommandString(id - SHELL_FIRST, GCS_VERBA, nullptr, narrow, 255)) && narrow[0]) {
        MultiByteToWideChar(CP_ACP, 0, narrow, -1, wide, 256);
        return wide;
    }
    return {};
}

static int find_verb(HMENU m, const wchar_t *verb) {
    for (int i = 0, n = GetMenuItemCount(m); i < n; ++i) {
        const UINT id = GetMenuItemID(m, i);
        if (id != static_cast<UINT>(-1) && !is_line(m, i) && same_text(verb_of(id), verb)) return i;
    }
    return -1;
}

static ComPtr<IContextMenu> menu_for(const Request &r) {
    ComPtr<IContextMenu> menu;
    if (!r.folder.empty()) {
        ComPtr<IShellFolder> folder;
        PIDLIST_ABSOLUTE id = ILCreateFromPathW(r.folder.c_str());
        if (id && SUCCEEDED(SHBindToObject(nullptr, id, nullptr, IID_PPV_ARGS(folder.GetAddressOf())))) {
            folder->CreateViewObject(g.hwnd, IID_PPV_ARGS(menu.GetAddressOf()));
        }
        ILFree(id);
        return menu;
    }
    std::vector<PIDLIST_ABSOLUTE> ids;
    bool all = true, together = true;
    for (const std::wstring &p : r.paths) {
        PIDLIST_ABSOLUTE id = ILCreateFromPathW(p.c_str());
        if (id) ids.push_back(id);
        else all = false;
        if (together && !same_text(parent_path(p), parent_path(r.paths[0]))) together = false;
    }
    // A menu for only some of what is selected would mislead.
    if (all && !ids.empty()) {
        if (together) {
            ComPtr<IShellFolder> folder;
            PCUITEMID_CHILD last;
            std::vector<PCUITEMID_CHILD> children;
            for (PIDLIST_ABSOLUTE id : ids) children.push_back(ILFindLastID(id));
            if (SUCCEEDED(SHBindToParent(ids[0], IID_PPV_ARGS(folder.GetAddressOf()), &last))) {
                folder->GetUIObjectOf(g.hwnd, static_cast<UINT>(children.size()), children.data(), IID_IContextMenu, nullptr,
                                      reinterpret_cast<void **>(menu.GetAddressOf()));
            }
        } else {
            ComPtr<IShellItemArray> items;
            if (SUCCEEDED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()),
                                                            const_cast<PCIDLIST_ABSOLUTE_ARRAY>(ids.data()), items.GetAddressOf()))) {
                items->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(menu.GetAddressOf()));
            }
        }
    }
    for (PIDLIST_ABSOLUTE id : ids) ILFree(id);
    return menu;
}

static void forget_menu() {
    if (g.popup) DestroyMenu(std::exchange(g.popup, nullptr));
    g.menu3.Reset();
    g.menu2.Reset();
    g.menu.Reset();
}

static bool build(const Request &r) {
    forget_menu();
    g.menu = menu_for(r);
    if (!g.menu) return false;
    g.menu.As(&g.menu2);
    g.menu.As(&g.menu3);
    g.popup = CreatePopupMenu();
    UINT how = r.folder.empty() ? CMF_ITEMMENU : CMF_NORMAL;
    if (r.extended) how |= CMF_EXTENDEDVERBS;
    if (r.paths.size() == 1 && (L"," + r.handled + L",").find(L",rename,") != std::wstring::npos) how |= CMF_CANRENAME;
    return SUCCEEDED(g.menu->QueryContextMenu(g.popup, 0, SHELL_FIRST, SHELL_LAST, how));
}

static void add_own(const Request &r) {
    HMENU m = g.popup, first = read_menu(r.own[0]), second = read_menu(r.own[1]);
    if (!r.folder.empty()) {
        AppendMenuW(first, MF_SEPARATOR, 0, nullptr);
        move_items(first, m, 0);
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        move_items(second, m, GetMenuItemCount(m));
    } else {
        int at = find_verb(m, L"copy");
        if (at < 0) {
            at = find_verb(m, L"properties");
            if (at >= 0) InsertMenuW(m, static_cast<UINT>(at--), MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
            else at = GetMenuItemCount(m) - 1;
        }
        move_items(second, m, at + 1);
        at = find_verb(m, L"open");
        if (at >= 0 && GetMenuDefaultItem(m, TRUE, 0) == static_cast<UINT>(-1)) SetMenuDefaultItem(m, static_cast<UINT>(at), TRUE);
        move_items(first, m, at + 1);
    }
    tidy_lines(m);
}

static bool on_screen() {                      // does this process show any window?
    bool open = false;
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId() && h != g.hwnd && IsWindowVisible(h)) *reinterpret_cast<bool *>(lp) = true;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&open));
    return open;
}

static void focus_back(HWND window) {
    if (GetForegroundWindow() == g.hwnd) SetForegroundWindow(window);
}


// Add-ons may go on working after InvokeCommand returns, and hold on to this meanwhile.
static LONG g_holds = 0;

static void carry_out(const Request &r, UINT id, POINT at) {
    std::wstring dir = !r.folder.empty() ? r.folder : parent_path(r.paths[0]);
    const std::string narrow_dir = to_utf8(dir);
    CMINVOKECOMMANDINFOEX ci = {};
    ci.cbSize = sizeof(ci);
    ci.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
    if (GetKeyState(VK_CONTROL) < 0) ci.fMask |= CMIC_MASK_CONTROL_DOWN;
    if (GetKeyState(VK_SHIFT) < 0) ci.fMask |= CMIC_MASK_SHIFT_DOWN;
    ci.hwnd = g.hwnd;
    ci.lpVerb = MAKEINTRESOURCEA(id - SHELL_FIRST);
    ci.lpVerbW = MAKEINTRESOURCEW(id - SHELL_FIRST);
    ci.lpDirectory = dir.empty() ? nullptr : narrow_dir.c_str();
    ci.lpDirectoryW = dir.empty() ? nullptr : dir.c_str();
    ci.nShow = SW_SHOWNORMAL;
    ci.ptInvoke = at;
    ComPtr<IUnknown> hold;
    const LONG before = g_holds;
    SHCreateThreadRef(&g_holds, hold.GetAddressOf());
    SHSetInstanceExplorer(hold.Get());
    SHSetThreadRef(hold.Get());
    g.menu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO *>(&ci));
    SHSetThreadRef(nullptr);
    if (!on_screen()) focus_back(r.window);
    hold.Reset();

    // Stay until everything it started here has finished.
    ULONGLONG quiet_since = GetTickCount64();
    while (GetTickCount64() - quiet_since < 5000) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 200, QS_ALLINPUT);
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (g_holds > before || on_screen()) quiet_since = GetTickCount64();
    }
    ExitProcess(0);                            // without asking add-ons to clean up, which can hang
}

static void show_menu(POINT at) {
    if (!g.request || !g.popup) return;
    const std::unique_ptr<Request> r = std::move(g.request);
    SetWindowPos(g.hwnd, nullptr, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetForegroundWindow(g.hwnd);
    const UINT id = static_cast<UINT>(TrackPopupMenuEx(g.popup, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, g.hwnd, nullptr));
    if (id >= SHELL_FIRST) {
        const std::wstring verb = verb_of(id);
        size_t from = 0;
        bool handled = false;
        const std::wstring list = r->handled + L",";
        for (size_t c; !verb.empty() && (c = list.find(L',', from)) != std::wstring::npos; from = c + 1) {
            handled = handled || same_text(std::wstring_view(list).substr(from, c - from), verb);
        }
        if (!handled) {
            g.running = true;
            g.pipes.write(L"run " + verb + L"\n");
            carry_out(*r, id, at);
            return;
        }
        focus_back(r->window);
        g.pipes.write(L"verb " + verb + L"\n");
    } else {
        focus_back(r->window);
        g.pipes.write(id ? L"own " + std::to_wstring(id) + L"\n" : std::wstring(L"closed\n"));
    }
    forget_menu();
}

static void warm_up() {
    // A file and a folder, which between them load nearly everything.
    Request r;
    const std::wstring exe = this_program();
    for (const std::wstring &p : {exe, parent_path(exe)}) {
        r.paths = {p};
        build(r);
    }
    forget_menu();
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

static void on_request(std::unique_ptr<Request> r) {
    if (r->warm) {
        warm_up();
        return;
    }
    theme_set_dark(r->dark);
#ifdef FDB_TEST_HOOKS
    if (!r->paths.empty() && r->paths[0].ends_with(L"hang.test")) Sleep(INFINITE);
    if (!r->paths.empty() && r->paths[0].ends_with(L"crash.test")) *reinterpret_cast<volatile int *>(16) = 0;
#endif
    if (!build(*r)) {
        ExitProcess(1);                        // the window shows its own menu
    }
    add_own(*r);
    g.request = std::move(r);
    g.pipes.write(L"ready " + std::to_wstring(reinterpret_cast<uintptr_t>(g.hwnd)) + L"\n");
}

static LRESULT CALLBACK helper_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_HELPER_ASK: on_request(take_result<Request>(lp)); return 0;
        case WM_HELPER_SHOW: show_menu({static_cast<LONG>(wp), static_cast<LONG>(lp)}); return 0;
        case WM_HELPER_CANCEL:
            if (!g.request) return 0;
            g.request.reset();
            forget_menu();
            g.pipes.write(L"closed\n");
            return 0;
        // Submenus such as Send To are filled, and some items drawn, by their owners.
        case WM_MENUCHAR: {
            LRESULT out = 0;
            if (g.menu3 && SUCCEEDED(g.menu3->HandleMenuMsg2(msg, wp, lp, &out)) && out) return out;
            break;
        }
        case WM_INITMENUPOPUP:
        case WM_DRAWITEM:
        case WM_MEASUREITEM:
            if (g.menu3) { LRESULT out = 0; g.menu3->HandleMenuMsg2(msg, wp, lp, &out); }
            else if (g.menu2) g.menu2->HandleMenuMsg(msg, wp, lp);
            return msg == WM_INITMENUPOPUP ? 0 : TRUE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI read_requests(void *) {
    auto r = std::make_unique<Request>();
    int own = 0;
    for (std::wstring l; g.pipes.read_line(l);) {
        if (l.empty()) continue;
        const std::wstring rest = l.substr(1);
        switch (l[0]) {
            case L'W': r->warm = true; break;
            case L'D': r->dark = true; break;
            case L'X': r->extended = true; break;
            case L'H': r->handled = rest; break;
            case L'N': r->window = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(rest.c_str(), nullptr, 10))); break;
            case L'F': r->folder = rest; break;
            case L'P': r->paths.push_back(rest); break;
            case L'1': own = 0; break;
            case L'2': own = 1; break;
            case L'M': case L'S': case L'E': r->own[own].push_back(l); break;
            case L'G':
                post_result(g.hwnd, WM_HELPER_ASK, 0, std::move(r));
                r = std::make_unique<Request>();
                break;
        }
    }
    // The window has closed, or no longer needs this helper.
    if (!g.running) ExitProcess(0);
    return 0;
}

bool run_menu_helper(int argc, wchar_t **argv) {
    if (argc != 2 || wcscmp(argv[1], k_menu_arg) != 0) return false;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    g.pipes.from = Handle(GetStdHandle(STD_INPUT_HANDLE));
    g.pipes.to = Handle(GetStdHandle(STD_OUTPUT_HANDLE));
    // Some add-ons print to it.
    SetStdHandle(STD_INPUT_HANDLE, nullptr);
    SetStdHandle(STD_OUTPUT_HANDLE, nullptr);
    SetStdHandle(STD_ERROR_HANDLE, nullptr);
    (void)OleInitialize(nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = helper_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DeepDriveMenu";
    RegisterClassExW(&wc);
    g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Deep Drive", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g.hwnd) return true;
    Handle reader(CreateThread(nullptr, 0, read_requests, nullptr, 0, nullptr));
    for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return true;
}
