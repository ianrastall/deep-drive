#ifndef FDB_GUI_THEME_H
#define FDB_GUI_THEME_H

#include <windows.h>
#include <commctrl.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct theme_colors {
    COLORREF window;    /* area around the controls */
    COLORREF panel;     /* tree and file lists */
    COLORREF field;     /* text boxes and drop-downs */
    COLORREF text;
    COLORREF text_dim;
    COLORREF accent;    /* marks the active pane */
    COLORREF text_off;  /* greyed commands */
    COLORREF hot;       /* under the mouse */
    COLORREF selected, selected_dim;   /* with and without the keyboard focus */
} theme_colors_t;

/* Choose the theme. Call before creating windows, and again to switch. */
void theme_set_dark(bool dark);
bool theme_is_dark(void);
const theme_colors_t *theme_colors(void);
HBRUSH theme_window_brush(void);

void theme_apply_top_level(HWND hwnd);
void theme_apply_control(HWND ctrl);

/* Hint shown while the box is empty. The string must stay valid. */
void theme_set_placeholder(HWND edit, const wchar_t *static_text);

/* Handles WM_CTLCOLOR*. `dim` selects the quieter text colour. */
LRESULT theme_ctl_color(UINT msg, HDC hdc, bool dim);

/* Handles NM_CUSTOMDRAW from check boxes, whose text Windows always draws black. */
LRESULT theme_checkbox_custom_draw(const NMCUSTOMDRAW *cd);

/* Windows has no dark menu bar, so it is drawn here. True if `result` is the answer. */
bool theme_menu_bar(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *result);

#ifdef __cplusplus
}
#endif

#endif /* FDB_GUI_THEME_H */
