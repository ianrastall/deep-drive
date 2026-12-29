// The tabs above each pane.
#include "app.h"
#include "gui_theme.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <cstddef>
#include <windowsx.h>

namespace {
struct Strip {
    int   first = 0;                           // the leftmost tab shown, when they do not all fit
    int   hot = -1;                            // under the mouse; tabs.size() = the plus sign, and then the list
    bool  hot_close = false, down_close = false, tracking = false, dragging = false;
    HWND  tip = nullptr;
    std::wstring tip_text;
} g_strips[2];
}
static HFONT g_glyphs;
static int   g_glyph_dpi;

// Older Windows controls refuse the full size. (The SDK's macro for it goes through a null pointer.)
static const UINT k_tip_size = offsetof(TTTOOLINFOW, lpszText) + sizeof(LPWSTR);

int tabs_height() { return scale(28); }

static const TabState &state(const Pane &p, int n) { return n == p.tab ? static_cast<const TabState &>(p) : p.tabs[static_cast<size_t>(n)]; }
static int count(const Pane &p) { return static_cast<int>(p.tabs.size()); }
std::wstring tab_folder(const Pane &p, int n) { return state(p, n).target; }

static std::wstring title(const TabState &t) {
    if (t.dupe) return dupes_title(*t.dupe);
    if (t.has_query()) return L"Search: " + (!t.query.text.empty() ? t.query.text : t.target.empty() ? std::wstring(L"This PC") : leaf_name(t.target));
    return t.target.empty() ? std::wstring(L"This PC") : leaf_name(t.target);
}

// ---- Where they are --------------------------------------------------------

static int strip_width(const Pane &p) {
    RECT r;
    GetClientRect(p.strip, &r);
    return r.right;
}
// Then there is a button that lists them all.
static bool too_many(const Pane &p) { return (strip_width(p) - scale(30)) / std::max(count(p), 1) < scale(72); }
static int buttons_width(const Pane &p) { return scale(too_many(p) ? 58 : 30); }

static int tab_width(const Pane &p) {
    return std::clamp((strip_width(p) - buttons_width(p)) / std::max(count(p), 1), scale(72), scale(190));
}
static int fitting(const Pane &p) {
    return std::max((strip_width(p) - buttons_width(p)) / tab_width(p), 1);
}
static RECT tab_rect(const Pane &p, int n) {
    const int w = tab_width(p), x = (n - g_strips[p.index()].first) * w;
    return {x, scale(2), x + w - scale(2), tabs_height()};
}
static RECT plus_rect(const Pane &p) {
    const int shown = std::min(count(p) - g_strips[p.index()].first, fitting(p)), x = shown * tab_width(p);
    return {x, scale(2), x + scale(26), tabs_height()};
}
static RECT list_rect(const Pane &p) {
    const RECT plus = plus_rect(p);
    return too_many(p) ? RECT{plus.right + scale(2), plus.top, plus.right + scale(28), plus.bottom} : RECT{};
}
static RECT close_rect(const RECT &tab) { return {tab.right - scale(22), tab.top + scale(3), tab.right - scale(3), tab.bottom - scale(4)}; }

int tab_at(const Pane &p, POINT at) {
    const int first = g_strips[p.index()].first;
    for (int i = first, end = std::min(first + fitting(p), count(p)); i < end; ++i) {
        const RECT r = tab_rect(p, i);
        if (PtInRect(&r, at)) return i;
    }
    return -1;
}

static void keep_in_view(Pane &p) {
    Strip &s = g_strips[p.index()];
    const int fit = fitting(p);
    s.first = std::clamp(s.first, std::max(p.tab - fit + 1, 0), p.tab);
    s.first = std::clamp(s.first, 0, std::max(count(p) - fit, 0));
}

void tabs_update(Pane &p) {
    if (!p.strip) return;
    const std::wstring now = title(p);
    if (get_text(p.strip) != now) {
        SetWindowTextW(p.strip, now.c_str());  // for screen readers
        keep_in_view(p);
    }
    if (p.index() == app.active) {
        const std::wstring caption = now + L" - Deep Drive";
        if (get_text(app.hwnd) != caption) SetWindowTextW(app.hwnd, caption.c_str());
    }
    InvalidateRect(p.strip, nullptr, FALSE);
}

// ---- Opening, closing, switching -------------------------------------------

