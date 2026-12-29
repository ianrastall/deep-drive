#include "app.h"
#include "gui_theme.h"
#include "paths.h"
#include "text.h"
#include "thumbs.h"

#include <algorithm>
#include <ctime>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

int Pane::index() const { return static_cast<int>(this - app.panes); }
bool TabState::has_query() const {
    Filters f = resolve_filters(query);
    return !query.text.empty() || f.by_size || f.size_invalid || f.by_date || f.date_invalid || !f.extensions.empty();
}

static Order effective_order(const Pane &p, bool searching) {
    Order o = p.order;
    if (!column_sortable(o.column, searching) || (!searching && o.column == COL_FOLDER)) o = Order();
    return o;
}

// ---- Showing rows ----------------------------------------------------------

static void show_sort_arrow(Pane &p) {
    HWND header = ListView_GetHeader(p.list);
    Order o = p.rows ? p.rows->order : effective_order(p, p.searching);
    for (size_t i = 0; i < p.slots.size(); ++i) {
        HDITEMW hi = {};
        hi.mask = HDI_FORMAT;
        SendMessageW(header, HDM_GETITEMW, i, reinterpret_cast<LPARAM>(&hi));
        hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (p.slots[i] == o.column) hi.fmt |= o.descending ? HDF_SORTDOWN : HDF_SORTUP;
        SendMessageW(header, HDM_SETITEMW, i, reinterpret_cast<LPARAM>(&hi));
    }
}

// ---- Columns and views -----------------------------------------------------

void pane_capture_columns(Pane &p) {
    const size_t n = p.slots.size();
    if (p.layout < 0 || p.layout == 2 || n == 0) return;
    std::vector<int> order(n);
    if (!ListView_GetColumnOrderArray(p.list, static_cast<int>(n), order.data())) return;
    std::vector<ShownColumn> c;
    for (int slot : order) {
        const int w = MulDiv(ListView_GetColumnWidth(p.list, slot), 96, app.dpi);
        c.push_back({p.slots[static_cast<size_t>(slot)], std::max(w, 20)});
    }
    p.columns[p.layout] = std::move(c);
}

static void build_columns(Pane &p, int layout) {
    std::vector<ShownColumn> c;
    if (layout == 2) c = {{COL_NAME, 280}, {COL_TYPE, 110}, {COL_SIZE, 90}, {COL_MODIFIED, 130}};
    else c = p.columns[layout];
    SendMessageW(p.list, WM_SETREDRAW, FALSE, 0);
    while (ListView_DeleteColumn(p.list, 0)) {}
    p.layout = layout;
    // The list draws the icon and edits names in its column 0, wherever that is shown.
    p.slots.assign(1, COL_NAME);
    for (const ShownColumn &x : c) if (x.id != COL_NAME) p.slots.push_back(x.id);
    std::vector<int> order;
    for (const ShownColumn &x : c) {
        order.push_back(static_cast<int>(std::find(p.slots.begin(), p.slots.end(), x.id) - p.slots.begin()));
    }
    for (size_t i = 0; i < p.slots.size(); ++i) {
        const ColumnDef &d = column_def(p.slots[i]);
        const wchar_t *title = layout == 2 && d.id == COL_MODIFIED ? L"Free space" : layout == 2 && d.id == COL_SIZE ? L"Total size" : d.title;
        LVCOLUMNW lc = {};
        lc.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM | LVCF_FMT;
        lc.pszText = const_cast<wchar_t *>(title);
        lc.cx = scale(std::find_if(c.begin(), c.end(), [&](const ShownColumn &x) { return x.id == d.id; })->width);
        lc.fmt = d.right ? LVCFMT_RIGHT : LVCFMT_LEFT;
        lc.iSubItem = static_cast<int>(i);
        SendMessageW(p.list, LVM_INSERTCOLUMNW, i, reinterpret_cast<LPARAM>(&lc));
    }
    ListView_SetColumnOrderArray(p.list, static_cast<int>(order.size()), order.data());
    show_sort_arrow(p);
    SendMessageW(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, TRUE);
}

// Show the columns for what the pane is showing.
static void use_layout(Pane &p) {
    const int want = p.dupe ? 3 : p.searching ? 1 : p.rows && p.rows->kind == Listing::DRIVES ? 2 : 0;
    if (want == p.layout) return;
    pane_capture_columns(p);
    build_columns(p, want);
}

void pane_toggle_column(Pane &p, int id) {
    if (p.layout < 0 || p.layout == 2 || id == COL_NAME) return;
    pane_capture_columns(p);
    std::vector<ShownColumn> &c = p.columns[p.layout];
    if (!std::erase_if(c, [&](const ShownColumn &x) { return x.id == id; })) c.push_back({id, column_def(id).width});
    build_columns(p, p.layout);
}

static std::vector<ShownColumn> search_columns() {
    std::vector<ShownColumn> c = default_columns();
    c.push_back({COL_FOLDER, column_def(COL_FOLDER).width});
    return c;
}

// Copies often have the same name, so where they are matters most.
std::vector<ShownColumn> duplicate_columns() { return {{COL_NAME, 200}, {COL_FOLDER, 300}, {COL_SIZE, 84}, {COL_MODIFIED, 140}, {COL_TYPE, 170}}; }

void pane_reset_columns(Pane &p) {
    if (p.layout < 0 || p.layout == 2) return;
    p.columns[p.layout] = p.layout == 3 ? duplicate_columns() : p.layout == 1 ? search_columns() : default_columns();
    build_columns(p, p.layout);
}

void pane_fit_columns(Pane &p) {
    for (int i = 0; i < static_cast<int>(p.slots.size()); ++i) {
        ListView_SetColumnWidth(p.list, i, LVSCW_AUTOSIZE);
        // The control measures rows only; keep room for the title and sort arrow.
        const ColumnDef &d = column_def(p.slots[static_cast<size_t>(i)]);
        const int least = ListView_GetStringWidth(p.list, d.title) + scale(32);
        if (ListView_GetColumnWidth(p.list, i) < least) ListView_SetColumnWidth(p.list, i, least);
    }
}

static const uint32_t k_icons_max = 500000;    // beyond this the list's pixel positions overflow
static int picture_size() { return scale(256); }
static int caption_height() { return scale(40); }

void pane_make_icon_list(Pane &p) {
    // Holds no pictures: it only tells the list how much room one takes.
    HIMAGELIST il = ImageList_Create(picture_size(), picture_size(), ILC_COLOR32, 1, 1);
    HIMAGELIST old = ListView_SetImageList(p.list, il, LVSIL_NORMAL);
    if (old) ImageList_Destroy(old);
    ListView_SetIconSpacing(p.list, picture_size() + scale(20), picture_size() + caption_height() + scale(16));
}

static void apply_view(Pane &p) {
    const bool icons = p.icons && (!p.rows || p.rows->count() <= k_icons_max);
    const DWORD want = icons ? LV_VIEW_ICON : LV_VIEW_DETAILS;
    if (ListView_GetView(p.list) != want) ListView_SetView(p.list, want);
}
static bool shows_icons(const Pane &p) { return ListView_GetView(p.list) == LV_VIEW_ICON; }

void pane_set_view(Pane &p, bool icons) {
    if (icons && p.rows && p.rows->count() > k_icons_max) {
        set_status(L"Too many rows for Extra Large icons. Narrow the search first.");
        return;
    }
    p.icons = icons;
    apply_view(p);
    const int f = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED);
    if (f >= 0) ListView_EnsureVisible(p.list, f, FALSE);
    InvalidateRect(p.list, nullptr, TRUE);
}

static void set_searching(Pane &p, bool on) { p.searching = on; }

