// The drives and the Recycle Bin, always in view: at the top right, or in a narrow window
// in a row of their own. Free space is asked for every few seconds.
#include "app.h"
#include "gui_theme.h"
#include "space.h"
#include "text.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <shlobj.h>
#include <windowsx.h>

namespace {
struct Tile {
    DriveInfo info;
    DriveSpace now;
    bool asked = false;                        // an answer is on its way
};
enum class Then { SHOW, ASK };
struct SpaceNews {
    std::vector<DriveSpace> drives;
    bool bins = false;
    Then then = Then::SHOW;                    // ASK: whether to empty these bins
};
}
static std::vector<Tile> g_tiles;
static bool      g_loaded;                     // the drives are known
static TileGrid  g_grid;
static int       g_tile_h, g_expected;
static int       g_hot = -1;                   // tile under the mouse; g_tiles.size() = the Recycle Bin
static bool      g_hot_button, g_tracking;
static int       g_down = -1;
static bool      g_down_button;
static ULONGLONG g_bins_at;
static unsigned  g_ticks;
static HWND      g_tip;
static std::wstring g_tip_text;
static HFONT     g_small;
static int       g_small_dpi;
static int       g_bin_icon[2] = {-1, -1};     // empty, full
static ULONG     g_notify;
static bool      g_asking;                     // whether to empty the bin

static const UINT k_tip_size = offsetof(TTTOOLINFOW, lpszText) + sizeof(LPWSTR);

static bool is_disc(const DriveInfo &d) { return d.type == L"Disc"; }
static bool is_network(const DriveInfo &d) { return d.type == L"Network"; }
static int  bin_tile() { return static_cast<int>(g_tiles.size()); }

static DriveSpace bin_total() {
    DriveSpace t;
    for (const Tile &x : g_tiles) {
        t.bin_read = t.bin_read || x.now.bin_read;
        t.bin_items += x.now.bin_items;
        t.bin_bytes += x.now.bin_bytes;
    }
    return t;
}
bool bin_has_items() { return bin_total().bin_items > 0; }

// ---- Asking ----------------------------------------------------------------

static void ask(std::vector<std::wstring> roots, bool bins, Then then = Then::SHOW) {
    if (roots.empty()) return;
    run_in_background([hwnd = app.hwnd, roots = std::move(roots), bins, then] {
        auto n = std::make_unique<SpaceNews>();
        n->drives = read_space(roots, bins);
        n->bins = bins;
        n->then = then;
        post_result(hwnd, WM_APP_SPACE, 0, std::move(n));
    });
}

// `slow`: also those that seldom change, or may take long to answer.
static void ask_all(bool bins, bool slow) {
    std::vector<std::wstring> local;
    bool busy = false;
    for (Tile &t : g_tiles) {
        // Windows tells when a disc is put in. Asking would only make the drive work.
        if (is_disc(t.info)) continue;
        if (is_network(t.info)) {
            // One by one, as a server that is gone can take most of a minute.
            if (slow && !t.asked) {
                t.asked = true;
                ask({t.info.root}, false);
            }
            continue;
        }
        busy = busy || t.asked;
        if (t.now.total != FDB_SIZE_UNKNOWN || slow) local.push_back(t.info.root);
    }
    if (busy && !bins) return;
    for (Tile &t : g_tiles) if (std::find(local.begin(), local.end(), t.info.root) != local.end()) t.asked = true;
    if (bins) g_bins_at = GetTickCount64();
    ask(std::move(local), bins);
}

void drives_refresh() { ask_all(true, false); }

void drives_on_timer() {
    if (IsIconic(app.hwnd)) return;
    ask_all(false, ++g_ticks % 10 == 0);
}

void drives_on_activate() {
    // Another program may have emptied the bin, or filled it.
    if (GetTickCount64() - g_bins_at > 5000) ask_all(true, false);
}

void drives_on_bin_changed() {
    // Deleting many files tells of each, so wait until it is quiet.
    SetTimer(app.hwnd, IDT_BIN, 700, nullptr);
}

// ---- Emptying --------------------------------------------------------------

void bin_empty(const std::wstring &root) {
    if (!app.running.empty()) {
        set_status(L"The Recycle Bin can be emptied once the files being copied, moved or deleted are done.");
        return;
    }
    std::vector<std::wstring> roots;
    for (const Tile &t : g_tiles) {
        if (!is_network(t.info) && !is_disc(t.info) && (root.empty() || t.info.root == root)) roots.push_back(t.info.root);
    }
    if (roots.empty() || std::exchange(g_asking, true)) return;
    // What the question says has to be what is there now.
    ask(std::move(roots), true, Then::ASK);
}