static void swap_in(Pane &p, int n) {
    p.tab = n;
    static_cast<TabState &>(p) = std::exchange(p.tabs[static_cast<size_t>(n)], TabState());
    keep_in_view(p);
    pane_enter(p);
}

void tab_select(Pane &p, int n) {
    if (n < 0 || n >= count(p) || n == p.tab) return;
    pane_leave(p);
    p.tabs[static_cast<size_t>(p.tab)] = std::exchange(static_cast<TabState &>(p), TabState());
    swap_in(p, n);
}

static bool is_full(const Pane &p) {
    if (count(p) < 200) return false;
    set_status(L"This pane already has 200 tabs.");
    return true;
}

void tab_add(Pane &p, TabState t) {
    if (is_full(p)) return;
    t.icons = p.icons;
    p.tabs.insert(p.tabs.begin() + p.tab + 1, std::move(t));
    tab_select(p, p.tab + 1);
    tabs_update(p);
}

void tab_new(Pane &p, const std::wstring &path, const RowKey &select, bool front, bool typed) {
    if (is_full(p)) return;
    TabState t;
    t.target = path;
    t.order = p.dupe ? Order() : p.order;
    t.icons = p.icons;
    t.select = select;
    t.typed = typed;
    t.query.ignore_case = p.query.ignore_case;
    t.query.name_only = p.query.name_only;
    t.query.in_folder = p.query.in_folder;
    // In the background they line up behind the current one, in the order they were opened.
    static int behind[2];
    static int opener[2] = {-1, -1};
    int &b = behind[p.index()];
    if (front || opener[p.index()] != p.tab) b = 0;
    opener[p.index()] = p.tab;
    const int at = std::min(p.tab + 1 + (front ? 0 : b++), count(p));
    p.tabs.insert(p.tabs.begin() + at, std::move(t));
    if (front) tab_select(p, at);
    tabs_update(p);
}

void tab_close(Pane &p, int n) {
    if (n < 0 || n >= count(p)) return;
    if (count(p) == 1) {
        set_status(L"A pane keeps its last tab.");
        return;
    }
    if (state(p, n).dupe) {
        dupes_closed(n == p.tab ? static_cast<TabState &>(p) : p.tabs[static_cast<size_t>(n)]);
    } else {
        app.closed_tabs.emplace_back(p.index(), state(p, n).target);
        if (app.closed_tabs.size() > 30) app.closed_tabs.erase(app.closed_tabs.begin());
    }
    if (n == p.tab) {
        pane_leave(p);
        static_cast<TabState &>(p) = TabState();
        p.tabs.erase(p.tabs.begin() + n);
        swap_in(p, std::min(n, count(p) - 1));
    } else {
        p.tabs.erase(p.tabs.begin() + n);
        if (n < p.tab) p.tab--;
        keep_in_view(p);
    }
    tabs_update(p);
}

void tab_reopen() {
    if (app.closed_tabs.empty()) return;
    const auto [pane, path] = app.closed_tabs.back();
    app.closed_tabs.pop_back();
    set_active_pane(pane);
    tab_new(app.panes[pane], path);
}

void tab_step(Pane &p, int by) { tab_select(p, (p.tab + by + count(p)) % count(p)); }

static void list_menu(Pane &p) {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < count(p); ++i) {
        std::wstring text;                     // "&" would underline the next letter
        for (wchar_t c : title(state(p, i))) text += c == L'&' ? std::wstring(L"&&") : std::wstring(1, c);
        AppendMenuW(m, MF_STRING | (i == p.tab ? MF_CHECKED : 0u), static_cast<UINT_PTR>(i) + 1, text.c_str());
    }
    RECT r = list_rect(p);
    MapWindowPoints(p.strip, nullptr, reinterpret_cast<POINT *>(&r), 2);
    const int id = TrackPopupMenuEx(m, TPM_RETURNCMD, r.left, r.bottom, app.hwnd, nullptr);
    DestroyMenu(m);
    if (id) tab_select(p, id - 1);
}