std::vector<uint32_t> pane_selection(const Pane &p, size_t limit) {
    std::vector<uint32_t> out;
    if (!p.rows) return out;
    for (int i = -1; out.size() < limit && (i = ListView_GetNextItem(p.list, i, LVNI_SELECTED)) >= 0;) {
        if (static_cast<uint32_t>(i) < p.rows->count()) out.push_back(static_cast<uint32_t>(i));
    }
    return out;
}

static void select_rows(Pane &p, const std::vector<uint32_t> &rows) {
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED);
    for (uint32_t i : rows) ListView_SetItemState(p.list, static_cast<int>(i), LVIS_SELECTED, LVIS_SELECTED);
}

static Place place_of(const Pane &p) {
    Place at;
    if (!p.rows) return at;
    at.known = true;
    at.top_row = ListView_GetTopIndex(p.list);
    at.focus_row = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED);
    const int n = static_cast<int>(p.rows->count());
    if (at.top_row < n) at.top = p.rows->key(static_cast<uint32_t>(at.top_row));
    if (at.focus_row >= 0 && at.focus_row < n) at.focus = p.rows->key(static_cast<uint32_t>(at.focus_row));
    if (ListView_GetSelectedCount(p.list) <= 100000) {
        for (uint32_t i : pane_selection(p, 100000)) at.chosen.push_back(p.rows->key(i));
    }
    return at;
}

// Rows known from `keep` stay selected and in view.
static void show_rows(Pane &p, ListingPtr rows, RowKey select, const Place &keep) {
    std::vector<RowKey> chosen;
    if (!select.empty()) {
        if (!keep.known) chosen.push_back(select);
    } else if (keep.known) {
        select = keep.focus;
        chosen = keep.chosen;
    }
    p.drop_row = -1;
    p.rows = std::move(rows);
    const int n = p.rows ? static_cast<int>(p.rows->count()) : 0;

    use_layout(p);
    SendMessageW(p.list, WM_SETREDRAW, FALSE, 0);
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    apply_view(p);
    ListView_SetItemCountEx(p.list, n, LVSICF_NOSCROLL);
    if (n > 0) {
        if (!chosen.empty()) select_rows(p, p.rows->find_all(chosen));
        int64_t at = select.empty() ? -1 : p.rows->find(select);
        int focus = at >= 0 ? static_cast<int>(at) : std::clamp(keep.focus_row, 0, n - 1);
        ListView_SetItemState(p.list, focus, LVIS_FOCUSED, LVIS_FOCUSED);
        ListView_SetSelectionMark(p.list, focus);
        if (!keep.known) {
            ListView_EnsureVisible(p.list, focus, FALSE);
        } else if (!shows_icons(p)) {
            int64_t t = p.rows->find(keep.top);
            int want = t >= 0 ? static_cast<int>(t) : std::min(keep.top_row, n - 1);
            RECT r;
            if (ListView_GetItemRect(p.list, 0, &r, LVIR_BOUNDS)) {
                ListView_Scroll(p.list, 0, (want - ListView_GetTopIndex(p.list)) * (r.bottom - r.top));
            }
        }
    }
    show_sort_arrow(p);
    SendMessageW(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, TRUE);
}

void pane_replace_rows(Pane &p, ListingPtr rows) {
    if (p.busy) *p.cancel = true;              // sorting the old ones
    p.busy = false;
    p.request++;
    KillTimer(app.hwnd, IDT_BUSY + static_cast<UINT_PTR>(p.index()));
    show_rows(p, std::move(rows), {}, place_of(p));
}

void pane_select_rows(Pane &p, const std::vector<uint32_t> &rows) {
    SendMessageW(p.list, WM_SETREDRAW, FALSE, 0);
    select_rows(p, rows);
    SendMessageW(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, TRUE);
}

// After a file operation: select what it made, once it is on screen.
static void select_made(Pane &p) {
    if (p.after.keys.empty() || !p.rows || p.searching || !same_text(p.after.folder, p.path)) return;
    std::vector<uint32_t> rows = p.rows->find_all(p.after.keys);
    if (rows.empty()) return;                  // not there yet
    const bool edit = std::exchange(p.after.edit, false);
    p.after.keys.clear();
    select_rows(p, rows);
    const int first = static_cast<int>(rows[0]);
    ListView_SetItemState(p.list, first, LVIS_FOCUSED, LVIS_FOCUSED);
    ListView_SetSelectionMark(p.list, first);
    ListView_EnsureVisible(p.list, first, FALSE);
    if (edit && GetActiveWindow() == app.hwnd) {
        SetFocus(p.list);
        ListView_EditLabel(p.list, first);
    }
}

void pane_show_path(Pane &p) {
    set_text(p.edt_path, p.target.empty() ? L"This PC" : p.target);
    tabs_update(p);
}

// ---- Background requests ---------------------------------------------------

static uint64_t begin(Pane &p, ResultKind kind, const wchar_t *busy_text) {
    if (p.cancel) *p.cancel = true;
    p.cancel = make_cancel();
    p.busy = true;
    p.busy_with = kind;
    p.busy_text = busy_text;
    p.started = GetTickCount64();
    // Say what is happening only if it takes long enough to notice.
    SetTimer(app.hwnd, IDT_BUSY + static_cast<UINT_PTR>(p.index()), 250, nullptr);
    return ++p.request;
}

struct ReadRequest {
    std::wstring path;
    RowKey       select;
    bool         typed = false;         // check spelling, and accept a file
    bool         or_parent = false;     // if it is gone, show the nearest folder that is not
    fdb_type_filter_t only = FDB_TYPE_ANY;
    IndexSetPtr  unless_same;           // nothing to do if folder sizes are as they were there
};

static void read_in_background(Pane &p, ReadRequest rq, ResultKind kind) {
    const uint64_t request = begin(p, kind, kind == ResultKind::REFRESH ? L"Refreshing..." : L"Opening...  (Esc stops)");
    run_in_background([hwnd = app.hwnd, watch = &app.watch, index = app.catalog.set(), pane = p.index(), request, kind,
                       cancel = p.cancel, order = effective_order(p, false), rq = std::move(rq)]() mutable {
        auto res = std::make_unique<PaneResult>(PaneResult{pane, request, kind, nullptr, {}, {}, {}});
        res->index = index;
        if (rq.unless_same && same_index_size(rq.path, rq.unless_same, index)) {
            res->unchanged = true;
            post_result(hwnd, WM_APP_PANE_RESULT, 0, std::move(res));
            return;
        }
        if (rq.typed && !rq.path.empty()) {
            DWORD a = GetFileAttributesW(long_path(rq.path).c_str());
            if (a != INVALID_FILE_ATTRIBUTES) {
                rq.path = true_case(rq.path);
                if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
                    rq.select.name = leaf_name(rq.path);
                    rq.path = parent_path(rq.path);
                }
            }
        }
        for (;;) {
            watch->prepare(pane, request, rq.path);
            if (rq.path.empty()) {
                res->rows = make_drive_listing(read_drives(), order);
                break;
            }
            auto data = std::make_shared<FolderData>();
            DWORD e = read_folder(rq.path, cancel, *data);
            if (cancelled(cancel)) return;
            if (e == 0) {
                if (rq.only != FDB_TYPE_ANY) {
                    std::erase_if(data->rows, [&](const FolderRow &r) { return r.folder() != (rq.only == FDB_TYPE_DIR); });
                }
                add_index_sizes(*data, index);
                res->rows = make_folder_listing(std::move(data), order);
                break;
            }
            bool gone = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_DIRECTORY ||
                        e == ERROR_NOT_READY || e == ERROR_INVALID_DRIVE;
            if (!rq.or_parent || !gone) {
                res->message = error_text(e);
                break;
            }
            rq.select.name = leaf_name(rq.path);
            rq.path = parent_path(rq.path);
        }
        res->path = rq.path;
        res->select = rq.select;
        ULARGE_INTEGER avail, total;
        if (res->rows && !rq.path.empty() && GetDiskFreeSpaceExW(long_path(rq.path).c_str(), &avail, &total, nullptr)) {
            res->free_bytes = avail.QuadPart;
            res->capacity = total.QuadPart;
        }
        post_result(hwnd, WM_APP_PANE_RESULT, 0, std::move(res));
    });
}

