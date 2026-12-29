#ifndef UNICODE
#define UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN

#include "gui_theme.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <string.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

static const theme_colors_t k_dark = {
    RGB(0x20, 0x20, 0x20), RGB(0x19, 0x19, 0x19), RGB(0x2B, 0x2B, 0x2B),
    RGB(0xE8, 0xE8, 0xE8), RGB(0xA6, 0xA6, 0xA6), RGB(0x4C, 0xC2, 0xFF),
    RGB(0x66, 0x66, 0x66), RGB(0x38, 0x38, 0x38), RGB(0x1D, 0x4F, 0x70), RGB(0x45, 0x45, 0x45)
};
static const theme_colors_t k_light = {
    RGB(0xF3, 0xF3, 0xF3), RGB(0xFF, 0xFF, 0xFF), RGB(0xFF, 0xFF, 0xFF),
    RGB(0x1A, 0x1A, 0x1A), RGB(0x5C, 0x5C, 0x5C), RGB(0x00, 0x67, 0xC0),
    RGB(0xA0, 0xA0, 0xA0), RGB(0xE2, 0xE2, 0xE2), RGB(0xCC, 0xE8, 0xFF), RGB(0xD9, 0xD9, 0xD9)
};

static bool   g_dark = true;
static HBRUSH g_window_brush;
static HBRUSH g_field_brush;

bool theme_is_dark(void) { return g_dark; }
const theme_colors_t *theme_colors(void) { return g_dark ? &k_dark : &k_light; }
HBRUSH theme_window_brush(void) { return g_window_brush; }

/* Dark menus and scroll bars need uxtheme functions that are exported by ordinal
 * only (Windows 10 1903+). Without them everything else still works. */
typedef int  (WINAPI *set_app_mode_fn)(int);
typedef void (WINAPI *flush_menus_fn)(void);
typedef BOOL (WINAPI *allow_window_fn)(HWND, BOOL);

static FARPROC uxtheme_ordinal(WORD ordinal) {
    HMODULE m = GetModuleHandleW(L"uxtheme.dll");
    return m ? GetProcAddress(m, MAKEINTRESOURCEA(ordinal)) : NULL;
}

void theme_set_dark(bool dark) {
    g_dark = dark;
    if (g_window_brush) DeleteObject(g_window_brush);
    if (g_field_brush) DeleteObject(g_field_brush);
    g_window_brush = CreateSolidBrush(theme_colors()->window);
    g_field_brush  = CreateSolidBrush(theme_colors()->field);

    set_app_mode_fn set_mode = (set_app_mode_fn)(void *)uxtheme_ordinal(135);
    flush_menus_fn  flush    = (flush_menus_fn)(void *)uxtheme_ordinal(136);
    if (set_mode) set_mode(dark ? 2 /* ForceDark */ : 3 /* ForceLight */);
    if (flush) flush();
}

void theme_apply_top_level(HWND hwnd) {
    BOOL on = g_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &on, sizeof(on));
}

/* "DarkMode_ItemsView" has no header parts on every Windows build, so in dark mode
 * the column headers are drawn here. */