static void question(const SpaceNews &n) {
    const std::wstring q = empty_question(n.drives);
    if (q.empty()) {
        set_status(L"The Recycle Bin is empty.");
        return;
    }
    if (MessageBoxW(app.hwnd, q.c_str(), L"Empty Recycle Bin", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    if (!app.running.empty()) {                // begun by a drag while the question was open
        set_status(L"Not emptied, as files are being copied, moved or deleted.");
        return;
    }
    FileOp op;
    op.kind = OpKind::EMPTY_BIN;
    op.pane = app.active;
    for (const DriveSpace &s : n.drives) if (s.bin_read && s.bin_items > 0) {
        op.sources.push_back(s.root);
        op.bytes += s.bin_bytes;
        op.items += s.bin_items;
    }
    start_op(std::move(op));
}

// ---- What is known ---------------------------------------------------------

static void show_text() {
    std::wstring s;                            // for screen readers
    for (const Tile &t : g_tiles) s += t.info.label + L": " + room_text(t.now.avail, t.now.total) + L"; ";
    const DriveSpace b = bin_total();
    s += L"Recycle Bin: " + bin_text(b.bin_items, b.bin_bytes);
    if (get_text(app.drivebar) != s) SetWindowTextW(app.drivebar, s.c_str());
    InvalidateRect(app.drivebar, nullptr, FALSE);
}

static void set_room(Tile &t, uint64_t avail, uint64_t total) {
    t.now.avail = avail;
    t.now.total = t.info.total = total;
    t.info.free_text = total == FDB_SIZE_UNKNOWN ? is_network(t.info) ? std::wstring() : std::wstring(L"Not ready") : size_text(avail) + L" free";
}

// The panes and the status bar say the same as the tiles.
static void tell_panes() {
    std::vector<DriveInfo> drives;
    for (const Tile &t : g_tiles) drives.push_back(t.info);
    bool bars = false;
    for (Pane &p : app.panes) {
        if (p.rows && p.rows->kind == Listing::DRIVES && !p.busy && !GetCapture()) {
            ListingPtr rows = make_drive_listing(drives, p.rows->order);
            std::wstring x, y;
            bool same = rows->count() == p.rows->count();
            for (uint32_t i = 0; same && i < rows->count(); ++i) {
                const RowView a = rows->row(i, x), b = p.rows->row(i, y);
                same = a.size == b.size && a.name == b.name && std::wstring_view(a.modified_text) == b.modified_text;
            }
            if (!same) pane_replace_rows(p, std::move(rows));
        }
        if (p.path.size() < 3) continue;
        for (const Tile &t : g_tiles) {
            // A drive mounted in a folder has a size of its own.
            if (p.capacity != t.now.total || p.free_bytes == t.now.avail || !same_text(std::wstring_view(p.path).substr(0, 3), t.info.root)) continue;
            p.free_bytes = t.now.avail;
            bars = true;
        }
    }
    if (bars) update_bars();
}

void drives_set(const std::vector<DriveInfo> &drives) {
    std::vector<Tile> old = std::exchange(g_tiles, {});
    for (const DriveInfo &d : drives) {
        Tile t;
        t.info = d;
        t.now.root = d.root;
        t.now.avail = d.avail;
        t.now.total = d.total;
        for (const Tile &o : old) if (o.info.root == d.root) {
            t.now.bin_read = o.now.bin_read;
            t.now.bin_items = o.now.bin_items;
            t.now.bin_bytes = o.now.bin_bytes;
            if (is_network(d)) set_room(t, o.now.avail, o.now.total);
        }
        g_tiles.push_back(std::move(t));
    }
    g_loaded = true;
    g_hot = g_down = -1;
    show_text();
    if (bin_tile() + 1 != g_expected) layout_window();
    ask_all(true, true);
}

void drives_on_news(LPARAM lp) {
    const auto n = take_result<SpaceNews>(lp);
    for (const DriveSpace &s : n->drives) {
        for (Tile &t : g_tiles) if (t.info.root == s.root) {
            if (n->then == Then::SHOW) t.asked = false;
            set_room(t, s.avail, s.total);
            if (n->bins) {
                t.now.bin_read = s.bin_read;
                t.now.bin_items = s.bin_items;
                t.now.bin_bytes = s.bin_bytes;
            }
        }
    }
    show_text();
    tell_panes();
    if (n->then == Then::ASK) {
        question(*n);
        g_asking = false;
    }
}

// ---- Where they are --------------------------------------------------------

static TileRule rule(bool own_row) {
    return {scale(5), scale(150), scale(own_row ? 150 : 200), scale(own_row ? 400 : 330), scale(41)};
}

DrivebarPlace drivebar_measure(int beside, int beside_h, int across) {
    // Until the drives are known, their number is, so nothing jumps.
    const int n = g_expected = (g_loaded ? bin_tile() : std::popcount(GetLogicalDrives())) + 1;
    const int gap = scale(5);
    DrivebarPlace at;
    at.beside = true;
    g_grid = fit_tiles(n, beside, beside_h, rule(false));
    if (g_grid.cols) {
        g_tile_h = std::min((beside_h - (g_grid.rows - 1) * gap) / g_grid.rows, scale(68));
    } else {
        at.beside = false;
        g_grid = fit_tiles(n, across, n * scale(60), rule(true));
        g_tile_h = scale(46);
    }
    at.w = g_grid.cols * (g_grid.w + gap) - gap;
    at.h = g_grid.rows * (g_tile_h + gap) - gap;
    return at;
}

static RECT tile_rect(int i) {
    const int gap = scale(5), cols = std::max(g_grid.cols, 1);
    const int x = i % cols * (g_grid.w + gap), y = i / cols * (g_tile_h + gap);
    return {x, y, x + g_grid.w, y + g_tile_h};
}
static int text_height(HDC hdc, HFONT f) {
    HGDIOBJ old = SelectObject(hdc, f);
    TEXTMETRICW m;
    GetTextMetricsW(hdc, &m);
    SelectObject(hdc, old);
    return m.tmHeight;
}
static RECT button_rect() {
    const RECT r = tile_rect(bin_tile());
    // In a low tile it stays clear of the line below the name.
    const int h = scale(22), top = r.top + (g_tile_h >= scale(56) ? (g_tile_h - h) / 2 : scale(2));
    return {r.right - scale(60), top, r.right - scale(5), top + h};
}
static int tile_at(POINT at) {
    if (!g_loaded) return -1;
    for (int i = 0; i <= bin_tile(); ++i) {
        const RECT r = tile_rect(i);
        if (PtInRect(&r, at)) return i;
    }
    return -1;
}
static bool over_button(int tile, POINT at) {
    const RECT r = button_rect();
    return tile == bin_tile() && bin_has_items() && PtInRect(&r, at);
}

// ---- The control -----------------------------------------------------------

static void fill(HDC hdc, const RECT &r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(hdc, &r, b);
    DeleteObject(b);
}
static void frame(HDC hdc, const RECT &r, COLORREF inside, COLORREF edge) {
    fill(hdc, r, edge);
    fill(hdc, {r.left + 1, r.top + 1, r.right - 1, r.bottom - 1}, inside);
}
static void line_of_text(HDC hdc, HFONT f, COLORREF c, RECT r, const std::wstring &s, UINT how = DT_LEFT) {
    HGDIOBJ old = SelectObject(hdc, f);
    SetTextColor(hdc, c);
    DrawTextW(hdc, s.c_str(), static_cast<int>(s.size()), &r, how | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static int bin_icon(bool full) {
    int &i = g_bin_icon[full];
    if (i < 0) {
        SHSTOCKICONINFO s = {};
        s.cbSize = sizeof(s);
        i = SUCCEEDED(SHGetStockIconInfo(full ? SIID_RECYCLERFULL : SIID_RECYCLER, SHGSI_SYSICONINDEX, &s)) ? s.iSysImageIndex : 0;
    }
    return i;
}

static void paint(HDC hdc) {
    const theme_colors_t *c = theme_colors();
    RECT all;
    GetClientRect(app.drivebar, &all);
    FillRect(hdc, &all, theme_window_brush());
    if (!g_loaded) return;
    SetBkMode(hdc, TRANSPARENT);
    if (g_small_dpi != app.dpi) {
        if (g_small) DeleteObject(g_small);
        g_small = CreateFontW(-MulDiv(9, app.dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        g_small_dpi = app.dpi;
    }
    const COLORREF warn = theme_is_dark() ? RGB(0xF0, 0x5A, 0x50) : RGB(0xC4, 0x2B, 0x1C);
    const COLORREF track = theme_is_dark() ? RGB(0x4A, 0x4A, 0x4A) : RGB(0xCF, 0xCF, 0xCF);
    HIMAGELIST icons = ListView_GetImageList(app.panes[0].list, LVSIL_SMALL);
    const DriveSpace bins = bin_total();
    const int name_h = text_height(hdc, app.font_ui), room_h = text_height(hdc, g_small);
    for (int i = 0; i <= bin_tile(); ++i) {
        const bool bin = i == bin_tile();
        const Tile *t = bin ? nullptr : &g_tiles[static_cast<size_t>(i)];
        const RECT r = tile_rect(i);
        frame(hdc, r, i == g_hot ? c->hot : c->panel, c->hot);

        const bool bar = t && t->now.total != FDB_SIZE_UNKNOWN && t->now.total > 0;
        // In a taller tile the lines stand further apart.
        const int spare = std::max(g_tile_h - name_h - room_h - scale(5), 0), between = std::min(spare / 4, scale(4));
        const int bar_h = scale(5) + std::min(std::max(spare - 4 * between, 0), scale(3));
        const int used = name_h + room_h + bar_h + 2 * between;
        int x = r.left + scale(7), y = r.top + (g_tile_h - used) / 2;
        const int right = r.right - scale(7);

        int text_x = x;
        if (icons && g_grid.w >= scale(185)) {
            int iw = 0, ih = 0;
            ImageList_GetIconSize(icons, &iw, &ih);
            ImageList_Draw(icons, bin ? bin_icon(bins.bin_items > 0) : icon_for(L"", 0, true), hdc, x, y + (name_h - ih) / 2, ILD_TRANSPARENT);
            text_x += iw + scale(5);
        }
        const bool button = bin && bins.bin_items > 0;
        const std::wstring name = bin ? std::wstring(L"Recycle Bin") : t->info.root.substr(0, 2) + L"  " + drive_name(t->info);
        line_of_text(hdc, app.font_ui, c->text, {text_x, y, button ? button_rect().left - scale(4) : right, y + name_h}, name);
        if (button) {
            const RECT b = button_rect();
            const bool hot = g_hot == i && g_hot_button;
            frame(hdc, b, hot ? c->selected : c->field, hot ? c->accent : c->text_off);
            line_of_text(hdc, g_small, c->text, b, L"Empty", DT_CENTER);
        }
        y += name_h + between;
        if (bar) {
            const bool low = nearly_full(t->now.avail, t->now.total);
            const RECT b = {x, y, right, y + bar_h};
            fill(hdc, b, track);
            const double part = 1.0 - static_cast<double>(t->now.avail) / static_cast<double>(t->now.total);
            fill(hdc, {b.left, b.top, b.left + static_cast<int>((b.right - b.left) * std::clamp(part, 0.0, 1.0)), b.bottom}, low ? warn : c->accent);
        }
        y += bar_h + between;
        const std::wstring room = bin ? bins.bin_read ? bin_text(bins.bin_items, bins.bin_bytes) : std::wstring()
                                : is_network(t->info) && !bar ? std::wstring(L"Network drive") : room_text(t->now.avail, t->now.total);
        line_of_text(hdc, g_small, bar && nearly_full(t->now.avail, t->now.total) ? warn : c->text_dim, {x, y, right, y + room_h}, room);
    }
}

static std::wstring percent(uint64_t part, uint64_t of) {
    const double p = of ? 100.0 * static_cast<double>(part) / static_cast<double>(of) : 0.0;
    wchar_t b[32];
    swprintf(b, 32, p > 0 && p < 9.95 ? L"  (%.1f%%)" : L"  (%.0f%%)", p);
    return b;
}

static std::wstring tip_for(int i) {
    if (i < 0) return {};
    std::wstring s;
    if (i == bin_tile()) {
        if (g_hot_button) return L"Delete everything in the Recycle Bin for good. You are asked first.";
        s = L"Recycle Bin";
        for (const Tile &t : g_tiles) if (t.now.bin_items) s += L"\n" + t.info.root.substr(0, 2) + L"  " + bin_text(t.now.bin_items, t.now.bin_bytes);
        return s + L"\nClick to open it in File Explorer. Right-click to empty it for one drive.";
    }
    const Tile &t = g_tiles[static_cast<size_t>(i)];
    s = t.info.label + L"\n" + t.info.type + (t.info.file_system.empty() ? L"" : L", " + t.info.file_system);
    if (t.now.total != FDB_SIZE_UNKNOWN) {
        const uint64_t used = t.now.total - std::min(t.now.avail, t.now.total);
        s += L"\nUsed:  " + size_text(used) + percent(used, t.now.total) + L"\nFree:  " + size_text(t.now.avail) +
             percent(t.now.avail, t.now.total) + L"\nSize:  " + size_text(t.now.total);
    }
    if (t.now.bin_items) s += L"\nIn its Recycle Bin:  " + size_text(t.now.bin_bytes);
    return s;
}

static void set_hot(int hot, bool button) {
    if (g_hot == hot && g_hot_button == button) return;
    g_hot = hot;
    g_hot_button = button;
    g_tip_text = tip_for(hot);
    TTTOOLINFOW t = {};
    t.cbSize = k_tip_size;
    t.hwnd = app.drivebar;
    t.lpszText = g_tip_text.data();
    SendMessageW(g_tip, TTM_POP, 0, 0);
    SendMessageW(g_tip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&t));
    InvalidateRect(app.drivebar, nullptr, FALSE);
}

static void open_bin() {
    run_in_background([] { ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:RecycleBinFolder", nullptr, SW_SHOWNORMAL); });
}

static void bin_menu(POINT screen) {
    enum { OPEN = 1, ALL, ONE };
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, OPEN, L"Open in File Explorer");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (bin_has_items() ? 0u : MF_GRAYED), ALL, L"Empty Recycle Bin...");
    std::vector<std::wstring> roots;
    for (const Tile &t : g_tiles) if (t.now.bin_items) {
        AppendMenuW(m, MF_STRING, ONE + roots.size(), (L"Empty Only " + t.info.root.substr(0, 2) + L"  (" + size_text(t.now.bin_bytes) + L")...").c_str());
        roots.push_back(t.info.root);
    }
    const int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, app.hwnd, nullptr);
    DestroyMenu(m);
    if (id == OPEN) open_bin();
    if (id == ALL) bin_empty();
    if (id >= ONE) bin_empty(roots[static_cast<size_t>(id - ONE)]);
}

static LRESULT CALLBACK bar_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const POINT at = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps), mem = CreateCompatibleDC(hdc);
            RECT r;
            GetClientRect(hwnd, &r);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, r.right, r.bottom);
            HGDIOBJ old = SelectObject(mem, bmp);
            paint(mem);
            BitBlt(hdc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE: {
            if (!g_tracking) {
                TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
                g_tracking = TrackMouseEvent(&t) != 0;
            }
            const int n = tile_at(at);
            set_hot(n, over_button(n, at));
            return 0;
        }
        case WM_MOUSELEAVE:
            g_tracking = false;
            set_hot(-1, false);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN:
            g_down = tile_at(at);
            g_down_button = over_button(g_down, at);
            return 0;
        case WM_LBUTTONUP:
        case WM_MBUTTONUP: {
            const int n = tile_at(at);
            const bool button = over_button(n, at);
            // Letting go somewhere else is a change of mind.
            if (n < 0 || n != std::exchange(g_down, -1) || button != g_down_button) return 0;
            if (n == bin_tile()) {
                if (msg == WM_MBUTTONUP) return 0;
                if (button) bin_empty();
                else open_bin();
                return 0;
            }
            Pane &p = app.pane();
            const std::wstring root = g_tiles[static_cast<size_t>(n)].info.root;
            if (msg == WM_MBUTTONUP || (wp & MK_CONTROL)) tab_new(p, root);
            else pane_open(p, root);
            SetFocus(p.list);
            return 0;
        }
        case WM_CONTEXTMENU: {
            POINT c = at;
            ScreenToClient(hwnd, &c);
            const int n = tile_at(c);
            if (n == bin_tile()) bin_menu(at);
            else if (n >= 0) tree_menu(g_tiles[static_cast<size_t>(n)].info.root, at, GetKeyState(VK_SHIFT) < 0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void drivebar_create() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = bar_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DeepDriveDrives";
    RegisterClassExW(&wc);
    app.drivebar = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, app.hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DRIVEBAR)), inst, nullptr);
    g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                            CW_USEDEFAULT, CW_USEDEFAULT, app.hwnd, nullptr, inst, nullptr);
    TTTOOLINFOW t = {};
    t.cbSize = k_tip_size;
    t.uFlags = TTF_SUBCLASS;
    t.hwnd = app.drivebar;
    t.rect = {0, 0, 32000, 32000};
    t.lpszText = g_tip_text.data();
    SendMessageW(g_tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&t));
    SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, scale(420));
    SetTimer(app.hwnd, IDT_SPACE, 3000, nullptr);

    // Windows tells when something goes into the Recycle Bin or leaves it.
    PIDLIST_ABSOLUTE bin = nullptr;
    if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, &bin))) {
        const SHChangeNotifyEntry e = {bin, TRUE};
        g_notify = SHChangeNotifyRegister(app.hwnd, SHCNRF_ShellLevel | SHCNRF_NewDelivery, SHCNE_ALLEVENTS, WM_APP_BIN, 1, &e);
        CoTaskMemFree(bin);
    }
}

void drivebar_end() {
    if (g_notify) SHChangeNotifyDeregister(std::exchange(g_notify, 0ul));
}