static void clear_query(Pane &p) {
    p.query.text.clear();
    p.query.type.clear();
    p.query.size.clear();
    p.query.date.clear();
    if (&p == &app.pane()) query_to_controls(p.query);
}

void pane_open(Pane &p, const std::wstring &path, const RowKey &select) {
    if (p.dupe) {
        tab_new(p, path, select);
        return;
    }
    p.place = {};
    p.nav = Pane::NAV_NEW;
    clear_query(p);
    p.target = path;
    pane_show_path(p);
    ReadRequest rq;
    rq.path = path;
    rq.select = select;
    // Nothing on screen yet: always end up somewhere.
    rq.or_parent = !p.rows;
    read_in_background(p, std::move(rq), ResultKind::FOLDER);
}

// ---- Tabs ------------------------------------------------------------------

void pane_leave(Pane &p) {
    if (!p.renaming.empty()) ListView_CancelEditLabel(p.list);
    if (p.index() == app.active) query_from_screen();
    if (p.dupe) dupes_left(p);
    if (p.rows) {
        p.place = place_of(p);
        // Only the paths mean anything once the index has changed.
        p.place.top.from = p.place.focus.from = nullptr;
        for (RowKey &k : p.place.chosen) k.from = nullptr;
    }
    if (p.busy) *p.cancel = true;
    p.busy = p.changed = p.outdated = false;
    p.request++;
    for (UINT_PTR t : {IDT_BUSY, IDT_CHANGED, IDT_OUTDATED}) KillTimer(app.hwnd, t + static_cast<UINT_PTR>(p.index()));
    p.nav = Pane::NAV_NEW;
    // An index that is replaced must not live on in a tab nobody looks at. Results are
    // found again on return.
    if (p.searching) p.rows.reset();
    p.checked.clear();
    p.sizes_from.reset();
}

void pane_enter(Pane &p) {
    if (p.index() == app.active) query_to_controls(p.query);
    pane_show_path(p);
    EnableWindow(p.btn_up, !p.path.empty() && !p.dupe);
    if (p.dupe) p.rows = dupes_rows(p);
    set_text(p.lbl_info, p.rows ? p.rows->summary() : std::wstring());
    show_rows(p, p.rows, {}, p.rows ? p.place : Place());
    if (p.dupe) {
        p.place = {};
        dupes_entered(p);
        return;
    }
    if (p.has_query()) {
        pane_run_query(p);
    } else if (p.rows && p.path == p.target) {
        p.place = {};
        pane_refresh(p);                       // it was not watched meanwhile
    } else {
        ReadRequest rq;
        rq.path = p.target;
        rq.select = std::exchange(p.select, {});
        rq.typed = std::exchange(p.typed, false);
        rq.or_parent = !p.rows;
        read_in_background(p, std::move(rq), ResultKind::FOLDER);
    }
    update_bars();
}

void pane_open_typed(Pane &p) {
    ReadRequest rq;
    if (!clean_typed_path(get_text(p.edt_path), rq.path)) {
        set_text(p.lbl_info, L"Type a full path, such as  D:\\Music  or  \\\\server\\share");
        MessageBeep(MB_ICONWARNING);
        return;
    }
    if (p.dupe) {
        tab_new(p, rq.path, {}, true, true);
        SetFocus(p.list);
        return;
    }
    rq.typed = true;
    p.place = {};
    p.nav = Pane::NAV_NEW;
    clear_query(p);
    p.target = rq.path;
    read_in_background(p, std::move(rq), ResultKind::FOLDER);
    SetFocus(p.list);
}

void pane_go_up(Pane &p) {
    if (p.target.empty() || p.dupe) return;
    const std::wstring up = parent_path(p.target);
    if (p.searching && p.query.in_folder && !up.empty()) {
        p.path = p.target = up;
        pane_show_path(p);
        pane_run_query(p);
        return;
    }
    RowKey select;
    select.name = up.empty() ? p.target : leaf_name(p.target);
    pane_open(p, up, select);
}

void pane_go(Pane &p, bool forward) {
    if (p.dupe) return;
    if (p.searching && !forward) {
        pane_open(p, p.target);                // back from the results to the folder
        return;
    }
    const std::vector<std::wstring> &from = forward ? p.forward : p.back;
    if (from.empty()) return;
    const std::wstring to = from.back();
    RowKey select;
    if (!p.path.empty() && same_text(parent_path(p.path), to)) select.name = to.empty() ? p.path : leaf_name(p.path);
    pane_open(p, to, select);
    p.nav = forward ? Pane::NAV_FORWARD : Pane::NAV_BACK;
}

void pane_refresh(Pane &p) {
    if (p.dupe) {
        dupes_check(p);
        return;
    }
    if (p.searching || p.has_query()) {
        p.checked.clear();
        pane_run_query(p);
        return;
    }
    ReadRequest rq;
    rq.path = p.target;
    rq.or_parent = true;
    rq.only = resolve_filters(p.query).type;
    read_in_background(p, std::move(rq), ResultKind::REFRESH);
}

static void search_in_background(Pane &p, ResultKind kind) {
    const uint64_t request = begin(p, kind, kind == ResultKind::AGAIN ? L"Updating the results..." : L"Searching...  (Esc stops)");
    run_in_background([hwnd = app.hwnd, index = app.catalog.set(), pane = p.index(), request, kind, cancel = p.cancel,
                       order = effective_order(p, true), path = p.path, problem = app.catalog.problem(), rq = p.last_search] {
        SearchOutcome o = run_search(index, rq, order, cancel);
        if (cancelled(cancel)) return;
        if (index->drives().empty() && !problem.empty()) o.message = problem;
        auto r = std::make_unique<PaneResult>(
            PaneResult{pane, request, kind, std::move(o.listing), path, {}, std::move(o.message), o.clear, o.damaged});
        r->culprit = std::move(o.culprit);
        post_result(hwnd, WM_APP_PANE_RESULT, 0, std::move(r));
    });
}