static void draw_header_item(HWND header, const NMCUSTOMDRAW *cd) {
    const theme_colors_t *c = theme_colors();
    wchar_t text[64] = L"";
    HDITEMW hi;
    memset(&hi, 0, sizeof(hi));
    hi.mask = HDI_TEXT | HDI_FORMAT;
    hi.pszText = text;
    hi.cchTextMax = 64;
    SendMessageW(header, HDM_GETITEMW, cd->dwItemSpec, (LPARAM)&hi);

    RECT rc = cd->rc;
    HBRUSH bg = CreateSolidBrush((cd->uItemState & CDIS_SELECTED) ? RGB(0x40, 0x40, 0x40) : c->field);
    FillRect(cd->hdc, &rc, bg);
    DeleteObject(bg);

    int h = rc.bottom - rc.top;
    HPEN line = CreatePen(PS_SOLID, 1, RGB(0x4A, 0x4A, 0x4A));
    HGDIOBJ old = SelectObject(cd->hdc, line);
    MoveToEx(cd->hdc, rc.right - 1, rc.top + h / 5, NULL);
    LineTo(cd->hdc, rc.right - 1, rc.bottom - h / 5);
    SelectObject(cd->hdc, old);
    DeleteObject(line);

    rc.left += h / 5;
    rc.right -= h / 4;
    if (rc.right <= rc.left) return;
    SetBkMode(cd->hdc, TRANSPARENT);
    SetTextColor(cd->hdc, c->text);
    UINT align = ((hi.fmt & HDF_JUSTIFYMASK) == HDF_RIGHT) ? DT_RIGHT : DT_LEFT;
    const wchar_t *arrow = (hi.fmt & HDF_SORTUP) ? L"\x25B2" : (hi.fmt & HDF_SORTDOWN) ? L"\x25BC" : NULL;
    if (arrow) {
        wchar_t with_arrow[72];
        wsprintfW(with_arrow, L"%s  %s",
                  align == DT_RIGHT ? arrow : text, align == DT_RIGHT ? text : arrow);
        lstrcpynW(text, with_arrow, 64);
    }
    DrawTextW(cd->hdc, text, -1, &rc, align | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
}

static LRESULT CALLBACK header_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref
) {
    (void)ref;
    LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_PAINT && g_dark) {
        /* The strip to the right of the last column */
        RECT rc, last = {0, 0, 0, 0};
        int n = Header_GetItemCount(hwnd);
        GetClientRect(hwnd, &rc);
        for (int i = 0; i < n; ++i) {
            RECT ri;
            if (Header_GetItemRect(hwnd, i, &ri) && ri.right > last.right) last = ri;
        }
        rc.left = last.right;
        if (rc.left < rc.right) {
            HDC hdc = GetDC(hwnd);
            FillRect(hdc, &rc, g_field_brush);
            ReleaseDC(hwnd, hdc);
        }
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, header_subclass_proc, id);
    return r;
}

/* The built-in cue text is nearly invisible on a dark background. */
static LRESULT CALLBACK placeholder_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref
) {
    LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_PAINT && GetWindowTextLengthW(hwnd) == 0) {
        RECT rc;
        HDC hdc = GetDC(hwnd);
        HGDIOBJ old = SelectObject(hdc, (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0));
        SendMessageW(hwnd, EM_GETRECT, 0, (LPARAM)&rc);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, theme_colors()->text_dim);
        DrawTextW(hdc, (const wchar_t *)ref, -1, &rc, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, old);
        ReleaseDC(hwnd, hdc);
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_SETTEXT) InvalidateRect(hwnd, NULL, TRUE);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, placeholder_subclass_proc, id);
    return r;
}

void theme_set_placeholder(HWND edit, const wchar_t *static_text) {
    SetWindowSubclass(edit, placeholder_subclass_proc, 3, (DWORD_PTR)static_text);
}

