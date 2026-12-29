#include "winkey.h"
#include "helper.h"
#include "paths.h"
#include "text.h"

static const wchar_t k_arg[] = L"--win-e", k_class[] = L"DeepDriveWinE", k_value[] = L"Deep Drive Win+E";
static const wchar_t k_run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
enum { WM_WINE_OPEN = WM_APP + 1, WM_WINE_RENEW };
// No keyboard has this key. Win and this one together are a shortcut of our own: pressing it on
// the user's behalf gives us the right to come to the front, and keeps the Start menu closed.
enum { VK_NOBODY = 0xE8 };

static std::wstring command() { return L"\"" + this_program() + L"\" " + k_arg; }

// Its title is the program it belongs to.
static HWND helper_window() { return FindWindowW(k_class, this_program().c_str()); }

static bool start(const std::wstring &line) {
    std::wstring text = line;
    const std::wstring dir = parent_path(this_program());
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(nullptr, text.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool win_e_is_on() {
    std::wstring now(2048, L'\0');
    DWORD n = static_cast<DWORD>(now.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, k_run_key, k_value, RRF_RT_REG_SZ, nullptr, now.data(), &n) != ERROR_SUCCESS) return false;
    return same_text(now.c_str(), command());
}

bool win_e_turn_on() {
    const std::wstring c = command();
    if (RegSetKeyValueW(HKEY_CURRENT_USER, k_run_key, k_value, REG_SZ, c.c_str(), static_cast<DWORD>((c.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) return false;
    if (helper_window() || start(c)) return true;
    win_e_turn_off();
    return false;
}

void win_e_turn_off() {
    if (win_e_is_on()) RegDeleteKeyValueW(HKEY_CURRENT_USER, k_run_key, k_value);
    if (HWND h = helper_window()) PostMessageW(h, WM_CLOSE, 0, 0);
}

void win_e_check() {
    if (!win_e_is_on()) return;
    // Windows drops a keyboard hook without a word if it was ever too slow to answer.
    if (HWND h = helper_window()) PostMessageW(h, WM_WINE_RENEW, 0, 0);
    else start(command());
}

// ---- The background process --------------------------------------------------

static HWND  g_window;
static HHOOK g_hook;
static bool  g_shortcut;
static WinE  g_keys;

static bool is_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// Every key press on the computer waits for this, so it does next to nothing.
static LRESULT CALLBACK on_key(int code, WPARAM wp, LPARAM lp) {
    const auto *k = reinterpret_cast<const KBDLLHOOKSTRUCT *>(lp);
    if (code == HC_ACTION && k->vkCode == 'E') {
        const WinE::Answer a = g_keys.key(k->vkCode, !(k->flags & LLKHF_UP), is_down(VK_LWIN) || is_down(VK_RWIN),
                                          is_down(VK_CONTROL) || is_down(VK_MENU) || is_down(VK_SHIFT));
        if (a == WinE::OPEN) {
            INPUT in[2] = {};
            in[0].type = in[1].type = INPUT_KEYBOARD;
            in[0].ki.wVk = in[1].ki.wVk = VK_NOBODY;
            in[1].ki.dwFlags = KEYEVENTF_KEYUP;
            if (SendInput(2, in, sizeof(INPUT)) != 2 || !g_shortcut) PostMessageW(g_window, WM_WINE_OPEN, 0, 0);
        }
        if (a != WinE::PASS) return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Apart from the window's thread, which may have to wait for a disk.
static DWORD WINAPI watch_keys(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, on_key, GetModuleHandleW(nullptr), 0);
    for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) {
        if (m.message != WM_WINE_RENEW) continue;
        if (g_hook) UnhookWindowsHookEx(g_hook);
        g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, on_key, GetModuleHandleW(nullptr), 0);
    }
    return 0;
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static DWORD keys_thread;
    switch (msg) {
        case WM_CREATE: {
            g_window = hwnd;
            g_shortcut = RegisterHotKey(hwnd, 1, MOD_WIN | MOD_NOREPEAT, VK_NOBODY) != 0;
            Handle t(CreateThread(nullptr, 0, watch_keys, nullptr, 0, &keys_thread));
            return t ? 0 : -1;
        }
        case WM_HOTKEY:
        case WM_WINE_OPEN:
            // The program finds its window by itself, if it is open.
            start(L"\"" + this_program() + L"\"");
            return 0;
        case WM_WINE_RENEW:
            PostThreadMessageW(keys_thread, WM_WINE_RENEW, 0, 0);
            return 0;
        case WM_POWERBROADCAST:
            if (wp == PBT_APMRESUMEAUTOMATIC) PostThreadMessageW(keys_thread, WM_WINE_RENEW, 0, 0);
            return TRUE;
        case WM_DESTROY:
            UnregisterHotKey(hwnd, 1);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool run_win_e_helper(int argc, wchar_t **argv) {
    if (argc != 2 || wcscmp(argv[1], k_arg) != 0) return false;
    if (helper_window()) return true;
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = k_class;
    RegisterClassExW(&wc);
    if (!CreateWindowExW(WS_EX_TOOLWINDOW, k_class, this_program().c_str(), WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr)) return true;
    for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) DispatchMessageW(&m);
    return true;
}
