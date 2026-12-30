// The toolbar and the status bar.
#include "app.h"
#include "gui_theme.h"
#include "text.h"

#include <algorithm>

static const struct { int id; wchar_t glyph; const wchar_t *label, *tip; bool drop; } k_buttons[] = {
    {IDM_BACK,         0xE72B, nullptr,        L"Back (Alt+Left)", false},
    {IDM_FORWARD,      0xE72A, nullptr,        L"Forward (Alt+Right)", false},
    {IDM_UP,           0xE74A, nullptr,        L"Up one level (Alt+Up)", false},
    {IDM_REFRESH,      0xE72C, nullptr,        L"Refresh (F5)", false},
    {0, 0, nullptr, nullptr, false},
    {IDM_CUT,          0xE8C6, nullptr,        L"Cut (Ctrl+X)", false},
    {IDM_COPY,         0xE8C8, nullptr,        L"Copy (Ctrl+C)", false},
    {IDM_PASTE,        0xE77F, nullptr,        L"Paste (Ctrl+V)", false},
    {0, 0, nullptr, nullptr, false},
    {IDM_COPY_TO,      0xF413, L"Copy To",     L"Copy the selected items to a folder", true},
    {IDM_MOVE_TO,      0xE8DE, L"Move To",     L"Move the selected items to a folder", true},
    {0, 0, nullptr, nullptr, false},
    {IDM_DELETE,       0xE74D, nullptr,        L"Delete (Del)", false},
    {IDM_RENAME,       0xE8AC, nullptr,        L"Rename (F2)", false},
    {IDM_NEW_FOLDER,   0xE8F4, nullptr,        L"New folder (Ctrl+Shift+N)", false},
    {IDM_UNDO,         0xE7A7, nullptr,        L"Undo (Ctrl+Z)", false},
    {IDM_PROPERTIES,   0xE946, nullptr,        L"Properties (Alt+Enter)", false},
    {0, 0, nullptr, nullptr, false},
    {IDM_VIEW_ICONS,   0xE8B9, L"Extra Large", L"Extra large icons (Ctrl+Shift+1)", false},
    {IDM_VIEW_DETAILS, 0xE8FD, L"Details",     L"Details (Ctrl+Shift+6)", false},
    {0, 0, nullptr, nullptr, false},
    {IDM_MODEL,        0xE99A, L"Assistant",   L"Suggests names and folders for files", false}
};
static HFONT g_glyphs;
static int   g_dpi;
static bool  g_labels = true;

int toolbar_height() { return app.show_toolbar ? scale(40) : 0; }
int status_height() { return app.show_status ? scale(24) : 0; }

static int text_width(const wchar_t *s) {
    HDC hdc = GetDC(app.toolbar);
    HGDIOBJ old = SelectObject(hdc, app.font_ui);
    SIZE z = {};
    GetTextExtentPoint32W(hdc, s, lstrlenW(s), &z);
    SelectObject(hdc, old);
    ReleaseDC(app.toolbar, hdc);
    return z.cx;
}

static int button_width(size_t i, bool labels) {
    const auto &b = k_buttons[i];
    if (!b.id) return scale(9);
    int w = scale(34);
    if (b.label && labels) w += text_width(b.label) + scale(8);
    return b.drop ? w + scale(14) : w;
}