static LRESULT CALLBACK list_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref
) {
    (void)ref;
    if (g_dark && msg == WM_NOTIFY && ((NMHDR *)lp)->code == NM_CUSTOMDRAW &&
        ((NMHDR *)lp)->hwndFrom == ListView_GetHeader(hwnd)) {
        NMCUSTOMDRAW *cd = (NMCUSTOMDRAW *)lp;
        if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
            draw_header_item(cd->hdr.hwndFrom, cd);
            return CDRF_SKIPDEFAULT;
        }
    }
    /* The box for editing a name */
    if (msg == WM_CTLCOLOREDIT) return theme_ctl_color(msg, (HDC)wp, false);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, list_subclass_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static void paint_status(HWND hwnd, HDC hdc) {
    const theme_colors_t *c = theme_colors();
    RECT rc;
    GetClientRect(hwnd, &rc);
    FillRect(hdc, &rc, g_window_brush);
    HBRUSH line = CreateSolidBrush(c->hot);
    RECT top = {0, 0, rc.right, 1};
    FillRect(hdc, &top, line);
    HGDIOBJ old = SelectObject(hdc, (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, c->text_dim);
    int n = (int)SendMessageW(hwnd, SB_GETPARTS, 0, 0), pad = rc.bottom / 3;
    for (int i = 0; i < n; ++i) {
        wchar_t text[1024] = L"";
        RECT r;
        if (!SendMessageW(hwnd, SB_GETRECT, (WPARAM)i, (LPARAM)&r)) continue;
        if (LOWORD(SendMessageW(hwnd, SB_GETTEXTLENGTHW, (WPARAM)i, 0)) < 1024) {
            SendMessageW(hwnd, SB_GETTEXTW, (WPARAM)i, (LPARAM)text);
        }
        r.top = 1;
        r.bottom = rc.bottom;
        if (i > 0) {
            RECT v = {r.left, rc.bottom / 4, r.left + 1, rc.bottom - rc.bottom / 4};
            FillRect(hdc, &v, line);
        }
        r.left += pad;
        r.right -= pad;
        DrawTextW(hdc, text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    SelectObject(hdc, old);
    DeleteObject(line);
}

static LRESULT CALLBACK status_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref
) {
    (void)ref;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps), mem = CreateCompatibleDC(hdc);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        paint_status(hwnd, mem);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, status_subclass_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

/* Undocumented messages and structures Windows uses to draw a themed menu bar.
 * If they ever change, the menu bar simply stays light. */
#define WM_UAHDRAWMENU     0x0091
#define WM_UAHDRAWMENUITEM 0x0092
typedef struct { HMENU menu; HDC hdc; DWORD flags; } uah_menu_t;
typedef struct { int position; DWORD metrics[8]; DWORD popup[5]; } uah_item_t;
typedef struct { DRAWITEMSTRUCT dis; uah_menu_t um; uah_item_t item; } uah_draw_item_t;

bool theme_menu_bar(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *result) {
    if (!g_dark) return false;
    if (msg == WM_UAHDRAWMENU) {
        MENUBARINFO mbi;
        RECT w;
        memset(&mbi, 0, sizeof(mbi));
        mbi.cbSize = sizeof(mbi);
        if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi) || !GetWindowRect(hwnd, &w)) return false;
        OffsetRect(&mbi.rcBar, -w.left, -w.top);
        FillRect(((uah_menu_t *)lp)->hdc, &mbi.rcBar, g_window_brush);
        *result = 0;
        return true;
    }
    if (msg == WM_UAHDRAWMENUITEM) {
        uah_draw_item_t *d = (uah_draw_item_t *)lp;
        const theme_colors_t *c = theme_colors();
        wchar_t text[64] = L"";
        MENUITEMINFOW mii;
        memset(&mii, 0, sizeof(mii));
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING;
        mii.dwTypeData = text;
        mii.cch = 63;
        GetMenuItemInfoW(d->um.menu, (UINT)d->item.position, TRUE, &mii);
        UINT state = d->dis.itemState, flags = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
        if (state & ODS_NOACCEL) flags |= DT_HIDEPREFIX;
        HBRUSH bg = CreateSolidBrush((state & (ODS_SELECTED | ODS_HOTLIGHT)) ? c->hot : c->window);
        FillRect(d->um.hdc, &d->dis.rcItem, bg);
        DeleteObject(bg);
        SetBkMode(d->um.hdc, TRANSPARENT);
        SetTextColor(d->um.hdc, (state & (ODS_GRAYED | ODS_DISABLED)) ? c->text_off : c->text);
        DrawTextW(d->um.hdc, text, -1, &d->dis.rcItem, flags);
        *result = 0;
        return true;
    }
    if (msg == WM_NCPAINT || msg == WM_NCACTIVATE) {
        *result = DefWindowProcW(hwnd, msg, wp, lp);
        /* Windows leaves a light line under the menu bar. */
        RECT client, w;
        GetClientRect(hwnd, &client);
        MapWindowPoints(hwnd, NULL, (POINT *)&client, 2);
        GetWindowRect(hwnd, &w);
        OffsetRect(&client, -w.left, -w.top);
        client.bottom = client.top;
        client.top--;
        HDC hdc = GetWindowDC(hwnd);
        FillRect(hdc, &client, g_window_brush);
        ReleaseDC(hwnd, hdc);
        return true;
    }
    return false;
}