static void tab_menu(Pane &p, int n, POINT screen) {
    enum { NEW = 1, CLOSE, OTHERS, REOPEN, OTHER_PANE };
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, NEW, L"New Tab\tCtrl+T");
    if (n >= 0) {
        AppendMenuW(m, MF_STRING | (count(p) > 1 && !state(p, n).dupe ? 0u : MF_GRAYED), OTHER_PANE, L"Move to Other Pane");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (count(p) > 1 ? 0u : MF_GRAYED), CLOSE, L"Close Tab\tCtrl+W");
        AppendMenuW(m, MF_STRING | (count(p) > 1 ? 0u : MF_GRAYED), OTHERS, L"Close Other Tabs");
    }
    AppendMenuW(m, MF_STRING | (app.closed_tabs.empty() ? MF_GRAYED : 0u), REOPEN, L"Reopen Closed Tab\tCtrl+Shift+T");
    const int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, app.hwnd, nullptr);
    DestroyMenu(m);
    if (n >= count(p)) return;                 // closed meanwhile
    switch (id) {
        case NEW: tab_new(p, p.target); break;
        case CLOSE: tab_close(p, n); break;
        case OTHERS:
            tab_select(p, n);
            for (int i = count(p) - 1; i >= 0; --i) if (i != p.tab) tab_close(p, i);
            break;
        case REOPEN: tab_reopen(); break;
        case OTHER_PANE: {
            const std::wstring folder = tab_folder(p, n);
            tab_close(p, n);
            app.closed_tabs.pop_back();
            set_active_pane(1 - p.index());
            tab_new(app.pane(), folder);
            break;
        }
    }
}

// ---- The control -----------------------------------------------------------

static void fill(HDC hdc, const RECT &r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(hdc, &r, b);
    DeleteObject(b);
}

