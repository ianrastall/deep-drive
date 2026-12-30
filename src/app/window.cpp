#include "app.h"
#include "explorer.h"
#include "gui_theme.h"
#include "paths.h"
#include "setup.h"
#include "placement.h"
#include "showfile.h"
#include "winkey.h"
#include "text.h"
#include "thumbs.h"

#include <algorithm>
#include <dbt.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

App &app = *new App;

int  scale(int px) { return MulDiv(px, app.dpi > 0 ? app.dpi : 96, 96); }
void set_text(HWND h, const std::wstring &text) { SetWindowTextW(h, text.c_str()); }
void set_status(const std::wstring &text) { SendMessageW(app.status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(text.c_str())); }
std::wstring status_text() {
    std::wstring s(LOWORD(SendMessageW(app.status, SB_GETTEXTLENGTHW, 0, 0)) + 1u, L'\0');
    s.resize(LOWORD(SendMessageW(app.status, SB_GETTEXTW, 0, reinterpret_cast<LPARAM>(s.data()))));
    return s;
}
std::wstring get_text(HWND h) {
    std::wstring s(static_cast<size_t>(GetWindowTextLengthW(h)) + 1, L'\0');
    s.resize(static_cast<size_t>(GetWindowTextW(h, s.data(), static_cast<int>(s.size()))));
    return s;
}
static bool checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
static void set_checked(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }

// ---- Settings (file-db.ini; see setup.h for where) --------------------------

static const wchar_t *const k_pane_section[2] = {L"left_pane", L"right_pane"};

static bool init_paths() {
    const DataPlace place = data_place();
    app.ini_path = join_path(place.folder, L"file-db.ini");
    if (!place.portable) {
        // So that the taskbar knows it as the program in the Start menu
        SetCurrentProcessExplicitAppUserModelID(L"Oberon.DeepDrive");
        CreateDirectoryW(place.folder.c_str(), nullptr);
        if (!first_start(place)) return false;
    }
    // Without a UTF-16 byte order mark Windows writes the file in the ANSI code
    // page, which would lose folder names it cannot represent.
    if (Handle h{CreateFileW(app.ini_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)}) {
        DWORD wrote;
        WriteFile(h.get(), "\xFF\xFE", 2, &wrote, nullptr);
    }
    std::wstring old = join_path(place.folder, L"file-db.fdb");   // from before each drive had its own
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // The command line may have made one here
        wchar_t local[MAX_PATH * 2];
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH * 2);
        if (n > 0 && n < MAX_PATH * 2) old = std::wstring(local) + L"\\file-db\\default.fdb";
    }
    app.catalog.init(join_path(place.folder, L"index"), std::move(old));
    return true;
}

static int ini_int(const wchar_t *section, const wchar_t *key, int fallback) {
    return static_cast<int>(GetPrivateProfileIntW(section, key, fallback, app.ini_path.c_str()));
}
void ini_set(const wchar_t *section, const wchar_t *key, const std::wstring &value) {
    WritePrivateProfileStringW(section, key, value.c_str(), app.ini_path.c_str());
}

static void save_settings() {
    auto set = [](const wchar_t *key, int v) { ini_set(L"window", key, std::to_wstring(v)); };
    set(L"dark", theme_is_dark());
    set(L"tree", app.show_tree);
    set(L"toolbar", app.show_toolbar);
    set(L"status_bar", app.show_status);
    set(L"drives", app.show_drives);
    set(L"tree_width", MulDiv(app.tree_w, 96, app.dpi));
    set(L"pane_split", app.pane_permille);
    WINDOWPLACEMENT wp;
    wp.length = sizeof(wp);
    if (GetWindowPlacement(app.hwnd, &wp)) {
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        RECT r = wp.rcNormalPosition;
        if (GetMonitorInfoW(MonitorFromWindow(app.hwnd, MONITOR_DEFAULTTONEAREST), &mi)) r = placement_on_screen(r, mi.rcMonitor, mi.rcWork);
        set(L"left", r.left);
        set(L"top", r.top);
        set(L"right", r.right);
        set(L"bottom", r.bottom);
        set(L"maximized", wp.showCmd == SW_SHOWMAXIMIZED);
    }
    for (int i = 0; i < 2; ++i) {
        Pane &p = app.panes[i];
        pane_capture_columns(p);
        ini_set(k_pane_section[i], L"view", p.icons ? L"extra_large" : L"details");
        ini_set(k_pane_section[i], L"columns", columns_to_text(p.columns[0]));
        ini_set(k_pane_section[i], L"search_columns", columns_to_text(p.columns[1]));
        ini_set(k_pane_section[i], L"duplicate_columns", columns_to_text(p.columns[3]));
        if (!p.dupe) {
            ini_set(k_pane_section[i], L"sort_column", std::to_wstring(p.order.column));
            ini_set(k_pane_section[i], L"sort_descending", std::to_wstring(p.order.descending));
        }
        auto shown = [](const std::wstring &f) { return f.empty() ? std::wstring(L"This PC") : f; };
        ini_set(k_pane_section[i], L"folder", shown(p.target));
        std::vector<std::wstring> folders;     // duplicates are not kept, unless there is nothing else
        int current = 0;
        for (int t = 0; t < static_cast<int>(p.tabs.size()); ++t) {
            if ((t == p.tab ? p.dupe : p.tabs[static_cast<size_t>(t)].dupe) && p.tabs.size() > 1) continue;
            if (t <= p.tab) current = static_cast<int>(folders.size());
            folders.push_back(tab_folder(p, t));
        }
        const int n = static_cast<int>(folders.size());
        ini_set(k_pane_section[i], L"tabs", std::to_wstring(n));
        ini_set(k_pane_section[i], L"current_tab", std::to_wstring(current));
        // One more is emptied, which ends the list should the count be wrong.
        for (int t = 0; t <= n; ++t) {
            ini_set(k_pane_section[i], (L"tab" + std::to_wstring(t)).c_str(), t < n ? shown(folders[static_cast<size_t>(t)]) : L"");
        }
    }
    for (size_t i = 0; i < 8; ++i) ini_set(L"recent", std::to_wstring(i + 1).c_str(), i < app.recent.size() ? app.recent[i] : L"");
}

std::wstring ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *fallback) {
    std::wstring s(32768, L'\0');
    s.resize(GetPrivateProfileStringW(section, key, fallback, s.data(), static_cast<DWORD>(s.size()), app.ini_path.c_str()));
    return s;
}

static void load_settings() {
    app.show_tree = ini_int(L"window", L"tree", 1) != 0;
    app.show_toolbar = ini_int(L"window", L"toolbar", 1) != 0;
    app.show_status = ini_int(L"window", L"status_bar", 1) != 0;
    app.show_drives = ini_int(L"window", L"drives", 1) != 0;
    app.tree_w = scale(ini_int(L"window", L"tree_width", 230));
    app.pane_permille = ini_int(L"window", L"pane_split", 500);
    for (int i = 0; i < 2; ++i) {
        Order &o = app.panes[i].order;
        o.column = ini_int(k_pane_section[i], L"sort_column", COL_NAME);
        if (o.column < 0 || o.column >= COL_COUNT) o.column = COL_NAME;
        o.descending = ini_int(k_pane_section[i], L"sort_descending", 0) != 0;
        Pane &p = app.panes[i];
        p.icons = ini_text(k_pane_section[i], L"view", L"details") == L"extra_large";
        p.columns[0] = columns_from_text(ini_text(k_pane_section[i], L"columns", L""));
        p.columns[1] = columns_from_text(ini_text(k_pane_section[i], L"search_columns", L"name,size,type,modified,folder"));
        p.columns[3] = columns_from_text(ini_text(k_pane_section[i], L"duplicate_columns", columns_to_text(duplicate_columns()).c_str()));
    }
    for (int i = 1; i <= 8; ++i) {
        std::wstring f = ini_text(L"recent", std::to_wstring(i).c_str(), L"");
        if (root_length(f)) app.recent.push_back(std::move(f));
    }
}