// A search typed in a tab for duplicates gets its own, without disturbing the typing.
static void search_in_new_tab(Pane &p) {
    if (!p.has_query()) return;
    const HWND focus = GetFocus();
    DWORD from = 0, to = 0;
    SendMessageW(focus, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
    TabState t;
    t.path = t.target = p.target;
    t.query = p.query;
    query_to_controls(p.query = {});
    tab_add(p, std::move(t));
    if (focus && GetFocus() == focus) SendMessageW(focus, EM_SETSEL, from, static_cast<LPARAM>(to));
}

void pane_run_query(Pane &p) {
    Filters f = resolve_filters(p.query);
    if (f.size_invalid) {
        // Keep the previous rows while the user is still typing.
        set_text(p.lbl_info, L"Size not understood. Try  > 100 MB  or  10 MB - 2 GB");
        return;
    }
    if (f.date_invalid) {
        set_text(p.lbl_info, L"Date not understood. Try  2024  or  > 2024-05-17  or  last 7 days");
        return;
    }
    if (p.dupe) {
        search_in_new_tab(p);
        return;
    }
    if (!p.has_query()) {
        ReadRequest rq;
        rq.path = p.target;
        rq.or_parent = true;
        rq.only = f.type;
        read_in_background(p, std::move(rq), p.searching ? ResultKind::FOLDER : ResultKind::REFRESH);
        return;
    }
    SearchRequest rq;
    rq.text = p.query.text;
    rq.ignore_case = p.query.ignore_case;
    rq.name_only = p.query.name_only;
    if (p.query.in_folder) rq.inside = p.target;
    rq.type = f.type;
    rq.extensions = std::move(f.extensions);
    rq.by_size = f.by_size;
    rq.min_size = f.min_size;
    rq.max_size = f.max_size;
    rq.by_date = f.by_date;
    rq.min_date = f.min_date;
    rq.max_date = f.max_date;
    p.last_search = std::move(rq);
    search_in_background(p, ResultKind::SEARCH);
}

static void sort_in_background(Pane &p) {
    const uint64_t request = begin(p, ResultKind::SORT, L"Sorting...  (Esc stops)");
    run_in_background([hwnd = app.hwnd, pane = p.index(), request, rows = p.rows, path = p.path, cancel = p.cancel,
                       order = effective_order(p, p.searching)] {
        ListingPtr sorted = rows->sorted(order, cancel);
        if (cancelled(cancel)) return;
        const bool failed = !sorted;           // only search results can fail to sort
        post_result(hwnd, WM_APP_PANE_RESULT, 0, std::make_unique<PaneResult>(
            PaneResult{pane, request, ResultKind::SORT, std::move(sorted), path, {}, {}, false, failed}));
    });
}

void pane_sort(Pane &p, Order order) {
    if (p.layout != 2 && (!column_sortable(order.column, p.searching) || (p.dupe && order.column == COL_CREATED))) {
        set_text(p.lbl_info, std::wstring(L"Cannot sort by ") + column_def(order.column).title +
                 (p.dupe ? L" here." : p.searching ? L" in search results." : L" yet."));
        return;
    }
    p.order = order;
    // If busy, the answer is sorted when it arrives.
    if (p.rows && !p.busy) sort_in_background(p);
}

void pane_set_order(Pane &p, int column) {
    Order shown = p.rows ? p.rows->order : p.order;
    // Biggest and newest first are what people want.
    pane_sort(p, shown.column == column ? Order{column, !shown.descending}
        : Order{column, column == COL_SIZE || column == COL_MODIFIED || column == COL_CREATED || column == COL_ACCESSED});
}

// ---- Stopping --------------------------------------------------------------

bool pane_can_stop(const Pane &p) {
    if (p.dupe && dupes_can_stop(p)) return true;
    return p.busy && p.rows && p.busy_with != ResultKind::REFRESH && p.busy_with != ResultKind::AGAIN;
}

void pane_stop(Pane &p) {
    if (!pane_can_stop(p)) return;
    if (p.dupe && dupes_can_stop(p)) {
        dupes_stop(p);
        return;
    }
    *p.cancel = true;
    p.request++;                               // its answer may already be on the way
    p.busy = false;
    KillTimer(app.hwnd, IDT_BUSY + static_cast<UINT_PTR>(p.index()));
    p.nav = Pane::NAV_NEW;
    switch (p.busy_with) {
        case ResultKind::SEARCH:
            set_text(p.lbl_info, L"Search stopped. Press Enter in the search box to start it again.");
            break;
        case ResultKind::SORT:
            p.order = p.rows->order;
            set_text(p.lbl_info, L"Sorting stopped. " + p.rows->summary());
            break;
        default:
            p.target = p.path;
            pane_show_path(p);
            set_text(p.lbl_info, L"Stopped opening the folder.");
    }
    if (p.changed) pane_on_changed(p.index());
    update_bars();
}

static void check_indexes(bool again);

// An index contradicts itself or cannot be read. Its answers cannot be trusted.
void give_up_index(const IndexPtr &damaged) {
    app.catalog.give_up(damaged);
    show_index_status(true);
}

static ResultSpot spot_of(const IndexSet &index, uint32_t id) {
    const IndexSet::Part &part = index.part_of(id);
    return {part.index, id - part.first};
}

// Forget what was checked in indexes that are no longer in use.
static void keep_checked(Pane &p, const IndexSetPtr &now) {
    std::erase_if(p.checked, [&](const auto &c) {
        return !now || std::none_of(now->parts().begin(), now->parts().end(), [&](const IndexSet::Part &x) { return x.index == c.first.first; });
    });
}

// ---- Following the index ---------------------------------------------------

// What is on screen may not match the index any more. Look again soon, but not more
// often than people can follow, nor for more than about a tenth of the time.
static void mark_outdated(Pane &p) {
    if (p.dupe) return;                        // too much work to do again unasked
    if (std::exchange(p.outdated, true)) return;
    const ULONGLONG rest = p.searching ? std::clamp<ULONGLONG>(10 * p.search_ms, 2000, 10000) : std::max<ULONGLONG>(10000, 20 * p.read_ms);
    const ULONGLONG since = GetTickCount64() - p.updated_at;
    SetTimer(app.hwnd, IDT_OUTDATED + static_cast<UINT_PTR>(p.index()), static_cast<UINT>(since < rest ? std::max<ULONGLONG>(rest - since, 50) : 50), nullptr);
}

static void update_outdated(Pane &p) {
    if (!p.outdated || IsIconic(app.hwnd)) return;
    if (!p.searching && (p.path.empty() || p.path != p.target)) {
        p.outdated = p.busy;                   // This PC shows nothing from the index
        if (!p.busy) return;
    }
    // Not while the user is in the middle of something with these rows.
    const bool many = p.searching && ListView_GetSelectedCount(p.list) > 1000;
    if (p.busy || many || !p.renaming.empty() || GetCapture() || GetAsyncKeyState(VK_LBUTTON) < 0) {
        SetTimer(app.hwnd, IDT_OUTDATED + static_cast<UINT_PTR>(p.index()), many ? 3000 : 500, nullptr);
        return;
    }
    p.outdated = false;
    p.updated_at = GetTickCount64();
    if (p.searching) {
        search_in_background(p, ResultKind::AGAIN);
        return;
    }
    ReadRequest rq;
    rq.path = p.target;
    rq.or_parent = true;
    rq.only = resolve_filters(p.query).type;
    rq.unless_same = p.sizes_from;
    read_in_background(p, std::move(rq), ResultKind::REFRESH);
}

void panes_on_restored() {
    for (Pane &p : app.panes) if (p.outdated) SetTimer(app.hwnd, IDT_OUTDATED + static_cast<UINT_PTR>(p.index()), 50, nullptr);
}

// Windows made a file for its New menu, and does not say which: the row that was not there before.
static void find_new_item(Pane &p, const Listing &now) {
    if (p.expect.until < GetTickCount64() || !p.rows || p.rows->kind != Listing::FOLDER || now.kind != Listing::FOLDER ||
        !same_text(p.expect.folder, p.path) || now.count() != p.rows->count() + 1) return;
    for (uint32_t i = 0; i < now.count(); ++i) {
        const RowKey k = now.key(i);
        if (p.rows->find(k) >= 0) continue;
        p.after.folder = p.path;
        p.after.keys = {k};
        p.after.edit = true;
        p.expect.until = 0;
        return;
    }
}

void pane_on_result(LPARAM lp) {
    auto r = take_result<PaneResult>(lp);
    Pane &p = app.panes[r->pane];
    if (r->request != p.request) return;
    p.busy = false;
    KillTimer(app.hwnd, IDT_BUSY + static_cast<UINT_PTR>(r->pane));

    const bool folder = r->kind == ResultKind::FOLDER || r->kind == ResultKind::REFRESH;
    if (folder) p.read_ms = GetTickCount64() - p.started;

    if (r->kind == ResultKind::SEARCH || r->kind == ResultKind::AGAIN) p.search_ms = GetTickCount64() - p.started;

    if (r->damaged) {
        r->message = L"A search index is damaged.";
        if (r->kind == ResultKind::SORT) p.order = p.rows->order;
        if (r->culprit) {
            give_up_index(r->culprit);
            r->message = app.catalog.problem();
            if (r->kind != ResultKind::SORT && !app.catalog.set()->drives().empty()) {
                search_in_background(p, ResultKind::SEARCH);        // in the others
                return;
            }
        } else {
            check_indexes(true);               // to find out which
        }
    }
    if (r->unchanged) {
        p.sizes_from = r->index;
        if (p.rows) set_text(p.lbl_info, p.rows->summary());
        if (p.changed) pane_on_changed(r->pane);
        return;
    }
    if (!r->rows && r->kind == ResultKind::AGAIN && p.rows) {
        set_text(p.lbl_info, p.rows->summary());                    // better than nothing
        return;
    }
    if (!r->rows) {
        if (folder) {
            // Could not open it: stay where we were.
            p.nav = Pane::NAV_NEW;
            p.target = p.path;
            pane_show_path(p);
            if (!p.rows && !r->path.empty()) { // a new tab
                set_status(r->path + L":  " + r->message);
                pane_open(p, L"");
                return;
            }
        } else if (r->clear) {
            set_searching(p, true);
            show_rows(p, nullptr, {}, {});
        }
        set_text(p.lbl_info, r->message);
        if (p.changed) pane_on_changed(r->pane);
        return;
    }

    if (r->kind == ResultKind::REFRESH && !p.renaming.empty()) {
        // New rows would close the box the user is typing a name in.
        SetTimer(app.hwnd, IDT_CHANGED + static_cast<UINT_PTR>(r->pane), 400, nullptr);
        return;
    }
    if (r->kind == ResultKind::AGAIN && !p.renaming.empty()) {
        mark_outdated(p);
        return;
    }
    bool keep = r->kind == ResultKind::SORT || r->kind == ResultKind::AGAIN || (r->kind == ResultKind::REFRESH && r->path == p.path);
    bool same = (r->kind == ResultKind::REFRESH || r->kind == ResultKind::AGAIN) && p.rows && p.rows->same_rows(*r->rows);
    if (folder) {
        app.watch.commit(r->pane, r->request);
        bool moved = p.path != r->path || p.target != r->path;
        if (r->kind == ResultKind::FOLDER && p.rows && p.path != r->path) {
            auto pop = [](std::vector<std::wstring> &v) { if (!v.empty()) v.pop_back(); };
            if (p.nav == Pane::NAV_BACK) pop(p.back);
            if (p.nav == Pane::NAV_FORWARD) pop(p.forward);
            if (p.nav == Pane::NAV_NEW) p.forward.clear();
            (p.nav == Pane::NAV_BACK ? p.forward : p.back).push_back(p.path);
            if (p.back.size() > 100) p.back.erase(p.back.begin());
        }
        p.nav = Pane::NAV_NEW;
        if (p.path != r->path) p.details.clear();
        p.free_bytes = r->free_bytes;
        p.capacity = r->capacity;
        p.path = p.target = r->path;
        if (moved || GetFocus() != p.edt_path) pane_show_path(p);
        EnableWindow(p.btn_up, !p.path.empty());
        set_searching(p, false);
        p.checked.clear();
        p.sizes_from = r->index;
    } else if (r->kind != ResultKind::SORT) {
        keep_checked(p, index_of(*r->rows));
        set_searching(p, true);
        p.sizes_from.reset();
    }
    if (r->kind != ResultKind::SORT) {
        // These rows are from now, or the index changed while they were on their way.
        KillTimer(app.hwnd, IDT_OUTDATED + static_cast<UINT_PTR>(r->pane));
        p.outdated = false;
        if ((folder ? r->index : index_of(*r->rows)) != app.catalog.set()) mark_outdated(p);
    }
    Place place = keep ? place_of(p) : p.place;
    if (r->kind != ResultKind::SORT) p.place = {};
    if (!same) {
        find_new_item(p, *r->rows);
        show_rows(p, r->rows, r->select, place);
    }
    else if (r->kind == ResultKind::AGAIN) p.rows = r->rows;        // lets go of the older index
    set_text(p.lbl_info, p.rows->summary());
    tabs_update(p);
    if (folder) select_made(p);
    update_bars();

    if (!(p.rows->order == effective_order(p, p.searching)) && p.rows->kind != Listing::DRIVES) sort_in_background(p);
    else if (p.changed) pane_on_changed(r->pane);
}

// The folder on screen changed on disk.
void pane_on_changed(int which) {
    app.watch.acknowledge(which);
    Pane &p = app.panes[which];
    p.changed = false;
    if (p.searching) return;                   // it is read again when the search is cleared
    if (p.busy) {
        p.changed = true;
        return;
    }
    // Gather bursts, and never spend more than about a sixth of the time reading.
    ULONGLONG since = GetTickCount64() - p.started, wait = std::min<ULONGLONG>(p.read_ms * 5, 10000);
    ULONGLONG delay = std::max<ULONGLONG>(100, since < wait ? wait - since : 0);
    SetTimer(app.hwnd, IDT_CHANGED + static_cast<UINT_PTR>(which), static_cast<UINT>(delay), nullptr);
}

void pane_on_timer(Pane &p, UINT_PTR base) {
    KillTimer(app.hwnd, base + static_cast<UINT_PTR>(p.index()));
    if (base == IDT_BUSY && p.busy) set_text(p.lbl_info, p.busy_text);
    if (base == IDT_OUTDATED) update_outdated(p);
    if (base == IDT_CHANGED) {
        if (p.busy) p.changed = true;
        else if (!p.renaming.empty()) SetTimer(app.hwnd, base + static_cast<UINT_PTR>(p.index()), 400, nullptr);
        else if (!p.searching) pane_refresh(p);
    }
}

// ---- Checking search results against the disk -------------------------------

static void check_visible(Pane &p) {
    if (p.checking || !p.rows || p.rows->kind != Listing::SEARCH) return;
    const int last = std::min(p.check_to, static_cast<int>(p.rows->count()) - 1);
    const IndexSetPtr index = index_of(*p.rows);
    std::vector<std::pair<ResultSpot, std::wstring>> todo;
    for (int i = std::max(p.check_from, 0); i <= last && todo.size() < 200; ++i) {
        const ResultSpot spot = spot_of(*index, p.rows->id(static_cast<uint32_t>(i)));
        if (!p.checked.count(spot)) todo.emplace_back(spot, p.rows->path(static_cast<uint32_t>(i)));
    }
    if (todo.empty()) return;
    p.checking = true;
    run_in_background([hwnd = app.hwnd, pane = p.index(), index, todo = std::move(todo)] {
        auto r = std::make_unique<CheckResult>();
        r->pane = pane;
        r->index = index;
        for (const auto &[spot, path] : todo) {
            WIN32_FILE_ATTRIBUTE_DATA d;
            Checked c;
            if (GetFileAttributesExW(long_path(path).c_str(), GetFileExInfoStandard, &d)) {
                c.size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
                c.modified = (static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
                auto ticks = [](const FILETIME &f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
                c.created = ticks(d.ftCreationTime);
                c.accessed = ticks(d.ftLastAccessTime);
                c.attributes = d.dwFileAttributes;
            } else {
                DWORD e = GetLastError();
                c.missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_NOT_READY;
                c.known = c.missing;           // e.g. access denied says nothing
            }
            r->rows.emplace_back(spot, c);
        }
        post_result(hwnd, WM_APP_ROWS_CHECKED, 0, std::move(r));
    });
}

void pane_on_checked(LPARAM lp) {
    auto r = take_result<CheckResult>(lp);
    Pane &p = app.panes[r->pane];
    p.checking = false;
    if (!p.rows || p.rows->kind != Listing::SEARCH) return;
    for (auto &[spot, c] : r->rows) p.checked[spot] = c;
    keep_checked(p, index_of(*p.rows));
    InvalidateRect(p.list, nullptr, FALSE);
    check_visible(p);
}

void pane_recheck(Pane &p) {
    p.checked.clear();
    check_visible(p);
}

// ---- Columns read from inside files ----------------------------------------

static void start_details(Pane &p) {
    if (p.details_busy || p.details_wanted.empty()) return;
    std::vector<int> columns;
    std::vector<std::wstring> properties;
    for (int c : p.slots) if (column_is_property(c)) { columns.push_back(c); properties.push_back(column_def(c).property); }
    auto files = std::exchange(p.details_wanted, {});
    if (columns.empty()) return;
    // The rest are asked for again when the list next draws, if still in view.
    if (files.size() > 16) files.resize(16);
    p.details_busy = true;
    run_in_background([hwnd = app.hwnd, reader = &app.details, pane = p.index(), columns = std::move(columns),
                       properties = std::move(properties), files = std::move(files)] {
        auto r = std::make_unique<DetailsResult>();
        r->pane = pane;
        r->columns = columns;
        for (const auto &[path, modified] : files) {
            Details d;
            d.modified = modified;
            d.text = reader->read(path, properties);
            r->files.emplace_back(path, std::move(d));
        }
        post_result(hwnd, WM_APP_DETAILS, 0, std::move(r));
    });
}

void pane_on_details(LPARAM lp) {
    auto r = take_result<DetailsResult>(lp);
    Pane &p = app.panes[r->pane];
    p.details_busy = false;
    if (p.details.size() > 20000) p.details.clear();
    for (auto &[path, d] : r->files) {
        Details &to = p.details[path];
        if (to.modified != d.modified || to.text.empty()) {
            to = Details();
            to.modified = d.modified;
            to.text.resize(COL_COUNT - COL_DISK_SIZE);
        }
        for (size_t i = 0; i < r->columns.size(); ++i) {
            const int bit = r->columns[i] - COL_DISK_SIZE;
            to.text[static_cast<size_t>(bit)] = std::move(d.text[i]);
            to.have |= 1ull << bit;
        }
    }
    InvalidateRect(p.list, nullptr, FALSE);
    start_details(p);
}

static std::wstring details_text(Pane &p, uint32_t i, int column, uint64_t modified) {
    if (p.rows->kind == Listing::DRIVES) return {};
    std::wstring path = p.rows->path(i);
    const int bit = column - COL_DISK_SIZE;
    auto it = p.details.find(path);
    if (it != p.details.end() && it->second.modified == modified && (it->second.have >> bit & 1)) {
        return it->second.text[static_cast<size_t>(bit)];
    }
    for (auto &w : p.details_wanted) if (w.first == path) return {};
    if (p.details_wanted.size() < 500) p.details_wanted.emplace_back(std::move(path), modified);
    start_details(p);
    return {};
}

// ---- The list control ------------------------------------------------------

static const Checked *checked_row(const Pane &p, uint32_t i) {
    if (p.checked.empty() || p.rows->kind != Listing::SEARCH) return nullptr;
    auto it = p.checked.find(spot_of(*index_of(*p.rows), p.rows->id(i)));
    return it == p.checked.end() || !it->second.known ? nullptr : &it->second;
}

static void on_get_text(Pane &p, NMLVDISPINFOW *di) {
    // The control reads this after the call returns.
    static std::wstring text, scratch;
    if (!p.rows || di->item.iItem < 0 || static_cast<uint32_t>(di->item.iItem) >= p.rows->count()) return;
    const uint32_t i = static_cast<uint32_t>(di->item.iItem);
    RowView v = p.rows->row(i, scratch);
    const Checked *c = checked_row(p, i);

    if (di->item.mask & LVIF_IMAGE) {
        di->item.iImage = icon_for(v.name, v.folder ? FILE_ATTRIBUTE_DIRECTORY : 0u, p.rows->kind == Listing::DRIVES);
    }
    if (!(di->item.mask & LVIF_TEXT)) return;
    text.clear();
    const int column = di->item.iSubItem >= 0 && static_cast<size_t>(di->item.iSubItem) < p.slots.size()
        ? p.slots[static_cast<size_t>(di->item.iSubItem)] : COL_COUNT;
    const bool gone = c && c->missing;
    switch (column) {
        case COL_NAME: text = v.name; break;
        case COL_SIZE: text = size_text(c && !gone && !v.folder ? c->size : v.size); break;
        case COL_TYPE: text = type_of(v); break;
        case COL_MODIFIED:
            if (v.modified_text) text = v.modified_text;
            else if (gone) text = L"No longer there";
            else text = date_text(c ? c->modified : v.modified);
            break;
        case COL_CREATED:    text = date_text(c ? c->created : v.created); break;
        case COL_ACCESSED:   text = date_text(c ? c->accessed : v.accessed); break;
        case COL_ATTRIBUTES: text = attributes_text(c ? c->attributes : v.attributes); break;
        case COL_EXTENSION: {
            size_t dot = v.name.rfind(L'.');
            if (!v.folder && dot != std::wstring_view::npos && dot != 0) text = v.name.substr(dot);
            break;
        }
        case COL_FOLDER: text = parent_path(p.rows->path(i)); break;
        case COL_PATH:   text = p.rows->path(i); break;
        case COL_COUNT:  break;
        default:
            if (!gone) text = details_text(p, i, column, c ? c->modified : v.modified);
    }
    di->item.pszText = text.data();
}

// Hidden and cut items, and results that are no longer on disk, are drawn in grey.
static bool is_faded(Pane &p, uint32_t i, const RowView &v, const Checked *c) {
    if (p.rows->look(i).dim || (c && c->missing) || ((c ? c->attributes : v.attributes) & FILE_ATTRIBUTE_HIDDEN)) return true;
    return !app.cut.empty() && app.cut.count(p.rows->path(i)) > 0;
}

// One item in the Extra Large view.
static RECT icon_cell(const Pane &p, int i) {
    RECT r = {i, 0, 0, 0};
    r.left = LVIR_ICON;
    SendMessageW(p.list, LVM_GETITEMRECT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&r));
    const int mid = (r.left + r.right) / 2, half = picture_size() / 2 + scale(6);
    return {mid - half, r.top, mid + half, r.top + picture_size() + caption_height() + scale(8)};
}

bool pane_over_name(const Pane &p, int row, POINT client) {
    RECT icon = {}, label = {};
    ListView_GetItemRect(p.list, row, &icon, LVIR_ICON);
    ListView_GetItemRect(p.list, row, &label, LVIR_LABEL);
    return client.x >= icon.left && client.x < label.right;
}

// Behind every other group of duplicates
static COLORREF shade() {
    const COLORREF a = theme_colors()->panel, b = theme_colors()->hot;
    return RGB((GetRValue(a) + GetRValue(b)) / 2, (GetGValue(a) + GetGValue(b)) / 2, (GetBValue(a) + GetBValue(b)) / 2);
}

static void draw_icon_item(Pane &p, HDC hdc, uint32_t i) {
    static std::wstring scratch;
    const RowView v = p.rows->row(i, scratch);
    const Checked *c = checked_row(p, i);
    const theme_colors_t *col = theme_colors();
    RECT cell = icon_cell(p, static_cast<int>(i));
    const UINT state = ListView_GetItemState(p.list, static_cast<int>(i), LVIS_SELECTED | LVIS_FOCUSED);
    const bool active = GetFocus() == p.list;
    const bool lit = (state & LVIS_SELECTED) || p.drop_row == static_cast<int>(i);
    HBRUSH bg = CreateSolidBrush(!lit ? (p.rows->look(i).shaded ? shade() : col->panel) : active || p.drop_row == static_cast<int>(i) ? col->selected : col->selected_dim);
    FillRect(hdc, &cell, bg);
    DeleteObject(bg);
    if (active && (state & LVIS_FOCUSED)) {
        HBRUSH edge = CreateSolidBrush(col->accent);
        FrameRect(hdc, &cell, edge);
        DeleteObject(edge);
    }
    RECT box = {cell.left + scale(6), cell.top + scale(2), cell.right - scale(6), cell.top + scale(2) + picture_size()};
    thumb_draw(hdc, box, p.rows->path(i), c ? c->modified : v.modified, c ? c->attributes : v.attributes,
               icon_for(v.name, v.folder ? FILE_ATTRIBUTE_DIRECTORY : 0u, p.rows->kind == Listing::DRIVES));
    if (p.renaming.empty() || !(state & LVIS_FOCUSED)) {
        RECT t = {cell.left + scale(2), box.bottom + scale(2), cell.right - scale(2), box.bottom + scale(2) + caption_height()};
        HGDIOBJ old = SelectObject(hdc, app.font_ui);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, is_faded(p, i, v, c) ? col->text_dim : col->text);
        DrawTextW(hdc, v.name.data(), static_cast<int>(v.name.size()), &t,
                  DT_CENTER | DT_WORDBREAK | DT_EDITCONTROL | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, old);
    }
}

static LRESULT on_draw(Pane &p, NMLVCUSTOMDRAW *cd) {
    if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (cd->nmcd.dwDrawStage != CDDS_ITEMPREPAINT || !p.rows || cd->nmcd.dwItemSpec >= p.rows->count()) return CDRF_DODEFAULT;
    static std::wstring scratch;
    const uint32_t i = static_cast<uint32_t>(cd->nmcd.dwItemSpec);
    if (shows_icons(p)) {
        draw_icon_item(p, cd->nmcd.hdc, i);
        return CDRF_SKIPDEFAULT;
    }
    if (is_faded(p, i, p.rows->row(i, scratch), checked_row(p, i))) cd->clrText = theme_colors()->text_dim;
    if (p.rows->look(i).shaded) {
        cd->clrTextBk = shade();
        HBRUSH under_icon = CreateSolidBrush(shade());
        FillRect(cd->nmcd.hdc, &cd->nmcd.rc, under_icon);
        DeleteObject(under_icon);
    }
    if (p.drop_row == static_cast<int>(i)) cd->clrTextBk = theme_colors()->selected;
    return CDRF_DODEFAULT;
}

// Typing in the list jumps to the next name that starts that way.
static LRESULT on_find(Pane &p, const NMLVFINDITEMW *f) {
    if (!p.rows || !(f->lvfi.flags & (LVFI_STRING | LVFI_PARTIAL)) || !f->lvfi.psz) return -1;
    const std::wstring_view want = f->lvfi.psz;
    const uint32_t n = p.rows->count(), limit = std::min(n, 500000u);
    std::wstring scratch;
    for (uint32_t k = 0, i = f->iStart < 0 ? 0u : static_cast<uint32_t>(f->iStart); k < limit; ++k, ++i) {
        if (i >= n) i = 0;
        if (same_text(p.rows->row(i, scratch).name.substr(0, want.size()), want)) return static_cast<LRESULT>(i);
    }
    return -1;
}

void pane_select(Pane &p, bool invert) {
    if (!invert) {
        ListView_SetItemState(p.list, -1, LVIS_SELECTED, LVIS_SELECTED);
        return;
    }
    const uint32_t n = p.rows ? p.rows->count() : 0;
    if (n > 200000) return;
    std::vector<uint32_t> now = pane_selection(p, n), rest;
    size_t k = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (k < now.size() && now[k] == i) k++;
        else rest.push_back(i);
    }
    SendMessageW(p.list, WM_SETREDRAW, FALSE, 0);
    select_rows(p, rest);
    SendMessageW(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, TRUE);
}