static void glyph(HDC hdc, RECT r, wchar_t g, COLORREF c) {
    if (g_glyph_dpi != app.dpi) {
        if (g_glyphs) DeleteObject(g_glyphs);
        g_glyphs = CreateFontW(-scale(10), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        g_glyph_dpi = app.dpi;
    }
    HGDIOBJ old = SelectObject(hdc, g_glyphs);
    SetTextColor(hdc, c);
    DrawTextW(hdc, &g, 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static void paint(const Pane &p, HDC hdc) {
    const theme_colors_t *c = theme_colors();
    const Strip &s = g_strips[p.index()];
    RECT all;
    GetClientRect(p.strip, &all);
    FillRect(hdc, &all, theme_window_brush());
    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old = SelectObject(hdc, app.font_ui);
    for (int i = s.first, end = std::min(s.first + fitting(p), count(p)); i < end; ++i) {
        RECT r = tab_rect(p, i);
        const bool current = i == p.tab, hot = i == s.hot;
        if (current || hot) fill(hdc, r, current ? c->field : c->hot);
        if (!current && !hot) fill(hdc, {r.right, r.top + scale(7), r.right + 1, r.bottom - scale(7)}, c->hot);
        RECT t = {r.left + scale(9), r.top, r.right - scale(current || hot ? 24 : 6), r.bottom};
        SetTextColor(hdc, current ? c->text : c->text_dim);
        const std::wstring text = title(state(p, i));
        DrawTextW(hdc, text.c_str(), static_cast<int>(text.size()), &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        if ((current || hot) && count(p) > 1) {
            const RECT x = close_rect(r);
            if (hot && s.hot_close) fill(hdc, x, c->selected_dim);
            glyph(hdc, x, 0xE8BB, c->text);
        }
    }
    const RECT plus = plus_rect(p);
    if (s.hot == count(p)) fill(hdc, plus, c->hot);
    glyph(hdc, plus, 0xE710, c->text);
    if (too_many(p)) {
        const RECT list = list_rect(p);
        if (s.hot == count(p) + 1) fill(hdc, list, c->hot);
        glyph(hdc, list, 0xE70D, c->text);
    }
    SelectObject(hdc, old);
}

static void set_hot(Pane &p, int hot, bool on_close) {
    Strip &s = g_strips[p.index()];
    if (s.hot == hot && s.hot_close == on_close) return;
    if (s.hot != hot && s.tip) {
        s.tip_text = hot < 0 ? L"" : hot > count(p) ? L"All tabs" : hot == count(p) ? L"New tab (Ctrl+T)" : tab_folder(p, hot).empty() ? L"This PC" : tab_folder(p, hot);
        TTTOOLINFOW t = {};
        t.cbSize = k_tip_size;
        t.hwnd = p.strip;
        t.lpszText = s.tip_text.data();
        SendMessageW(s.tip, TTM_POP, 0, 0);
        SendMessageW(s.tip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&t));
    }
    s.hot = hot;
    s.hot_close = on_close;
    InvalidateRect(p.strip, nullptr, FALSE);
}

static bool over_close(const Pane &p, int n, POINT at) {
    const RECT x = close_rect(tab_rect(p, n));
    return count(p) > 1 && PtInRect(&x, at);
}

static LRESULT CALLBACK strip_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Pane &p = app.panes[GetWindowLongPtrW(hwnd, GWLP_USERDATA) ? 1 : 0];
    Strip &s = g_strips[p.index()];
    const POINT at = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    if (p.strip != hwnd) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps), mem = CreateCompatibleDC(hdc);
            RECT r;
            GetClientRect(hwnd, &r);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, r.right, r.bottom);
            HGDIOBJ old = SelectObject(mem, bmp);
            paint(p, mem);
            BitBlt(hdc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            keep_in_view(p);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE: {
            if (!s.tracking) {
                TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
                s.tracking = TrackMouseEvent(&t) != 0;
            }
            const int n = tab_at(p, at);
            if (s.dragging && (wp & MK_LBUTTON) && n >= 0 && n != p.tab) {
                // Past its middle, so that tabs do not swap back and forth.
                const RECT r = tab_rect(p, n);
                if (n > p.tab ? at.x > (r.left + r.right) / 2 : at.x < (r.left + r.right) / 2) {
                    const int step = n > p.tab ? 1 : -1;
                    while (p.tab != n) {
                        std::swap(p.tabs[static_cast<size_t>(p.tab)], p.tabs[static_cast<size_t>(p.tab + step)]);
                        p.tab += step;
                    }
                }
            }
            const RECT plus = plus_rect(p), list = list_rect(p);
            set_hot(p, n >= 0 ? n : PtInRect(&plus, at) ? count(p) : PtInRect(&list, at) ? count(p) + 1 : -1, n >= 0 && over_close(p, n, at));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE:
            s.tracking = false;
            set_hot(p, -1, false);
            return 0;
        case WM_LBUTTONDOWN: {
            const int n = tab_at(p, at);
            const RECT plus = plus_rect(p), list = list_rect(p);
            set_active_pane(p.index());
            s.down_close = n >= 0 && over_close(p, n, at);
            if (n >= 0 && !s.down_close) {
                tab_select(p, n);
                s.dragging = true;
                SetCapture(hwnd);
            } else if (n < 0 && PtInRect(&plus, at)) {
                tab_new(p, p.target);
            } else if (n < 0 && PtInRect(&list, at)) {
                list_menu(p);
            }
            SetFocus(p.list);
            return 0;
        }
        case WM_LBUTTONUP: {
            const int n = tab_at(p, at);
            if (s.dragging) ReleaseCapture();
            if (std::exchange(s.down_close, false) && n >= 0 && over_close(p, n, at)) tab_close(p, n);
            return 0;
        }
        case WM_CAPTURECHANGED:
            s.dragging = false;
            return 0;
        case WM_LBUTTONDBLCLK:
            if (tab_at(p, at) < 0) tab_new(p, p.target);
            else return strip_proc(hwnd, WM_LBUTTONDOWN, wp, lp);
            return 0;
        case WM_MBUTTONUP:
            if (const int n = tab_at(p, at); n >= 0) tab_close(p, n);
            return 0;
        case WM_MOUSEWHEEL:
            s.first = std::clamp(s.first + (GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1), 0, std::max(count(p) - fitting(p), 0));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CONTEXTMENU: {
            POINT c = at;
            ScreenToClient(hwnd, &c);
            set_active_pane(p.index());
            tab_menu(p, tab_at(p, c), at);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void tabs_create(Pane &p) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = strip_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DeepDriveTabs";
    RegisterClassExW(&wc);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, app.hwnd,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PANE_BASE + p.index() * PANE_ID_STRIDE + PANE_TABS)), inst, nullptr);
    SetWindowLongPtrW(h, GWLP_USERDATA, p.index());
    p.strip = h;
    Strip &s = g_strips[p.index()];
    s.tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                            CW_USEDEFAULT, CW_USEDEFAULT, app.hwnd, nullptr, inst, nullptr);
    TTTOOLINFOW t = {};
    t.cbSize = k_tip_size;
    t.uFlags = TTF_SUBCLASS;
    t.hwnd = h;
    t.rect = {0, 0, 32000, 200};
    t.lpszText = s.tip_text.data();
    SendMessageW(s.tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&t));
}