static void load_tabs(Pane &p) {
    const wchar_t *section = k_pane_section[p.index()];
    TabState t;
    t.order = p.order;
    t.icons = p.icons;
    const int n = ini_int(section, L"tabs", 0);
    for (int i = 0; i < std::min(n, 200); ++i) {
        const std::wstring saved = ini_text(section, (L"tab" + std::to_wstring(i)).c_str(), L"");
        if (saved.empty() || !clean_typed_path(saved, t.target)) break;
        p.tabs.push_back(t);
    }
    p.tab = std::clamp(ini_int(section, L"current_tab", 0), 0, std::max(static_cast<int>(p.tabs.size()) - 1, 0));
    if (p.tabs.empty()) {
        clean_typed_path(ini_text(section, L"folder", p.index() == 0 ? L"%USERPROFILE%" : L"This PC"), t.target);
        p.tabs.push_back(t);
    }
    pane_open(p, p.tabs[static_cast<size_t>(p.tab)].target);     // the others when they are looked at
}

// ---- Search row ------------------------------------------------------------

static Query query_from_controls() {
    Query q;
    q.text = get_text(app.edt_search);
    q.type = get_text(app.cmb_type);
    q.size = get_text(app.cmb_size);
    q.date = get_text(app.cmb_date);
    q.ignore_case = checked(app.chk_nocase);
    q.name_only = checked(app.chk_nameonly);
    q.in_folder = checked(app.chk_infolder);
    return q;
}

static void set_combo_text(HWND combo, const std::wstring &text) {
    LRESULT i = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(text.c_str()));
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
    if (i == CB_ERR) set_text(combo, text);
}

void query_to_controls(const Query &q) {
    bool was = std::exchange(app.syncing, true);
    KillTimer(app.hwnd, IDT_SEARCH);
    set_text(app.edt_search, q.text);
    set_combo_text(app.cmb_type, is_blank(q.type) ? any_type_label() : q.type);
    set_combo_text(app.cmb_size, is_blank(q.size) ? any_size_label() : q.size);
    set_combo_text(app.cmb_date, is_blank(q.date) ? any_date_label() : q.date);
    set_checked(app.chk_nocase, q.ignore_case);
    set_checked(app.chk_nameonly, q.name_only);
    set_checked(app.chk_infolder, q.in_folder);
    app.syncing = was;
}

void query_from_screen() {
    KillTimer(app.hwnd, IDT_SEARCH);
    app.pane().query = query_from_controls();
}

static void run_query_now() {
    query_from_screen();
    pane_run_query(app.pane());
}

void set_active_pane(int which) {
    if (app.active == which) return;
    app.pane().query = query_from_controls();
    app.active = which;
    query_to_controls(app.pane().query);
    tabs_update(app.pane());
    update_bars();
    RECT rc;
    GetClientRect(app.hwnd, &rc);
    rc.top = app.main_top;
    rc.bottom = rc.top + scale(4);
    InvalidateRect(app.hwnd, &rc, TRUE);
}

// ---- Drives ----------------------------------------------------------------

static void refresh_drives() {
    run_in_background([hwnd = app.hwnd] {
        post_result(hwnd, WM_APP_DRIVES, 0, std::make_unique<std::vector<DriveInfo>>(read_drives()));
    });
}