void pane_rename(Pane &p) {
    const std::vector<uint32_t> s = pane_selection(p, 1);
    if (s.empty()) return;
    SetFocus(p.list);
    ListView_EditLabel(p.list, static_cast<int>(s[0]));
}

static LRESULT on_begin_rename(Pane &p, int i) {
    std::wstring scratch;
    if (!p.rows || p.rows->kind == Listing::DRIVES || i < 0 || static_cast<uint32_t>(i) >= p.rows->count()) return TRUE;
    const RowView v = p.rows->row(static_cast<uint32_t>(i), scratch);
    p.renaming = p.rows->path(static_cast<uint32_t>(i));
    HWND edit = ListView_GetEditControl(p.list);
    SendMessageW(edit, EM_SETLIMITTEXT, 255, 0);
    // Select the name without its extension. The control selects everything after this returns.
    const size_t dot = v.folder ? std::wstring_view::npos : v.name.rfind(L'.');
    if (dot != std::wstring_view::npos && dot > 0) PostMessageW(edit, EM_SETSEL, 0, static_cast<LPARAM>(dot));
    return FALSE;
}

LRESULT pane_on_list_notify(Pane &p, NMHDR *hdr) {
    switch (hdr->code) {
        case LVN_GETDISPINFOW: on_get_text(p, reinterpret_cast<NMLVDISPINFOW *>(hdr)); return 0;
        case LVN_ODFINDITEMW:  return on_find(p, reinterpret_cast<NMLVFINDITEMW *>(hdr));
        case NM_CUSTOMDRAW:    return on_draw(p, reinterpret_cast<NMLVCUSTOMDRAW *>(hdr));
        case LVN_ODCACHEHINT: {
            auto *h = reinterpret_cast<NMLVCACHEHINT *>(hdr);
            p.check_from = h->iFrom;
            p.check_to = h->iTo;
            check_visible(p);
            return 0;
        }
        case NM_KILLFOCUS:
            if (shows_icons(p)) InvalidateRect(p.list, nullptr, FALSE);
            return 0;
        case NM_SETFOCUS:
            if (shows_icons(p)) InvalidateRect(p.list, nullptr, FALSE);
            [[fallthrough]];
        case NM_CLICK:
            set_active_pane(p.index());
            return 0;
        case LVN_ITEMCHANGED: {
            auto *n = reinterpret_cast<NMLISTVIEW *>(hdr);
            if (shows_icons(p) && n->iItem >= 0) {
                RECT cell = icon_cell(p, n->iItem);
                InvalidateRect(p.list, &cell, FALSE);
            }
            [[fallthrough]];
        }
        case LVN_ODSTATECHANGED:
            SetTimer(app.hwnd, IDT_SELECTION, 40, nullptr);
            return 0;
        case LVN_BEGINLABELEDITW:
            return on_begin_rename(p, reinterpret_cast<NMLVDISPINFOW *>(hdr)->item.iItem);
        case LVN_ENDLABELEDITW: {
            const wchar_t *text = reinterpret_cast<NMLVDISPINFOW *>(hdr)->item.pszText;
            const std::wstring path = std::exchange(p.renaming, {});
            if (text) rename_item(p, path, text);
            return FALSE;                      // the list shows the new name once it is on disk
        }
        case LVN_BEGINDRAG:
        case LVN_BEGINRDRAG:
            set_active_pane(p.index());
            drag_selection(p);
            return 0;
        case LVN_COLUMNCLICK:
            set_active_pane(p.index());
            if (size_t s = static_cast<size_t>(reinterpret_cast<NMLISTVIEW *>(hdr)->iSubItem); s < p.slots.size()) {
                pane_set_order(p, p.slots[s]);
            }
            return 0;
        case NM_DBLCLK:
            pane_open_selected(p);
            return 0;
        case LVN_KEYDOWN: {
            WORD vk = reinterpret_cast<NMLVKEYDOWN *>(hdr)->wVKey;
            if (vk == VK_RETURN) pane_open_selected(p);
            else if (vk == VK_BACK) pane_go_up(p);
            return 0;
        }
    }
    return 0;
}