static void size_buttons(int width) {
    if (!app.font_ui) return;                  // the window is still being made
    int with_labels = 0;
    for (size_t i = 0; i < std::size(k_buttons); ++i) with_labels += button_width(i, true);
    const bool labels = with_labels <= width;
    if (g_dpi == app.dpi && g_labels == labels) return;
    if (g_dpi != app.dpi) {
        if (g_glyphs) DeleteObject(g_glyphs);
        g_glyphs = CreateFontW(-scale(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        SendMessageW(app.toolbar, TB_SETBUTTONSIZE, 0, MAKELPARAM(scale(34), scale(34)));
    }
    g_dpi = app.dpi;
    g_labels = labels;
    for (size_t i = 0; i < std::size(k_buttons); ++i) {
        TBBUTTONINFOW bi = {};
        bi.cbSize = sizeof(bi);
        bi.dwMask = TBIF_SIZE | TBIF_BYINDEX;
        bi.cx = static_cast<WORD>(button_width(i, labels));
        SendMessageW(app.toolbar, TB_SETBUTTONINFOW, i, reinterpret_cast<LPARAM>(&bi));
    }
}

void create_bars() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    app.toolbar = CreateWindowExW(0, TOOLBARCLASSNAMEW, L"Toolbar", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TBSTYLE_FLAT |
                                  TBSTYLE_TOOLTIPS | TBSTYLE_LIST | CCS_NODIVIDER | CCS_NORESIZE | CCS_NOPARENTALIGN,
                                  0, 0, 0, 0, app.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TOOLBAR)), inst, nullptr);
    SendMessageW(app.toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    TBBUTTON b[std::size(k_buttons)] = {};
    for (size_t i = 0; i < std::size(k_buttons); ++i) {
        b[i].iBitmap = I_IMAGENONE;
        b[i].idCommand = k_buttons[i].id;
        b[i].fsState = TBSTATE_ENABLED;
        b[i].fsStyle = static_cast<BYTE>(!k_buttons[i].id ? BTNS_SEP : k_buttons[i].drop ? BTNS_WHOLEDROPDOWN
            : k_buttons[i].id == IDM_VIEW_ICONS || k_buttons[i].id == IDM_VIEW_DETAILS ? BTNS_CHECK : BTNS_BUTTON);
        // Read out by screen readers; the drawing is done below.
        b[i].iString = reinterpret_cast<INT_PTR>(k_buttons[i].label ? k_buttons[i].label : k_buttons[i].tip ? k_buttons[i].tip : L"");
    }
    SendMessageW(app.toolbar, TB_ADDBUTTONSW, std::size(k_buttons), reinterpret_cast<LPARAM>(b));

    app.status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | CCS_NORESIZE | CCS_NOPARENTALIGN,
                                 0, 0, 0, 0, app.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS)), inst, nullptr);
    app.progress = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | PBS_MARQUEE, 0, 0, 0, 0, app.status,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROGRESS)), inst, nullptr);
}

void place_bars(int width, int height, int toolbar_width) {
    ShowWindow(app.toolbar, app.show_toolbar ? SW_SHOW : SW_HIDE);
    ShowWindow(app.status, app.show_status ? SW_SHOW : SW_HIDE);
    size_buttons(toolbar_width - scale(12));
    MoveWindow(app.toolbar, scale(6), scale(3), toolbar_width - scale(12), scale(34), TRUE);
    const int h = scale(24);
    MoveWindow(app.status, 0, height - h, width, h, TRUE);
    const int free_w = scale(200), selected_w = scale(230);
    int edge[3] = {width - free_w - selected_w, width - free_w, -1};
    SendMessageW(app.status, SB_SETPARTS, 3, reinterpret_cast<LPARAM>(edge));
    MoveWindow(app.progress, edge[0] - scale(190), h / 2 - scale(4), scale(180), scale(8), TRUE);
}

void update_bars() {
    if (!app.toolbar) return;
    const Pane &p = app.pane();
    for (const auto &b : k_buttons) {
        if (!b.id) continue;
        WPARAM state = command_enabled(b.id) ? TBSTATE_ENABLED : 0u;
        if (b.id == (p.icons ? IDM_VIEW_ICONS : IDM_VIEW_DETAILS)) state |= TBSTATE_CHECKED;
        if (static_cast<WPARAM>(SendMessageW(app.toolbar, TB_GETSTATE, static_cast<WPARAM>(b.id), 0)) != state) {
            SendMessageW(app.toolbar, TB_SETSTATE, static_cast<WPARAM>(b.id), static_cast<LPARAM>(state));
        }
    }

    const UINT n = ListView_GetSelectedCount(p.list);
    std::wstring s;
    if (n > 0 && p.rows) {
        s = with_commas(n) + L" selected";
        if (n <= 200000 && p.rows->kind != Listing::DRIVES) {
            uint64_t total = 0;
            bool complete = true;
            std::wstring scratch;
            for (uint32_t i : pane_selection(p, n)) {
                const uint64_t size = p.rows->row(i, scratch).size;
                if (size == FDB_SIZE_UNKNOWN) complete = false;
                else total += size;
            }
            if (complete || total > 0) s += (complete ? L", " : L", files ") + size_text(total);
        }
    } else if (p.rows) {
        s = with_commas(p.rows->count()) + (p.rows->count() == 1 ? L" item" : L" items");
    }
    SendMessageW(app.status, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(s.c_str()));
    s.clear();
    if (!p.path.empty() && p.capacity != FDB_SIZE_UNKNOWN) s = size_text(p.free_bytes) + L" free of " + size_text(p.capacity);
    SendMessageW(app.status, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(s.c_str()));
    suggest_on_selection();
}