static void on_drives(const std::vector<DriveInfo> &drives) {
    int sel = static_cast<int>(SendMessageW(app.cmb_drive, CB_GETCURSEL, 0, 0));
    std::vector<std::wstring> chosen, all;
    if (sel >= 0 && static_cast<size_t>(sel) < app.drives.size()) chosen = app.drives[static_cast<size_t>(sel)];
    const bool had_all = sel == 0 && chosen.size() != 1;
    SendMessageW(app.cmb_drive, CB_RESETCONTENT, 0, 0);
    app.drives.clear();
    int pick = 0;
    for (const DriveInfo &d : drives) {
        if (d.total == FDB_SIZE_UNKNOWN && d.type != L"Network") continue;
        std::wstring label = d.root + L"  [" + d.label.substr(0, d.label.rfind(L" ("));
        if (d.total != FDB_SIZE_UNKNOWN) label += L" \x2014 " + size_text(d.total) + L" " + d.file_system;
        label += L"]";
        SendMessageW(app.cmb_drive, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (chosen.size() == 1 && d.root == chosen[0]) pick = static_cast<int>(app.drives.size());
        app.drives.push_back({d.root});
        if (GetDriveTypeW(d.root.c_str()) == DRIVE_FIXED) all.push_back(d.root);
    }
    if (all.size() > 1) {
        SendMessageW(app.cmb_drive, CB_INSERTSTRING, 0, reinterpret_cast<LPARAM>(L"All drives of this computer"));
        app.drives.insert(app.drives.begin(), std::move(all));
        pick = sel < 0 || had_all ? 0 : pick + 1;
    }
    SendMessageW(app.cmb_drive, CB_SETCURSEL, static_cast<WPARAM>(pick), 0);
    tree_set_drives(drives);
    drives_set(drives);
}

static void on_device_change(WPARAM event, LPARAM lp) {
    const auto *h = reinterpret_cast<const DEV_BROADCAST_HDR *>(lp);
    if (event == DBT_DEVICEQUERYREMOVE && h && h->dbch_devicetype == DBT_DEVTYP_HANDLE) {
        HANDLE volume = reinterpret_cast<const DEV_BROADCAST_HANDLE *>(lp)->dbch_handle;
        if (app.catalog.release(volume)) show_index_status(true);
        else app.watch.release(volume);
        return;
    }
    if (event != DBT_DEVICEARRIVAL && event != DBT_DEVICEREMOVECOMPLETE && event != DBT_DEVICEQUERYREMOVEFAILED) return;
    refresh_drives();
    app.catalog.open();
    // Shows what is there now, and watches again after a cancelled removal.
    for (Pane &p : app.panes) if (!p.searching) pane_refresh(p);
}

// ---- Indexing --------------------------------------------------------------

static void show_indexing(bool on) {
    EnableWindow(app.btn_index_drive, !on);
    EnableWindow(app.btn_index_dir, !on);
    EnableWindow(app.cmb_drive, !on);
    EnableWindow(app.btn_stop, on);
    ShowWindow(app.progress, on ? SW_SHOW : SW_HIDE);
    SendMessageW(app.progress, PBM_SETMARQUEE, on, 30);
    RECT rc;
    GetClientRect(app.hwnd, &rc);
    SendMessageW(app.hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(rc.right, rc.bottom));
}

static void start_indexing(const std::vector<std::wstring> &targets) {
    if (!app.catalog.may_write()) {
        set_status(L"The search index cannot be written to. If another Deep Drive window is open, index from there.");
        return;
    }
    std::vector<IndexJob> jobs;
    for (const std::wstring &t : targets) jobs.push_back({t, app.catalog.new_file(t)});
    if (!app.indexer.start(app.hwnd, WM_APP_INDEX_PROGRESS, WM_APP_INDEX_DONE, std::move(jobs))) return;
    show_indexing(true);
    set_status(L"Starting index of " + (targets.size() == 1 ? targets[0] : L"all drives") + L" ...");
}

// Each drive has one index: of all of it, or of one folder.
static void index_folder(const std::wstring &folder) {
    const std::wstring there = app.catalog.indexed_there(folder);
    auto within = [](const std::wstring &path, const std::wstring &root) {
        return path.size() > root.size() && same_text(std::wstring_view(path).substr(0, root.size()), root) &&
               (root.ends_with(L'\\') || path[root.size()] == L'\\');
    };
    if (!there.empty() && within(folder, there)) {
        MessageBoxW(app.hwnd, (L"Search already covers " + folder + L", because all of " + there + L" is indexed.").c_str(),
                    L"Deep Drive", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (!there.empty() && !same_text(there, folder) && !within(there, folder) &&
        MessageBoxW(app.hwnd, (L"Each drive has one index, and this drive's holds " + there + L". Replace it with one of " + folder +
                    L"?\n\nTo search both, index the whole drive instead.").c_str(), L"Deep Drive", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    start_indexing({folder});
}

static void on_index_progress() {
    if (!app.indexer.running()) return;
    const IndexProgress p = app.indexer.progress();
    const wchar_t *stage = p.phase == FDB_PHASE_MFT     ? L"Fast NTFS scan"
                         : p.phase == FDB_PHASE_COMPACT ? L"Sorting folders"
                         : p.phase == FDB_PHASE_TRIGRAM ? L"Building the search index"
                         : p.phase == FDB_PHASE_WRITE   ? L"Saving" : L"Scanning folders";
    wchar_t secs[32];
    swprintf(secs, 32, L"%.1fs", app.indexer.seconds());
    set_status(std::wstring(stage) + L" (" + p.target + L") \x2014 " + with_commas(p.files) + L" files | " +
               with_commas(p.folders) + L" folders" +
               (p.phase == FDB_PHASE_CRAWL && p.queued ? L" (" + with_commas(p.queued) + L" to go)" : L"") + L" \x2014 " + secs);
}

static void on_index_done(const IndexResult &r) {
    static double seconds;
    static size_t made;
    if (r.left == 0) {
        app.indexer.finished();
        show_indexing(false);
    }
    if (r.status == FDB_OK) {
        // Running searches keep the old index until they finish.
        if (app.index_check) *app.index_check = true;
        if (app.catalog.install(r.target)) {
            seconds += r.seconds;
            made++;
        } else {
            MessageBoxW(app.hwnd, (L"The new index of " + r.target + L" could not replace the old one. Is another program using it?").c_str(),
                        L"Deep Drive: Indexing Error", MB_OK | MB_ICONERROR);
        }
    } else {
        DeleteFileW(app.catalog.new_file(r.target).c_str());
        if (r.status != FDB_ERR_CANCELLED) {
            MessageBoxW(app.hwnd, (r.target + L" was not indexed. " + r.message).c_str(), L"Deep Drive: Indexing Error", MB_OK | MB_ICONERROR);
        }
    }
    if (r.left > 0) return;
    wchar_t secs[32];
    swprintf(secs, 32, L"%.1f", std::exchange(seconds, 0));
    if (std::exchange(made, 0) > 0) set_status(std::wstring(L"Indexing finished in ") + secs + L" seconds.");
    else if (r.status == FDB_ERR_CANCELLED) set_status(L"Indexing cancelled.");
    else set_status(L"Indexing failed.");
}

bool pick_folder(const wchar_t *title, std::wstring &out) {
    ComPtr<IFileOpenDialog> dlg;
    ComPtr<IShellItem> item;
    DWORD opts = 0;
    PWSTR path = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.GetAddressOf())))) return false;
    if (SUCCEEDED(dlg->GetOptions(&opts))) dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(title);
    if (FAILED(dlg->Show(app.hwnd)) || FAILED(dlg->GetResult(item.GetAddressOf())) ||
        FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return false;
    bool ok = clean_typed_path(path, out) && !out.empty();
    CoTaskMemFree(path);
    return ok;
}

// ---- Look and layout -------------------------------------------------------

static void make_fonts() {
    HFONT old_ui = app.font_ui, old_bold = app.font_bold;
    auto font = [](int weight) {
        return CreateFontW(-MulDiv(10, app.dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    app.font_ui = font(FW_NORMAL);
    app.font_bold = font(FW_SEMIBOLD);
    EnumChildWindows(app.hwnd, [](HWND h, LPARAM) -> BOOL {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(h == app.btn_index_drive ? app.font_bold : app.font_ui), TRUE);
        return TRUE;
    }, 0);
    suggest_restyle();
    if (old_ui) DeleteObject(old_ui);
    if (old_bold) DeleteObject(old_bold);
}

// Resizing or re-theming an editable drop-down selects its text; undo that.
static void deselect_combo_text() {
    SendMessageW(app.cmb_type, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
    SendMessageW(app.cmb_size, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
    SendMessageW(app.cmb_date, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
}

static void apply_theme() {
    theme_apply_top_level(app.hwnd);
    EnumChildWindows(app.hwnd, [](HWND h, LPARAM) -> BOOL { theme_apply_control(h); return TRUE; }, 0);
    deselect_combo_text();
    suggest_restyle();
    RedrawWindow(app.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static int place(HWND h, int x, int y, int w, int ht) {
    MoveWindow(h, x, y, w, ht, TRUE);
    return x + w;
}

static int clamp_int(int v, int lo, int hi) { return std::max(std::min(v, hi), lo); }

static void layout_pane(Pane &p, int x, int y, int w, int h) {
    const int bar = scale(4);        // active-pane marker, drawn in WM_PAINT
    const int row_h = scale(26), gap = scale(4), up_w = scale(44), inf_h = scale(20);
    SetRect(&p.rc, x, y, x + w, y + h);
    y += bar;
    place(p.strip, x, y, w, tabs_height());
    y += tabs_height() + gap;
    place(p.btn_up, x, y, up_w, row_h);
    place(p.edt_path, x + up_w + gap, y, w - up_w - gap, row_h);
    int top = y + row_h + gap, bottom = p.rc.bottom - inf_h - gap;
    place(p.list, x, top, w, std::max(bottom - top, 0));
    place(p.lbl_info, x + scale(2), p.rc.bottom - inf_h, w - scale(2), inf_h);
}

static void relayout() {
    RECT client;
    GetClientRect(app.hwnd, &client);
    const int cw = client.right, ch = client.bottom;
    if (cw <= 0 || ch <= 0) return;
    const int pad = scale(10), gap = scale(8), row_h = scale(28);
    const int text_dy = scale(5), chk_h = scale(22);

    // The drives go to the right of the rows, which need no more than this
    const int rows_top = toolbar_height() ? toolbar_height() + scale(4) : pad;
    const int rows_w = scale(944), room = cw - rows_w - scale(12) - pad, drives_top = toolbar_height() ? scale(6) : pad;
    int full = cw, strip_h = 0;                // width of the rows, height of the drives if they are above
    if (app.show_drives) {
        const DrivebarPlace d = drivebar_measure(room, rows_top + 3 * row_h + gap + scale(6) - drives_top, cw - 2 * pad);
        if (d.beside) {
            full = cw - pad - d.w - scale(12) + pad;
            place(app.drivebar, cw - pad - d.w, drives_top, d.w, d.h);
        } else {
            strip_h = d.h + scale(6);
            place(app.drivebar, pad, rows_top, d.w, d.h);
        }
    }
    ShowWindow(app.drivebar, app.show_drives ? SW_SHOW : SW_HIDE);

    // Row 1: indexing on the left, view options on the right
    place_bars(cw, ch, full);
    int y = rows_top + strip_h;
    int x = place(app.lbl_drive, pad, y + text_dy, scale(52), row_h - text_dy);
    x = place(app.cmb_drive, x, y + scale(1), scale(230), scale(300)) + gap;
    x = place(app.btn_index_drive, x, y, scale(155), row_h) + gap;
    x = place(app.btn_index_dir, x, y, scale(110), row_h) + gap;
    place(app.btn_stop, x, y, scale(64), row_h);
    const int dark_w = scale(92), tree_w = scale(98);
    place(app.chk_dark, full - pad - dark_w, y + scale(3), dark_w, chk_h);
    place(app.chk_tree, full - pad - dark_w - gap - tree_w, y + scale(3), tree_w, chk_h);

    // Row 2: regex
    y += row_h + gap;
    const int field_x = place(app.lbl_search, pad, y + text_dy, scale(52), row_h - text_dy);
    const int clear_w = scale(72);
    x = place(app.edt_search, field_x, y, full - field_x - pad - clear_w - gap, row_h) + gap;
    place(app.btn_clear, x, y, clear_w, row_h);

    // Row 3: filters
    y += row_h + scale(6);
    place(app.lbl_type, pad, y + text_dy, scale(52), row_h - text_dy);
    x = place(app.cmb_type, field_x, y + scale(1), scale(140), scale(320)) + scale(12);
    x = place(app.lbl_size, x, y + text_dy, scale(34), row_h - text_dy);
    x = place(app.cmb_size, x, y + scale(1), scale(122), scale(320)) + scale(12);
    x = place(app.lbl_date, x, y + text_dy, scale(62), row_h - text_dy);
    x = place(app.cmb_date, x, y + scale(1), scale(130), scale(320)) + scale(12);
    x = place(app.chk_nocase, x, y + scale(3), scale(98), chk_h) + scale(4);
    x = place(app.chk_nameonly, x, y + scale(3), scale(116), chk_h) + scale(4);
    place(app.chk_infolder, x, y + scale(3), scale(134), chk_h);

    // Main area: tree | left pane | right pane
    const int split = scale(8), min_pane = scale(220);
    const int top = y + row_h + scale(6);
    const int bottom = std::max(ch - status_height() - scale(4), top + scale(80));
    app.main_top = top;
    app.main_bottom = bottom;
    int left = pad;
    app.split_x[0] = -1000;
    if (app.show_tree) {
        app.tree_w = clamp_int(app.tree_w, scale(120), cw - 2 * pad - 2 * split - 2 * min_pane);
        place(app.tree, pad, top + scale(8), app.tree_w, bottom - top - scale(8));
        app.split_x[0] = pad + app.tree_w + split / 2;
        left = pad + app.tree_w + split;
    }
    ShowWindow(app.tree, app.show_tree ? SW_SHOW : SW_HIDE);
    const int both = cw - pad - left - split;
    const int w0 = clamp_int(MulDiv(both, app.pane_permille, 1000), min_pane, both - min_pane);
    layout_pane(app.panes[0], left, top, w0, bottom - top);
    layout_pane(app.panes[1], left + w0 + split, top, both - w0, bottom - top);
    app.split_x[1] = left + w0 + split / 2;

    deselect_combo_text();
    InvalidateRect(app.hwnd, nullptr, TRUE);
}

void layout_window() { relayout(); }

// Which splitter is at this client position? 0 = none, otherwise number + 1.
static int splitter_at(int x, int y) {
    if (y < app.main_top || y > app.main_bottom) return 0;
    for (int i = 0; i < 2; ++i) if (abs(x - app.split_x[i]) <= scale(4)) return i + 1;
    return 0;
}

static void drag_splitter(int x) {
    const int pad = scale(10), split = scale(8);
    RECT rc;
    GetClientRect(app.hwnd, &rc);
    if (app.dragging == 1) {
        app.tree_w = x - split / 2 - pad;
    } else {
        const int left = pad + (app.show_tree ? app.tree_w + split : 0);
        const int both = rc.right - pad - left - split;
        if (both > 0) app.pane_permille = clamp_int(MulDiv(x - split / 2 - left, 1000, both), 50, 950);
    }
    relayout();
}

// ---- Creating the window ---------------------------------------------------

static HWND make(const wchar_t *cls, const wchar_t *text, DWORD style, DWORD ex, int id) {
    return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, app.hwnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
}

static void create_pane(Pane &p, int base, HIMAGELIST icons) {
    tabs_create(p);
    p.btn_up   = make(L"BUTTON", L"Up", WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON, 0, base + PANE_UP);
    p.edt_path = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, base + PANE_PATH);
    p.list     = make(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_EDITLABELS |
                      LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS, 0, base + PANE_LIST);
    p.lbl_info = make(L"STATIC", L"", SS_ENDELLIPSIS | SS_NOPREFIX, 0, base + PANE_INFO);
    SendMessageW(p.edt_path, EM_SETLIMITTEXT, 32767, 0);
    ListView_SetExtendedListViewStyle(p.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP);
    if (icons) ListView_SetImageList(p.list, icons, LVSIL_SMALL);
    pane_make_icon_list(p);
}

static void on_create(HWND hwnd) {
    app.hwnd = hwnd;
    app.watch.init(hwnd, WM_APP_FOLDER_CHANGED);
    load_settings();
    HIMAGELIST icons = icons_init();

    const DWORD push = WS_TABSTOP | BS_PUSHBUTTON, check = WS_TABSTOP | BS_AUTOCHECKBOX;
    const DWORD combo = WS_TABSTOP | WS_VSCROLL | CBS_AUTOHSCROLL;
    // Creation order is Tab order.
    app.lbl_drive       = make(L"STATIC", L"Drive:", 0, 0, 0);
    app.cmb_drive       = make(L"COMBOBOX", L"", combo | CBS_DROPDOWNLIST, 0, IDC_DRIVE_COMBO);
    app.btn_index_drive = make(L"BUTTON", L"Index Selected Drive", push, 0, IDC_BTN_INDEX_DRIVE);
    app.btn_index_dir   = make(L"BUTTON", L"Index Folder...", push, 0, IDC_BTN_INDEX_DIR);
    app.btn_stop        = make(L"BUTTON", L"Stop", push | WS_DISABLED, 0, IDC_BTN_STOP);
    app.chk_tree        = make(L"BUTTON", L"Folder tree", check, 0, IDC_CHK_TREE);
    app.chk_dark        = make(L"BUTTON", L"Dark mode", check, 0, IDC_CHK_DARK);
    app.lbl_search      = make(L"STATIC", L"Search:", 0, 0, 0);
    app.edt_search      = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_SEARCH_EDIT);
    app.btn_clear       = make(L"BUTTON", L"Clear", push, 0, IDC_BTN_CLEAR);
    app.lbl_type        = make(L"STATIC", L"Type:", 0, 0, 0);
    app.cmb_type        = make(L"COMBOBOX", L"", combo | CBS_DROPDOWN, 0, IDC_TYPE_COMBO);
    app.lbl_size        = make(L"STATIC", L"Size:", 0, 0, 0);
    app.cmb_size        = make(L"COMBOBOX", L"", combo | CBS_DROPDOWN, 0, IDC_SIZE_COMBO);
    app.lbl_date        = make(L"STATIC", L"Modified:", 0, 0, 0);
    app.cmb_date        = make(L"COMBOBOX", L"", combo | CBS_DROPDOWN, 0, IDC_DATE_COMBO);
    app.chk_nocase      = make(L"BUTTON", L"Ignore case", check, 0, IDC_CHK_NOCASE);
    app.chk_nameonly    = make(L"BUTTON", L"File name only", check, 0, IDC_CHK_NAMEONLY);
    app.chk_infolder    = make(L"BUTTON", L"Inside this folder", check, 0, IDC_CHK_INFOLDER);
    app.tree            = make(WC_TREEVIEWW, L"", WS_TABSTOP | TVS_HASBUTTONS | TVS_LINESATROOT |
                               TVS_SHOWSELALWAYS | TVS_FULLROWSELECT, 0, IDC_TREE);
    drivebar_create();
    create_pane(app.panes[0], IDC_PANE_BASE, icons);
    create_pane(app.panes[1], IDC_PANE_BASE + PANE_ID_STRIDE, icons);
    create_bars();
    SetMenu(hwnd, make_menu_bar());
    thumbs_init(hwnd, WM_APP_THUMB);
    AddClipboardFormatListener(hwnd);

    SendMessageW(app.edt_search, EM_SETLIMITTEXT, 2047, 0);
    theme_set_placeholder(app.edt_search,
        L"Regular expression, e.g.  \\.pdf$  or  chess.*2026   (or leave empty and pick a type, size or date below)");
    fill_filter_combos(app.cmb_type, app.cmb_size, app.cmb_date);
    set_checked(app.chk_tree, app.show_tree);
    set_checked(app.chk_dark, theme_is_dark());
    if (icons) TreeView_SetImageList(app.tree, icons, TVSIL_NORMAL);

    query_to_controls(app.pane().query);
    make_fonts();
    apply_theme();
    relayout();
    app.catalog.open(hwnd, WM_APP_DRIVE_UPDATE);
    refresh_drives();
    for (Pane &p : app.panes) load_tabs(p);
    if (!app.catalog.opening()) show_index_status(true);
    app.last_focus = app.panes[0].list;
    drops_init();
    app.menu.init(hwnd, WM_APP_MENU);
    SetTimer(hwnd, IDT_WARM, 1500, nullptr);   // once the folders are on screen
}

// ---- Folders opened by other programs ---------------------------------------

void open_from_outside(const OpenRequest &r) {
    const std::wstring &path = r.path;
    const bool select = r.select;
    app.closing = false;                       // if it was only waiting for a copy to finish
#ifdef FDB_TEST_HOOKS
    if (!GetEnvironmentVariableW(L"FDB_TEST_QUIET", nullptr, 0))
#endif
    {
        if (!IsWindowVisible(app.hwnd)) ShowWindow(app.hwnd, SW_SHOW);
        if (IsIconic(app.hwnd)) ShowWindow(app.hwnd, SW_RESTORE);
        SetForegroundWindow(app.hwnd);
    }
    if (path.empty()) return;
    if (!select) expect_selection(app.hwnd, WM_APP_OPEN, path);
    const std::wstring folder = select ? parent_path(path) : path;
    RowKey key;
    if (select) key.name = folder.empty() ? path : leaf_name(path);
    std::vector<RowKey> keys = {key};
    for (const std::wstring &n : r.also) {
        keys.emplace_back();
        keys.back().name = n;
    }
    for (int k = 0; k < 2; ++k) {
        Pane &p = app.panes[k ? 1 - app.active : app.active];
        for (int i = 0; i < static_cast<int>(p.tabs.size()); ++i) {
            const TabState &t = i == p.tab ? static_cast<TabState &>(p) : p.tabs[static_cast<size_t>(i)];
            if (t.has_query() || t.searching || !same_text(t.target, folder)) continue;
            set_active_pane(p.index());
            tab_select(p, i);
            if (select) {
                p.after.folder = folder;
                p.after.keys = keys;
                p.after.edit = false;
                pane_refresh(p);
            }
            SetFocus(p.list);
            return;
        }
    }
    tab_new(app.pane(), folder, key, true, !select);
    if (!r.also.empty()) {
        app.pane().after.folder = folder;
        app.pane().after.keys = keys;
        app.pane().after.edit = false;
    }
    SetFocus(app.pane().list);
}

// A menu or a question on screen is about what is selected now. Changing tabs under it could
// make Delete mean other files, so menus are closed first, and questions waited for.
static std::vector<OpenRequest> g_waiting;

static void open_when_free() {
    GUITHREADINFO gui = {};
    gui.cbSize = sizeof(gui);
    GetGUIThreadInfo(GetCurrentThreadId(), &gui);
    const bool in_menu = (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) != 0;
    if (in_menu) EndMenu();
    menu_close();
    if (in_menu || app.menu_open || GetCapture() || !IsWindowEnabled(app.hwnd)) {
        SetTimer(app.hwnd, IDT_OPEN, 50, nullptr);
        return;
    }
    KillTimer(app.hwnd, IDT_OPEN);
    for (const OpenRequest &r : std::exchange(g_waiting, {})) open_from_outside(r);
}

// ---- Messages --------------------------------------------------------------

static void on_pane_command(Pane &p, int part, int code) {
    if (part == PANE_UP && code == BN_CLICKED) {
        set_active_pane(p.index());
        pane_go_up(p);
        SetFocus(p.list);
    } else if (part == PANE_PATH && code == EN_SETFOCUS) {
        set_active_pane(p.index());
    } else if (part == PANE_PATH && code == EN_KILLFOCUS) {
        pane_show_path(p);
    }
}

static void on_command(int id, int code) {
    if (id >= IDC_PANE_BASE && id < IDC_PANE_BASE + 2 * PANE_ID_STRIDE) {
        on_pane_command(app.panes[(id - IDC_PANE_BASE) / PANE_ID_STRIDE], (id - IDC_PANE_BASE) % PANE_ID_STRIDE, code);
        return;
    }
    switch (id) {
        case IDC_SEARCH_EDIT:
            if (code == EN_CHANGE && !app.syncing) {
                // One or two letters match most of a drive, so wait for more typing.
                int len = GetWindowTextLengthW(app.edt_search);
                SetTimer(app.hwnd, IDT_SEARCH, len == 1 || len == 2 ? 400 : 120, nullptr);
            }
            break;
        case IDC_TYPE_COMBO:
        case IDC_SIZE_COMBO:
        case IDC_DATE_COMBO:
            // On CBN_SELCHANGE the text box still holds the old value, so wait a moment.
            if ((code == CBN_SELCHANGE || code == CBN_EDITCHANGE) && !app.syncing) {
                SetTimer(app.hwnd, IDT_SEARCH, code == CBN_SELCHANGE ? 10 : 250, nullptr);
            }
            break;
        case IDC_BTN_CLEAR:
            if (app.pane().dupe) query_to_controls(app.pane().query = {});
            else pane_open(app.pane(), app.pane().target);
            SetFocus(app.edt_search);
            break;
        case IDC_CHK_NOCASE:
        case IDC_CHK_NAMEONLY:
        case IDC_CHK_INFOLDER:
            if (code == BN_CLICKED) run_query_now();
            break;
        case IDC_CHK_TREE:
            if (code == BN_CLICKED) {
                app.show_tree = checked(app.chk_tree);
                relayout();
            }
            break;
        case IDC_CHK_DARK:
            if (code == BN_CLICKED) {
                theme_set_dark(checked(app.chk_dark));
                apply_theme();
            }
            break;
        case IDC_BTN_INDEX_DRIVE:
            if (code == BN_CLICKED) {
                auto sel = static_cast<size_t>(SendMessageW(app.cmb_drive, CB_GETCURSEL, 0, 0));
                if (sel < app.drives.size()) start_indexing(app.drives[sel]);
            }
            break;
        case IDC_BTN_INDEX_DIR: {
            std::wstring folder;
            if (code == BN_CLICKED && pick_folder(L"Select Folder to Index", folder)) index_folder(folder);
            break;
        }
        case IDC_BTN_STOP:
            if (code == BN_CLICKED) {
                app.indexer.cancel();
                EnableWindow(app.btn_stop, FALSE);
                set_status(L"Stopping index scan...");
            }
            break;
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            on_create(hwnd);
            return 0;
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) return 0;
            relayout();
            panes_on_restored();
            return 0;
        case WM_INITMENUPOPUP:
            if (!HIWORD(lp)) on_menu_open(reinterpret_cast<HMENU>(wp));
            return 0;
        case WM_CONTEXTMENU: {
            HWND from = reinterpret_cast<HWND>(wp);
            POINT pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const bool shift = GetKeyState(VK_SHIFT) < 0;
            if (from == app.tree) {
                std::wstring folder;
                HTREEITEM item = lp == -1 ? TreeView_GetSelection(app.tree) : nullptr;
                RECT r = {};
                if (item && TreeView_GetItemRect(app.tree, item, &r, TRUE)) {
                    pt = {r.left, (r.top + r.bottom) / 2};
                    tree_hit(pt, folder);
                    pt.y = r.bottom;
                    ClientToScreen(app.tree, &pt);
                } else {
                    POINT at = pt;
                    ScreenToClient(app.tree, &at);
                    item = tree_hit(at, folder);
                }
                if (item) tree_menu(folder, pt, shift);
                return 0;
            }
            for (Pane &p : app.panes) {
                if (from == ListView_GetHeader(p.list)) {
                    columns_menu(p, pt);
                    return 0;
                }
                if (from != p.list) continue;
                if (lp == -1) {                // from the keyboard
                    RECT r = {scale(20), scale(40), 0, 0};
                    int i = ListView_GetNextItem(p.list, -1, LVNI_SELECTED);
                    if (i >= 0) ListView_GetItemRect(p.list, i, &r, LVIR_LABEL);
                    pt = {r.left, i >= 0 ? r.bottom : r.top};
                    ClientToScreen(p.list, &pt);
                }
                pane_menu(p, pt, shift);
                return 0;
            }
            break;
        }
        case WM_CLIPBOARDUPDATE:
            on_clipboard_changed();
            return 0;
        case WM_CLOSE:
            if (!app.running.empty()) {
                // Closing now would cut a copy short. Windows' progress window stays.
                app.closing = true;
                save_settings();
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;
        case WM_NCACTIVATE:
            // The right-click menu belongs to another process, but to the user it is part of this window.
            if (app.menu_open) wp = TRUE;
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                HWND f = GetFocus();
                if (f && IsChild(hwnd, f)) app.last_focus = f;
            } else {
                drives_on_activate();
            }
            break;
        case WM_SETFOCUS:
            if (app.last_focus) SetFocus(app.last_focus);
            return 0;
        case WM_GETMINMAXINFO: {
            auto *m = reinterpret_cast<MINMAXINFO *>(lp);
            m->ptMinTrackSize = {scale(990), scale(480)};
            return 0;
        }
        case WM_DPICHANGED: {
            int old = app.dpi;
            app.dpi = HIWORD(wp);
            app.tree_w = MulDiv(app.tree_w, app.dpi, old);
            make_fonts();
            for (Pane &p : app.panes) pane_make_icon_list(p);
            const RECT *r = reinterpret_cast<const RECT *>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND: {
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(reinterpret_cast<HDC>(wp), &rc, theme_window_brush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT bar = app.pane().rc;
            bar.bottom = bar.top + scale(3);
            HBRUSH b = CreateSolidBrush(theme_colors()->accent);
            FillRect(hdc, &bar, b);
            DeleteObject(b);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HWND h = reinterpret_cast<HWND>(lp);
            bool dim = h == app.panes[0].lbl_info || h == app.panes[1].lbl_info;
            return theme_ctl_color(msg, reinterpret_cast<HDC>(wp), dim);
        }
        case WM_SETCURSOR:
            if (reinterpret_cast<HWND>(wp) == hwnd && LOWORD(lp) == HTCLIENT) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (splitter_at(pt.x, pt.y)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            break;
        case WM_LBUTTONDOWN:
            app.dragging = splitter_at(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)));
            if (app.dragging) SetCapture(hwnd);
            return 0;
        case WM_MOUSEMOVE:
            if (app.dragging) drag_splitter(static_cast<short>(LOWORD(lp)));
            return 0;
        case WM_LBUTTONUP:
            if (app.dragging) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            app.dragging = 0;
            return 0;
        case WM_TIMER:
            if (wp == IDT_SEARCH) run_query_now();
            else if (wp == IDT_MENU) menu_on_timer();
            else if (wp == IDT_OPEN) open_when_free();
            else if (wp == IDT_DUPES) dupes_on_timer();
            else if (wp == IDT_MODEL) model_on_timer();
            else if (wp == IDT_SPACE) drives_on_timer();
            else if (wp == IDT_BIN) { KillTimer(hwnd, IDT_BIN); drives_refresh(); }
            else if (wp == IDT_WARM) { KillTimer(hwnd, IDT_WARM); app.menu.warm(); run_in_background(win_e_check); }
            else if (wp == IDT_SELECTION) { KillTimer(hwnd, IDT_SELECTION); update_bars(); }
            else if (wp == IDT_BUSY || wp == IDT_BUSY + 1) pane_on_timer(app.panes[wp - IDT_BUSY], IDT_BUSY);
            else if (wp == IDT_CHANGED || wp == IDT_CHANGED + 1) pane_on_timer(app.panes[wp - IDT_CHANGED], IDT_CHANGED);
            else if (wp == IDT_OUTDATED || wp == IDT_OUTDATED + 1) pane_on_timer(app.panes[wp - IDT_OUTDATED], IDT_OUTDATED);
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) >= IDM_OPEN) run_command(LOWORD(wp), reinterpret_cast<HWND>(lp) == app.toolbar);
            else on_command(LOWORD(wp), HIWORD(wp));
            return 0;
        case WM_NOTIFY: {
            auto *hdr = reinterpret_cast<NMHDR *>(lp);
            for (Pane &p : app.panes) if (hdr->hwndFrom == p.list) return pane_on_list_notify(p, hdr);
            if (hdr->hwndFrom == app.toolbar) return toolbar_on_notify(hdr);
            if (hdr->hwndFrom == app.tree) return tree_on_notify(hdr);
            if (hdr->code == NM_CUSTOMDRAW &&
                (hdr->hwndFrom == app.chk_nocase || hdr->hwndFrom == app.chk_nameonly || hdr->hwndFrom == app.chk_infolder ||
                 hdr->hwndFrom == app.chk_tree || hdr->hwndFrom == app.chk_dark)) {
                return theme_checkbox_custom_draw(reinterpret_cast<NMCUSTOMDRAW *>(lp));
            }
            break;
        }
        case WM_DEVICECHANGE:
            on_device_change(wp, lp);
            return TRUE;

        case WM_COPYDATA: {
            const auto *cd = reinterpret_cast<const COPYDATASTRUCT *>(lp);
            auto r = std::make_unique<OpenRequest>();
            if (read_handed_over(cd, *r)) {
                // The program that sent it is waiting.
                post_result(hwnd, WM_APP_OPEN, 0, std::move(r));
                return 1;
            }
#ifdef FDB_TEST_HOOKS
            return drop_rehearsal(cd);
#else
            return 0;
#endif
        }
        case WM_APP_OPEN: {
            g_waiting.push_back(std::move(*take_result<OpenRequest>(lp)));
            open_when_free();
            return 0;
        }
        case WM_APP_MENU:           menu_on_event(lp); return 0;
        case WM_APP_INDEX_PROGRESS: on_index_progress(); return 0;
        case WM_APP_INDEX_DONE:     on_index_done(*take_result<IndexResult>(lp)); return 0;
        case WM_APP_PANE_RESULT:    pane_on_result(lp); return 0;
        case WM_APP_ROWS_CHECKED:   pane_on_checked(lp); return 0;
        case WM_APP_FOLDER_CHANGED: pane_on_changed(static_cast<int>(wp)); return 0;
        case WM_APP_TREE_RESULT:    tree_on_result(lp); return 0;
        case WM_APP_DRIVES:         on_drives(*take_result<std::vector<DriveInfo>>(lp)); return 0;
        case WM_APP_STATUS:         set_status(*take_result<std::wstring>(lp)); return 0;
        case WM_APP_FILE_OP:        on_file_op(lp); return 0;
        case WM_APP_DUPES:          dupes_on_news(lp); return 0;
        case WM_APP_SUGGEST:        suggest_on_news(lp); return 0;
        case WM_APP_SPACE:          drives_on_news(lp); return 0;
        case WM_APP_BIN: {
            // Told through shared memory, which has to be given back
            LONG event;
            HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wp), static_cast<DWORD>(lp), nullptr, &event);
            if (lock) SHChangeNotification_Unlock(lock);
            drives_on_bin_changed();
            return 0;
        }
        case WM_APP_DETAILS:        pane_on_details(lp); return 0;
        case WM_APP_INDEX_CHECKED:  index_on_checked(lp); return 0;
        case WM_APP_DRIVE_UPDATE:   index_on_update(lp); return 0;
        case WM_APP_THUMB:
            thumbs_on_result(lp);
            for (Pane &p : app.panes) if (p.icons) InvalidateRect(p.list, nullptr, FALSE);
            return 0;
        case WM_APP_GO_TO: {
            auto g = take_result<GoTo>(lp);
            pane_open(app.panes[g->pane], g->path);
            return 0;
        }

        case WM_ENDSESSION:
            if (wp) {
                save_settings();
                app.catalog.stop(3000);
            }
            return 0;
        case WM_DESTROY:
            drivebar_end();
            drops_end();
            app.menu.end();
            end_expecting();
            save_settings();
            ShowWindow(hwnd, SW_HIDE);
            app.indexer.cancel_and_wait(3000);
            app.catalog.stop(5000);
            PostQuitMessage(0);
            return 0;
    }
    LRESULT menu;
    if (theme_menu_bar(hwnd, msg, wp, lp, &menu)) return menu;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Keyboard shortcuts. Returns true when the key was handled.
static bool on_shortcut(const MSG &m) {
    const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    Pane &p = app.pane();
    // While a name is being edited, every key belongs to that box.
    if (GetParent(m.hwnd) == app.panes[0].list || GetParent(m.hwnd) == app.panes[1].list) return false;
    const bool in_list = m.hwnd == app.panes[0].list || m.hwnd == app.panes[1].list;
    auto command = [](int id) {
        run_command(id, false);
        return true;
    };
    if (m.message == WM_SYSKEYDOWN) {
        switch (m.wParam) {
            case VK_UP:     return command(IDM_UP);
            case VK_LEFT:   return command(IDM_BACK);
            case VK_RIGHT:  return command(IDM_FORWARD);
            case VK_RETURN: return in_list && command(IDM_PROPERTIES);
        }
        return false;
    }
    if (m.message != WM_KEYDOWN) return false;
    if (ctrl && shift) {
        switch (m.wParam) {
            case 'N': return command(IDM_NEW_FOLDER);
            case 'T': return command(IDM_REOPEN_TAB);
            case 'C': return in_list && command(IDM_COPY_PATH);
            case '1': return command(IDM_VIEW_ICONS);
            case '6': return command(IDM_VIEW_DETAILS);
        }
    }
    // Only from a list, so that these never act on files while text has the focus.
    if (in_list && ctrl && !shift) {
        switch (m.wParam) {
            case 'X': return command(IDM_CUT);
            case 'C': return command(IDM_COPY);
            case 'V': return command(IDM_PASTE);
            case 'Z': return command(IDM_UNDO);
            case 'A': return command(IDM_SELECT_ALL);
        }
    }
    if (in_list && m.wParam == VK_DELETE) return command(shift ? IDM_DELETE_FOREVER : IDM_DELETE);
    if (in_list && m.wParam == VK_F2) return command(IDM_RENAME);
    if (ctrl) {
        switch (m.wParam) {
            case VK_TAB: return command(shift ? IDM_LAST_TAB : IDM_NEXT_TAB);
            case VK_RETURN: if (in_list) return command(IDM_OPEN_TAB); break;
            case 'T': return command(IDM_NEW_TAB);
            case 'W': case VK_F4: return command(IDM_CLOSE_TAB);
            case 'N': return command(IDM_NEW_WINDOW);
            case 'D': return !shift && command(IDM_DUPES);
        }
        if (!shift && m.wParam >= '1' && m.wParam <= '9') {
            const int n = static_cast<int>(p.tabs.size());
            tab_select(p, m.wParam == '9' ? n - 1 : static_cast<int>(m.wParam - '1'));
            return true;
        }
    }
    auto focus_all = [](HWND edit) {
        SetFocus(edit);
        SendMessageW(edit, EM_SETSEL, 0, -1);
        return true;
    };
    switch (m.wParam) {
        case 'F': return ctrl && focus_all(app.edt_search);
        case 'L': return ctrl && focus_all(p.edt_path);
        case VK_F5:
            pane_refresh(app.panes[0]);
            pane_refresh(app.panes[1]);
            refresh_drives();
            return true;
        case VK_F6:
            SetFocus(app.other().list);
            return true;
        case VK_TAB:
            // Between the lists Tab swaps panes; elsewhere it moves through the controls.
            if (in_list) {
                SetFocus(app.other().list);
            } else {
                HWND from = m.hwnd;
                while (from && GetParent(from) != app.hwnd) from = GetParent(from);
                if (HWND next = GetNextDlgTabItem(app.hwnd, from, shift)) SetFocus(next);
            }
            return true;
        case VK_RETURN:
            if (m.hwnd == p.edt_path) {
                pane_open_typed(p);
                return true;
            }
            if (m.hwnd == app.edt_search) {
                run_query_now();
                SetFocus(p.list);
                return true;
            }
            return false;
        case VK_ESCAPE:
            if (m.hwnd == p.edt_path) {
                pane_show_path(p);
                SetFocus(p.list);
                return true;
            }
            if (SendMessageW(app.cmb_type, CB_GETDROPPEDSTATE, 0, 0) || SendMessageW(app.cmb_size, CB_GETDROPPEDSTATE, 0, 0) ||
                SendMessageW(app.cmb_date, CB_GETDROPPEDSTATE, 0, 0)) {
                return false;
            }
            if (p.dupe) {                      // what took long to find stays
                if (query_from_screen(); p.has_query()) query_to_controls(p.query = {});
                else dupes_stop(p);
                SetFocus(p.list);
                return true;
            }
            // Too quick to have been seen running: whoever pressed Esc meant the search itself.
            if (pane_can_stop(p) && GetTickCount64() - p.started >= 250) {
                KillTimer(app.hwnd, IDT_SEARCH);
                pane_stop(p);
                return true;
            }
            if (p.searching || p.has_query()) {
                pane_open(p, p.target);
                return true;
            }
            return false;
    }
    return false;
}

// The middle button opens a folder in a tab behind this one.
static bool on_middle_click(const MSG &m) {
    if (m.message != WM_MBUTTONUP) return false;
    const POINT at = {static_cast<short>(LOWORD(m.lParam)), static_cast<short>(HIWORD(m.lParam))};
    std::wstring folder, scratch;
    if (m.hwnd == app.tree) {
        if (tree_hit(at, folder)) tab_new(app.pane(), folder, {}, false);
        return true;
    }
    for (Pane &p : app.panes) {
        if (m.hwnd != p.list) continue;
        LVHITTESTINFO hit = {};
        hit.pt = at;
        const int i = ListView_HitTest(p.list, &hit);
        if (p.rows && i >= 0 && static_cast<uint32_t>(i) < p.rows->count() &&
            (p.rows->kind == Listing::DRIVES || p.rows->row(static_cast<uint32_t>(i), scratch).folder)) {
            tab_new(p, p.rows->path(static_cast<uint32_t>(i)), {}, false);
        }
        return true;
    }
    return false;
}

void dispatch_message(MSG &m) {
    if (suggest_message(m)) return;
    if (on_middle_click(m)) return;
    if (on_shortcut(m)) return;
    TranslateMessage(&m);
    DispatchMessageW(&m);
}

#ifdef FDB_TEST_HOOKS
// Windows puts questions where people can see them. A test must not disturb anyone.
static LRESULT CALLBACK keep_questions_away(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_ACTIVATE) {
        wchar_t cls[16] = L"";
        HWND h = reinterpret_cast<HWND>(wp);
        if (GetClassNameW(h, cls, 16) && lstrcmpW(cls, L"#32770") == 0) {
            SetWindowPos(h, nullptr, -30000, 300, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
#endif

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    int argc = 0, helper_exit = 0;
    OpenRequest open;
    if (LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        bool helper = run_index_helper(argc, argv, helper_exit) || run_setup_command(argc, argv, helper_exit);
        LocalFree(argv);
        if (helper) return helper_exit;
    }
    if (LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        const bool helper = run_details_helper(argc, argv) || run_properties_helper(argc, argv) || run_menu_helper(argc, argv) ||
                            run_win_e_helper(argc, argv);
        if (!helper) open = read_open_args(argc, argv);
        LocalFree(argv);
        if (helper) return 0;
    }
    if (!open.for_explorer.empty()) {
        ShellExecuteW(nullptr, L"open", L"explorer.exe", quoted_arg(open.for_explorer).c_str(), nullptr, SW_SHOWNORMAL);
        return 0;
    }
    if (hand_over(open)) return 0;
    // An empty card reader should be an error code, not a message box.
    SetErrorMode(SEM_FAILCRITICALERRORS);
    (void)OleInitialize(nullptr);

    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES |
                                ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
#ifdef FDB_TEST_HOOKS
    if (GetEnvironmentVariableW(L"FDB_TEST_QUIET", nullptr, 0)) SetWindowsHookExW(WH_CBT, keep_questions_away, nullptr, GetCurrentThreadId());
#endif
    if (!init_paths()) return 0;
    theme_set_dark(ini_int(L"window", L"dark", 1) != 0);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"FileDBMainWindow";
    RegisterClassExW(&wc);

    RECT r = {ini_int(L"window", L"left", 0), ini_int(L"window", L"top", 0),
              ini_int(L"window", L"right", 0), ini_int(L"window", L"bottom", 0)};
    HDC hdc = GetDC(nullptr);
    app.dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    // Ignore a saved position on a monitor that is no longer connected.
    HMONITOR monitor = r.right > r.left && r.bottom > r.top ? MonitorFromRect(&r, MONITOR_DEFAULTTONULL) : nullptr;
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    const bool saved = monitor && GetMonitorInfoW(monitor, &mi);
    if (saved) r = keep_in_reach(r, mi.rcWork, scale(120));
    int width = scale(1400), height = scale(820);
    RECT work;
    if (!saved && SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        width = clamp_int(width, scale(990), work.right - work.left);
        height = clamp_int(height, scale(480), work.bottom - work.top);
    }
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Deep Drive", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        saved ? r.left : CW_USEDEFAULT, saved ? r.top : CW_USEDEFAULT,
        saved ? r.right - r.left : width, saved ? r.bottom - r.top : height, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    if (show == SW_SHOWNORMAL && ini_int(L"window", L"maximized", 0)) show = SW_SHOWMAXIMIZED;
#ifdef FDB_TEST_HOOKS
    if (GetEnvironmentVariableW(L"FDB_TEST_QUIET", nullptr, 0)) {
        SetWindowPos(hwnd, nullptr, -30000, 100, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        show = SW_SHOWNOACTIVATE;
    }
#endif
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    release_turn();
    if (!open.path.empty()) open_from_outside(open);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        dispatch_message(msg);
    }
    OleUninitialize();
    return static_cast<int>(msg.wParam);
}