// ---- Opening things --------------------------------------------------------

// A shortcut to a folder should open here, not in Explorer.
static std::wstring folder_shortcut_target(const std::wstring &file) {
    if (file.size() < 4 || !same_text(std::wstring_view(file).substr(file.size() - 4), L".lnk")) return {};
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> disk;
    wchar_t target[MAX_PATH * 4] = L"";
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.GetAddressOf()))) ||
        FAILED(link.As(&disk)) || FAILED(disk->Load(file.c_str(), STGM_READ)) ||
        link->GetPath(target, static_cast<int>(std::size(target)), nullptr, 0) != S_OK) return {};
    DWORD a = GetFileAttributesW(long_path(target).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) ? target : std::wstring();
}

void open_file(int pane, const std::wstring &file) {
    // Starting a program can take seconds, for example over a network.
    run_in_background([hwnd = app.hwnd, pane, file] {
        HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::wstring folder = folder_shortcut_target(file);
        if (!folder.empty()) {
            post_result(hwnd, WM_APP_GO_TO, 0, std::make_unique<GoTo>(GoTo{pane, folder}));
        } else {
            const std::wstring dir = parent_path(file);
            SHELLEXECUTEINFOW s = {};
            s.cbSize = sizeof(s);
            s.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            s.lpFile = file.c_str();
            s.lpDirectory = dir.c_str();
            s.nShow = SW_SHOWNORMAL;
            BOOL ok = ShellExecuteExW(&s);
            DWORD e = ok ? 0 : GetLastError();
            if (e == ERROR_NO_ASSOCIATION) {
                s.lpVerb = L"openas";          // "How do you want to open this file?"
                ok = ShellExecuteExW(&s);
                e = ok ? 0 : GetLastError();
            }
            if (!ok && e != ERROR_CANCELLED) {
                bool gone = GetFileAttributesW(long_path(file).c_str()) == INVALID_FILE_ATTRIBUTES;
                post_result(hwnd, WM_APP_STATUS, 0, std::make_unique<std::wstring>(
                    (gone ? L"No longer on disk: " : L"Windows could not open ") + file));
            }
        }
        if (SUCCEEDED(com)) CoUninitialize();
    });
}