void theme_apply_control(HWND ctrl) {
    const theme_colors_t *c = theme_colors();
    const wchar_t *explorer = g_dark ? L"DarkMode_Explorer" : L"Explorer";
    const wchar_t *field    = g_dark ? L"DarkMode_CFD" : L"CFD";
    wchar_t cls[64];

    allow_window_fn allow = (allow_window_fn)(void *)uxtheme_ordinal(133);
    if (allow) allow(ctrl, g_dark);

    GetClassNameW(ctrl, cls, 64);
    if (lstrcmpiW(cls, WC_LISTVIEWW) == 0) {
        HWND header = ListView_GetHeader(ctrl);
        SetWindowTheme(ctrl, explorer, NULL);
        if (header) {
            if (allow) allow(header, g_dark);
            SetWindowTheme(header, L"ItemsView", NULL);
            SetWindowSubclass(header, header_subclass_proc, 2, 0);
        }
        ListView_SetBkColor(ctrl, c->panel);
        ListView_SetTextBkColor(ctrl, c->panel);
        ListView_SetTextColor(ctrl, c->text);
        SetWindowSubclass(ctrl, list_subclass_proc, 1, 0);
    } else if (lstrcmpiW(cls, WC_TREEVIEWW) == 0) {
        SetWindowTheme(ctrl, explorer, NULL);
        TreeView_SetBkColor(ctrl, c->panel);
        TreeView_SetTextColor(ctrl, c->text);
    } else if (lstrcmpiW(cls, L"COMBOBOX") == 0) {
        COMBOBOXINFO info;
        SetWindowTheme(ctrl, field, NULL);
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (GetComboBoxInfo(ctrl, &info) && info.hwndList) {
            if (allow) allow(info.hwndList, g_dark);
            SetWindowTheme(info.hwndList, explorer, NULL);
        }
    } else if (lstrcmpiW(cls, STATUSCLASSNAMEW) == 0) {
        SetWindowSubclass(ctrl, status_subclass_proc, 4, 0);
    } else if (lstrcmpiW(cls, TOOLBARCLASSNAMEW) == 0) {
        HWND tip = (HWND)SendMessageW(ctrl, TB_GETTOOLTIPS, 0, 0);
        if (tip) SetWindowTheme(tip, explorer, NULL);
    } else if (lstrcmpiW(cls, L"EDIT") == 0) {
        SetWindowTheme(ctrl, field, NULL);
    } else if (lstrcmpiW(cls, PROGRESS_CLASSW) == 0) {
        SetWindowTheme(ctrl, L"", L"");
        SendMessageW(ctrl, PBM_SETBKCOLOR, 0, (LPARAM)c->field);
        SendMessageW(ctrl, PBM_SETBARCOLOR, 0, (LPARAM)c->accent);
    } else {
        SetWindowTheme(ctrl, explorer, NULL);
    }
    InvalidateRect(ctrl, NULL, TRUE);
}

LRESULT theme_ctl_color(UINT msg, HDC hdc, bool dim) {
    const theme_colors_t *c = theme_colors();
    bool is_field = (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX);
    SetTextColor(hdc, dim ? c->text_dim : c->text);
    SetBkColor(hdc, is_field ? c->field : c->window);
    return (LRESULT)(is_field ? g_field_brush : g_window_brush);
}

LRESULT theme_checkbox_custom_draw(const NMCUSTOMDRAW *cd) {
    if (!g_dark || cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;

    HWND hwnd = cd->hdr.hwndFrom;
    HTHEME theme = OpenThemeData(hwnd, L"Button");
    if (!theme) return CDRF_DODEFAULT;

    int state = (SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED) ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL;
    if (cd->uItemState & CDIS_DISABLED)      state += 3;
    else if (cd->uItemState & CDIS_SELECTED) state += 2;
    else if (cd->uItemState & CDIS_HOT)      state += 1;

    RECT rc;
    GetClientRect(hwnd, &rc);
    FillRect(cd->hdc, &rc, g_window_brush);

    SIZE box = {13, 13};
    GetThemePartSize(theme, cd->hdc, BP_CHECKBOX, state, NULL, TS_DRAW, &box);
    RECT rb = {0, (rc.bottom - box.cy) / 2, box.cx, (rc.bottom - box.cy) / 2 + box.cy};
    DrawThemeBackground(theme, cd->hdc, BP_CHECKBOX, state, &rb, NULL);
    CloseThemeData(theme);

    wchar_t text[128];
    GetWindowTextW(hwnd, text, 128);
    HFONT font = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
    HGDIOBJ old = font ? SelectObject(cd->hdc, font) : NULL;
    RECT rt = {box.cx + box.cx / 3, 0, rc.right, rc.bottom};
    SetBkMode(cd->hdc, TRANSPARENT);
    SetTextColor(cd->hdc, (cd->uItemState & CDIS_DISABLED) ? theme_colors()->text_dim : theme_colors()->text);
    DrawTextW(cd->hdc, text, -1, &rt, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    if (cd->uItemState & CDIS_FOCUS) {
        RECT rf = rt;
        DrawTextW(cd->hdc, text, -1, &rf, DT_SINGLELINE | DT_CALCRECT);
        RECT frame = {rt.left - 2, (rc.bottom - (rf.bottom - rf.top)) / 2, rf.right + 2, 0};
        frame.bottom = frame.top + (rf.bottom - rf.top);
        DrawFocusRect(cd->hdc, &frame);
    }
    if (old) SelectObject(cd->hdc, old);
    return CDRF_SKIPDEFAULT;
}