static void draw_button(const NMTBCUSTOMDRAW *cd) {
    const auto *b = std::find_if(std::begin(k_buttons), std::end(k_buttons),
                                 [&](const auto &x) { return x.id == static_cast<int>(cd->nmcd.dwItemSpec); });
    if (b == std::end(k_buttons)) return;
    const theme_colors_t *c = theme_colors();
    HDC hdc = cd->nmcd.hdc;
    RECT r = cd->nmcd.rc;
    if (!b->id) {
        RECT l = {(r.left + r.right) / 2, r.top + scale(7), (r.left + r.right) / 2 + 1, r.bottom - scale(7)};
        HBRUSH edge = CreateSolidBrush(c->hot);
        FillRect(hdc, &l, edge);
        DeleteObject(edge);
        return;
    }
    const UINT state = cd->nmcd.uItemState;
    const bool off = (state & CDIS_DISABLED) != 0;
    if (!off && (state & (CDIS_HOT | CDIS_SELECTED | CDIS_CHECKED))) {
        HBRUSH fill = CreateSolidBrush(state & (CDIS_SELECTED | CDIS_CHECKED) ? c->selected_dim : c->hot);
        HGDIOBJ old_brush = SelectObject(hdc, fill), old_pen = SelectObject(hdc, GetStockObject(NULL_PEN));
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, scale(6), scale(6));
        SelectObject(hdc, old_brush);
        SelectObject(hdc, old_pen);
        DeleteObject(fill);
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, off ? c->text_off : c->text);
    RECT g = {r.left, r.top, r.left + scale(34), r.bottom};
    HGDIOBJ old = SelectObject(hdc, g_glyphs);
    DrawTextW(hdc, &b->glyph, 1, &g, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (b->drop) {
        HFONT small_font = CreateFontW(-scale(9), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        SelectObject(hdc, small_font);
        RECT a = {r.right - scale(18), r.top, r.right - scale(4), r.bottom};
        DrawTextW(hdc, L"\xE70D", 1, &a, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, g_glyphs);
        DeleteObject(small_font);
    }
    if (b->label && g_labels) {
        SelectObject(hdc, app.font_ui);
        RECT t = {g.right, r.top, r.right, r.bottom};
        DrawTextW(hdc, b->label, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SelectObject(hdc, old);
}

LRESULT toolbar_on_notify(NMHDR *hdr) {
    switch (hdr->code) {
        case NM_CUSTOMDRAW: {
            auto *cd = reinterpret_cast<NMTBCUSTOMDRAW *>(hdr);
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                RECT r;
                GetClientRect(app.toolbar, &r);
                FillRect(cd->nmcd.hdc, &r, theme_window_brush());
                return CDRF_NOTIFYITEMDRAW;
            }
            if (cd->nmcd.dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
            draw_button(cd);
            return CDRF_SKIPDEFAULT;
        }
        case TBN_GETINFOTIPW: {
            auto *t = reinterpret_cast<NMTBGETINFOTIPW *>(hdr);
            for (const auto &b : k_buttons) if (b.id && b.id == t->iItem) lstrcpynW(t->pszText, b.tip, t->cchTextMax);
            return 0;
        }
        case TBN_DROPDOWN: {
            auto *t = reinterpret_cast<NMTOOLBARW *>(hdr);
            RECT r;
            SendMessageW(app.toolbar, TB_GETRECT, static_cast<WPARAM>(t->iItem), reinterpret_cast<LPARAM>(&r));
            MapWindowPoints(app.toolbar, nullptr, reinterpret_cast<POINT *>(&r), 2);
            destination_menu(t->iItem == IDM_MOVE_TO, r);
            return TBDDRET_DEFAULT;
        }
    }
    return 0;
}