void pane_open_selected(Pane &p) {
    std::wstring scratch;
    const std::vector<uint32_t> s = pane_selection(p, 16);
    if (s.size() > 15) {
        set_text(p.lbl_info, L"Select 15 files or fewer to open them together.");
        return;
    }
    if (s.size() == 1 && p.rows->row(s[0], scratch).folder) {
        pane_open(p, p.rows->path(s[0]));
        return;
    }
    for (uint32_t i : s) {
        if (p.rows->row(i, scratch).folder) tab_new(p, p.rows->path(i), {}, false);
        else open_file(p.index(), p.rows->path(i));
    }
}

void copy_text(const std::wstring &text) {
    if (!OpenClipboard(app.hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    void *to = mem ? GlobalLock(mem) : nullptr;
    if (to) {
        memcpy(to, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    } else if (mem) {
        GlobalFree(mem);
    }
    CloseClipboard();
}

// ---- The index -------------------------------------------------------------

void show_index_status(bool always) {
    static std::wstring shown, shown_state;
    if (app.indexer.running()) return;
    std::wstring text, state, all;
    uint64_t items = 0;
    const std::vector<DriveIndex> &drives = app.catalog.set()->drives();
    for (const DriveIndex &d : drives) {
        const fdb_info_t &info = d.base->info();
        items += d.count;
        all += (all.empty() ? L"" : L", ") + (d.root.size() == 3 ? d.root.substr(0, 2) : d.root);
        state += d.root + static_cast<wchar_t>(L'0' + static_cast<int>(d.state));
        if (d.state == IndexState::CATCHING_UP) {
            text += L"  Looking for changes on " + d.root + L" ...";
        } else if (d.state == IndexState::MISSED) {
            text += L"  Some earlier changes on " + d.root + L" were missed: index it again to be sure.";
        } else if (d.state == IndexState::AS_MADE) {
            wchar_t when[64] = L"";
            time_t t = static_cast<time_t>(info.created_unix_sec);
            if (const tm *local = localtime(&t)) wcsftime(when, 64, L"%d %b %Y, %H:%M", local);
            text += L"  " + d.root + L" is as of " + when + L": index it again to keep it up to date.";
        }
    }
    if (const std::wstring problem = app.catalog.problem(); !problem.empty()) {
        text += L"  " + problem;
        state += problem;
    }
    if (drives.empty()) {
        if (text.empty()) text = L"No search index yet. Choose a drive above and click Index Selected Drive.";
    } else {
        if (text.empty()) text = L"  Up to date.";
        text = L"Search covers " + with_commas(items) + L" items on " + all + L"." + text;
    }
    // Leave messages about other things alone, unless there is news.
    if (!always && state == shown_state && status_text() != shown) return;
    if (text == status_text()) return;
    shown = text;
    shown_state = state;
    set_status(text);
}

// Says which version of an index file was last read through without finding damage.
static std::wstring index_stamp(const SearchIndex &ix) {
    return std::to_wstring(ix.info().total_file_bytes) + L"/" + std::to_wstring(ix.info().created_unix_sec) + L"/" +
           std::to_wstring(ix.info().entry_count);
}

// Damage would show as wrong or missing results, so read each new index through once,
// at the lowest priority. Searches also notice damage they come across.
static void check_indexes(bool again) {
    static std::vector<const SearchIndex *> suspects;
    const std::vector<DriveIndex> &drives = app.catalog.set()->drives();
    if (again) {
        suspects.clear();
        for (const DriveIndex &d : drives) suspects.push_back(d.base.get());
    }
    if (app.index_check) return;               // one at a time
    for (const DriveIndex &d : drives) {
        const bool suspect = std::erase(suspects, d.base.get()) > 0;
        if (!suspect && ini_text(L"index_checked", d.root.c_str(), L"") == index_stamp(*d.base)) continue;
        app.index_check = make_cancel();
        run_in_background([hwnd = app.hwnd, index = d.base, root = d.root, suspect, cancel = app.index_check] {
            if (!suspect) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
            const fdb_status_t st = index->check(cancel);
            if (!suspect) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
            post_result(hwnd, WM_APP_INDEX_CHECKED, 0, std::make_unique<IndexCheck>(IndexCheck{root, index, st}));
        });
        return;
    }
}

void index_on_checked(LPARAM lp) {
    auto r = take_result<IndexCheck>(lp);
    app.index_check.reset();
    if (r->status == FDB_ERR_DAMAGED) give_up_index(r->index);
    else if (r->status == FDB_OK) ini_set(L"index_checked", r->root.c_str(), index_stamp(*r->index));
    if (r->status == FDB_OK || r->status == FDB_ERR_DAMAGED || r->status == FDB_ERR_CANCELLED) check_indexes(false);
}

void index_on_update(LPARAM lp) {
    const bool changed = app.catalog.on_update(*take_result<DriveUpdate>(lp));
    show_index_status(false);
    check_indexes(false);
    if (changed) for (Pane &p : app.panes) mark_outdated(p);
}
