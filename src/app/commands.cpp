// Menus, and everything a menu, toolbar button or shortcut can do.
#include "app.h"
#include "drops.h"
#include "explorer.h"
#include "winkey.h"
#include "gui_theme.h"
#include "paths.h"
#include "suggest.h"
#include "text.h"

#include <algorithm>
#include <shlobj.h>

static const size_t k_items_max = 100000;      // in one file operation

// ---- What is selected ------------------------------------------------------

static bool is_folder_view(const Pane &p) { return !p.searching && !p.path.empty() && p.rows && p.rows->kind == Listing::FOLDER; }

// Set while a command is about a folder in the tree, and not what is selected in the pane
static std::wstring g_tree_folder;

static bool has_files_selected(const Pane &p) {
    if (!g_tree_folder.empty()) return root_length(g_tree_folder) != g_tree_folder.size();
    return p.rows && p.rows->kind != Listing::DRIVES && ListView_GetSelectedCount(p.list) > 0;
}

// Selected files and folders. Never drives. Something inside another selected
// folder is left out, since it goes along with that folder.
static std::vector<std::wstring> selected_paths(const Pane &p) {
    std::vector<std::wstring> out;
    if (!has_files_selected(p)) return out;
    if (!g_tree_folder.empty()) return {g_tree_folder};
    if (ListView_GetSelectedCount(p.list) > k_items_max) {
        MessageBoxW(app.hwnd, L"Please select 100,000 items or fewer at a time.", L"Deep Drive", MB_OK | MB_ICONINFORMATION);
        return out;
    }
    const std::vector<uint32_t> rows = pane_selection(p, k_items_max);
    if (p.rows->kind != Listing::SEARCH) {
        for (uint32_t i : rows) out.push_back(p.rows->path(i));
        return out;
    }
    std::unordered_set<std::wstring> all;
    std::wstring scratch;
    for (uint32_t i : rows) if (p.rows->row(i, scratch).folder) all.insert(p.rows->path(i));
    for (uint32_t i : rows) {
        std::wstring path = p.rows->path(i);
        bool inside = false;
        for (std::wstring up = parent_path(path); !all.empty() && !up.empty() && !inside; up = parent_path(up)) inside = all.count(up) > 0;
        if (!inside) out.push_back(std::move(path));
    }
    return out;
}

// ---- What the assistant works on: the selected files, or else all in the folder

SuggestTarget suggest_target(const Pane &p) {
    if (p.dupe || !p.rows || p.rows->kind == Listing::DRIVES) return {false, L"Open a folder, or select files in the main window."};
    const size_t selected = ListView_GetSelectedCount(p.list);
    if (selected == 0 && !is_folder_view(p)) return {false, L"Select some of these files in the main window."};
    const size_t all = selected ? selected : p.rows->count();
    size_t files = 0;
    std::wstring scratch;
    if (selected > 5000) files = selected;
    else if (selected) for (uint32_t i : pane_selection(p, 5000)) files += !p.rows->row(i, scratch).folder;
    else for (size_t i = 0; i < all; ++i) files += !p.rows->row(static_cast<uint32_t>(i), scratch).folder;
    const std::wstring where = is_folder_view(p) ? L" in " + (parent_path(p.path).empty() ? p.path : leaf_name(p.path)) : std::wstring();
    if (files == 0) return {false, selected ? L"Only folders are selected. Select files in the main window." : L"There are no files" + where};
    const std::wstring n = with_commas(files) + (selected ? L" selected" : L"") + (files == 1 ? L" file" : L" files");
    if (files > k_task_files_max) return {false, n + L" are too many. Select up to " + with_commas(k_task_files_max) + L" in the main window."};
    return {true, (selected ? L"" : files == 1 ? L"The only " : L"All ") + (selected || files > 1 ? n : L"file") + where};
}

std::vector<std::wstring> suggest_paths(const Pane &p) {
    std::vector<std::wstring> out;
    std::wstring scratch;
    if (ListView_GetSelectedCount(p.list) > 0) {
        for (uint32_t i : pane_selection(p, 5000)) if (!p.rows->row(i, scratch).folder) out.push_back(p.rows->path(i));
    } else if (is_folder_view(p)) {
        for (size_t i = 0; i < p.rows->count(); ++i) if (!p.rows->row(static_cast<uint32_t>(i), scratch).folder) out.push_back(p.rows->path(static_cast<uint32_t>(i)));
    }
    return out;
}

struct Chosen { std::wstring path; bool folder; };
static std::vector<Chosen> chosen(const Pane &p, size_t limit) {       // drives as well
    if (!g_tree_folder.empty()) return {{g_tree_folder, true}};
    std::vector<Chosen> out;
    std::wstring scratch;
    for (uint32_t i : pane_selection(p, limit)) {
        out.push_back({p.rows->path(i), p.rows->kind == Listing::DRIVES || p.rows->row(i, scratch).folder});
    }
    return out;
}

static std::wstring items(size_t n) { return with_commas(n) + (n == 1 ? L" item" : L" items"); }

// ---- File operations -------------------------------------------------------

uint64_t start_op(FileOp op) {
    static uint64_t last_id = 0;
    const uint64_t id = op.id = ++last_id;
    const size_t n = item_count(op);
    const wchar_t *doing = op.kind == OpKind::COPY ? L"Copying " : op.kind == OpKind::MOVE ? L"Moving "
        : op.kind == OpKind::RECYCLE || op.kind == OpKind::DELETE_FOREVER ? L"Deleting "
        : op.kind == OpKind::RENAME || op.kind == OpKind::ARRANGE ? L"Renaming or moving " : op.kind == OpKind::UNDO ? L"Undoing " : nullptr;
    set_status(op.kind == OpKind::EMPTY_BIN ? std::wstring(L"Emptying the Recycle Bin...") : doing ? doing + items(n) + L"..." : std::wstring(L"Making a new folder..."));
    app.running.insert(id);
    start_file_op(app.hwnd, app.hwnd, WM_APP_FILE_OP, std::move(op));
    return id;
}

static void remember_destination(const std::wstring &folder) {
    std::erase_if(app.recent, [&](const std::wstring &f) { return same_text(f, folder); });
    app.recent.insert(app.recent.begin(), folder);
    if (app.recent.size() > 8) app.recent.pop_back();
}

static void send_to(Pane &p, bool move, const std::wstring &folder) {
    FileOp op;
    op.kind = move ? OpKind::MOVE : OpKind::COPY;
    op.sources = selected_paths(p);
    op.folder = folder;
    op.pane = p.index();
    if (move) std::erase_if(op.sources, [&](const std::wstring &s) { return same_text(parent_path(s), folder); });
    if (op.sources.empty()) {
        if (has_files_selected(p) && move) set_status(L"Already in " + folder);
        return;
    }
    remember_destination(folder);
    start_op(std::move(op));
}

void drag_selection(Pane &p) { drag_files(p.list, selected_paths(p)); }

static void remove(Pane &p, bool forever) {
    if (p.dupe && g_tree_folder.empty()) {     // where at least one copy has to stay
        if (forever) set_status(L"Duplicates only go to the Recycle Bin. To delete a file for good, go to its folder: Ctrl+Enter.");
        else dupes_recycle(p);
        return;
    }
    FileOp op;
    op.kind = forever ? OpKind::DELETE_FOREVER : OpKind::RECYCLE;
    op.sources = selected_paths(p);
    op.pane = p.index();
    if (op.sources.empty()) return;
    // Windows itself asks before deleting for good.
    if (!forever && op.sources.size() > 50 &&
        MessageBoxW(app.hwnd, (L"Move " + items(op.sources.size()) + L" to the Recycle Bin?").c_str(), L"Deep Drive",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    start_op(std::move(op));
}

void rename_item(Pane &p, const std::wstring &path, const std::wstring &typed) {
    std::wstring name = typed;
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    name.erase(0, name.find_first_not_of(L' ') == std::wstring::npos ? name.size() : name.find_first_not_of(L' '));
    if (name.empty() || name == leaf_name(path) || path.empty()) return;
    if (name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
        // Not from inside the list's own notification
        post_result(app.hwnd, WM_APP_STATUS, 0, std::make_unique<std::wstring>(L"A name cannot contain  \\ / : * ? \" < > |"));
        MessageBeep(MB_ICONWARNING);
        return;
    }
    FileOp op;
    op.kind = OpKind::RENAME;
    op.sources = {path};
    op.name = name;
    op.pane = p.index();
    start_op(std::move(op));
}

static void undo_last() {
    if (app.undo.empty()) return;
    FileOp op;
    op.kind = OpKind::UNDO;
    op.undo = std::move(app.undo.back());
    op.pane = app.active;
    app.undo.pop_back();
    start_op(std::move(op));
}

void app_remember_undo(const std::vector<Change> &changes) {
    if (changes.empty()) return;
    app.undo.push_back(changes);
    if (app.undo.size() > 50) app.undo.erase(app.undo.begin());
}

void on_file_op(LPARAM lp) {
    auto r = take_result<OpResult>(lp);
    app.running.erase(r->id);
    drop_on_op_done(r->id, !r->stopped && r->message.empty());
    const size_t n = item_count(r->changes);
    static const wchar_t *const done[] = {L"Copied ", L"Moved ", L"Moved to the Recycle Bin: ", L"Deleted ", L"Renamed ", L"Made ", L"Undid ", L"", L"Renamed or moved "};
    std::wstring text = done[static_cast<int>(r->kind)] + items(r->kind == OpKind::DELETE_FOREVER || r->kind == OpKind::UNDO ? r->asked : n);
    if (r->kind == OpKind::RECYCLE && n < r->asked && !r->stopped) text = L"Deleted " + items(r->asked);
    if (r->kind == OpKind::EMPTY_BIN) text = L"Emptied the Recycle Bin: " + items(r->items) + L", " + size_text(r->bytes) + L".";
    if (!r->message.empty()) text = L"Not done: " + r->message;
    else if (r->stopped) text = r->kind == OpKind::DELETE_FOREVER || n == 0 ? std::wstring(L"Stopped.") : text + L", then stopped.";
    if (r->replaced) text += L"  " + items(r->replaced) + L" replaced; replacing cannot be undone.";
    set_status(text);

    if (r->kind != OpKind::UNDO) app_remember_undo(r->changes);
    const bool leave_selection = suggest_on_op(r->kind, r->message.empty() && !r->stopped, text);
    forget_recycled(app.undo, r->emptied);
    drives_refresh();
    dupes_on_changes(r->changes);

    for (Pane &p : app.panes) {
        if (p.dupe) continue;
        if (p.searching) {
            pane_recheck(p);
            continue;
        }
        p.after.keys.clear();
        p.after.folder = p.path;
        p.after.edit = r->kind == OpKind::NEW_FOLDER && p.index() == r->pane;
        if (r->kind != OpKind::RECYCLE && r->kind != OpKind::DELETE_FOREVER && !leave_selection) {
            for (const Change &c : r->changes) {
                if (same_text(parent_path(c.to), p.path)) {
                    RowKey k;
                    k.name = leaf_name(c.to);
                    p.after.keys.push_back(std::move(k));
                }
            }
        }
        // Network folders do not always report their changes.
        pane_refresh(p);
    }
    update_bars();
    if (!r->message.empty() && !app.closing) MessageBoxW(app.hwnd, r->message.c_str(), L"Deep Drive", MB_OK | MB_ICONWARNING);
    if (app.closing && app.running.empty()) DestroyWindow(app.hwnd);
}

// ---- Clipboard -------------------------------------------------------------

static UINT drop_effect_format() {
    static const UINT f = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    return f;
}

static void files_to_clipboard(Pane &p, bool cut) {
    const std::vector<std::wstring> paths = selected_paths(p);
    if (paths.empty()) return;
    HGLOBAL drop = make_hdrop(paths), effect = GlobalAlloc(GHND, sizeof(DWORD));
    if (drop && effect && OpenClipboard(app.hwnd)) {
        *static_cast<DWORD *>(GlobalLock(effect)) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY | DROPEFFECT_LINK;
        GlobalUnlock(effect);
        EmptyClipboard();
        if (SetClipboardData(CF_HDROP, drop)) drop = nullptr;
        if (SetClipboardData(drop_effect_format(), effect)) effect = nullptr;
        CloseClipboard();
        app.cut.clear();
        if (cut) app.cut.insert(paths.begin(), paths.end());
        app.cut_clipboard = GetClipboardSequenceNumber();
        for (Pane &x : app.panes) InvalidateRect(x.list, nullptr, FALSE);
        set_status(items(paths.size()) + (cut ? L" ready to move. Paste where they should go." : L" copied. Paste where the copies should go."));
    }
    if (drop) GlobalFree(drop);
    if (effect) GlobalFree(effect);
}

static void paste_files(Pane &p, const std::wstring &folder) {
    if (folder.empty() || !OpenClipboard(app.hwnd)) return;
    FileOp op;
    op.kind = OpKind::COPY;
    op.folder = folder;
    op.pane = p.index();
    op.sources = read_hdrop(GetClipboardData(CF_HDROP));
    if (HANDLE h = GetClipboardData(drop_effect_format())) {
        if (auto *e = static_cast<const DWORD *>(GlobalLock(h))) {
            if (GlobalSize(h) >= sizeof(DWORD) && (*e & DROPEFFECT_MOVE) && !(*e & DROPEFFECT_COPY)) op.kind = OpKind::MOVE;
            GlobalUnlock(h);
        }
    }
    // What was cut can be pasted only once.
    if (op.kind == OpKind::MOVE) EmptyClipboard();
    CloseClipboard();
    if (op.kind == OpKind::MOVE) std::erase_if(op.sources, [&](const std::wstring &s) { return same_text(parent_path(s), op.folder); });
    if (!op.sources.empty()) start_op(std::move(op));
}

void on_clipboard_changed() {
    if (!app.cut.empty() && GetClipboardSequenceNumber() != app.cut_clipboard) {
        app.cut.clear();
        for (Pane &p : app.panes) InvalidateRect(p.list, nullptr, FALSE);
    }
    update_bars();
}

// ---- Menus -----------------------------------------------------------------

static const struct { const wchar_t *name; const GUID *id; } k_places[] = {
    {L"&Home", &FOLDERID_Profile}, {L"&Desktop", &FOLDERID_Desktop}, {L"D&ocuments", &FOLDERID_Documents},
    {L"Down&loads", &FOLDERID_Downloads}, {L"&Music", &FOLDERID_Music}, {L"&Pictures", &FOLDERID_Pictures}, {L"&Videos", &FOLDERID_Videos}
};
static HMENU g_copy_to, g_move_to, g_sort, g_columns;
static std::vector<std::wstring> g_destinations;       // as last listed in a menu

static void add(HMENU m, int id, const wchar_t *text) { AppendMenuW(m, MF_STRING, static_cast<UINT_PTR>(id), text); }
static void line(HMENU m) { AppendMenuW(m, MF_SEPARATOR, 0, nullptr); }
static HMENU sub(HMENU m, const wchar_t *text) {
    HMENU s = CreatePopupMenu();
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(s), text);
    return s;
}
static void empty_menu(HMENU m) { while (DeleteMenu(m, 0, MF_BYPOSITION)) {} }

HMENU make_menu_bar() {
    HMENU bar = CreateMenu(), m = sub(bar, L"&File");
    add(m, IDM_OPEN, L"&Open\tEnter");
    add(m, IDM_OPEN_TAB, L"Open in New Ta&b\tCtrl+Enter");
    add(m, IDM_OPEN_OTHER, L"Open in O&ther Pane");
    add(m, IDM_OPEN_EXPLORER, L"Open in File E&xplorer");
    add(m, IDM_SHOW_EXPLORER, L"&Show in File Explorer");
    line(m);
    add(m, IDM_NEW_TAB, L"New T&ab\tCtrl+T");
    add(m, IDM_CLOSE_TAB, L"Close Tab\tCtrl+&W");
    add(m, IDM_REOPEN_TAB, L"Reopen Closed Tab\tCtrl+Shift+T");
    add(m, IDM_NEW_WINDOW, L"New W&indow\tCtrl+N");
    line(m);
    add(m, IDM_NEW_FOLDER, L"&New Folder\tCtrl+Shift+N");
    add(m, IDM_RENAME, L"Rena&me\tF2");
    add(m, IDM_DELETE, L"&Delete\tDel");
    add(m, IDM_DELETE_FOREVER, L"Delete &Permanently...\tShift+Del");
    add(m, IDM_EMPTY_BIN, L"Empt&y Recycle Bin...");
    line(m);
    add(m, IDM_PROPERTIES, L"P&roperties\tAlt+Enter");
    line(m);
    add(m, IDM_CLOSE, L"&Close\tAlt+F4");

    m = sub(bar, L"&Edit");
    add(m, IDM_UNDO, L"&Undo\tCtrl+Z");
    line(m);
    add(m, IDM_CUT, L"Cu&t\tCtrl+X");
    add(m, IDM_COPY, L"&Copy\tCtrl+C");
    add(m, IDM_PASTE, L"&Paste\tCtrl+V");
    line(m);
    g_copy_to = sub(m, L"Copy T&o");
    g_move_to = sub(m, L"Mo&ve To");
    line(m);
    add(m, IDM_SELECT_ALL, L"Select &All\tCtrl+A");
    add(m, IDM_INVERT, L"&Invert Selection");
    add(m, IDM_KEEP_NEWEST, L"Select All but Ne&west");
    add(m, IDM_KEEP_OLDEST, L"Select All but &Oldest");
    line(m);
    add(m, IDM_COPY_PATH, L"Copy &Full Path\tCtrl+Shift+C");
    add(m, IDM_COPY_NAME, L"Copy &Name");

    m = sub(bar, L"&View");
    add(m, IDM_VIEW_ICONS, L"E&xtra Large Icons\tCtrl+Shift+1");
    add(m, IDM_VIEW_DETAILS, L"&Details\tCtrl+Shift+6");
    line(m);
    g_sort = sub(m, L"S&ort By");
    g_columns = sub(m, L"&Columns");
    add(m, IDM_FIT_COLUMNS, L"Si&ze Columns to Fit");
    line(m);
    add(m, IDM_SHOW_TOOLBAR, L"&Toolbar");
    add(m, IDM_SHOW_STATUS, L"Status &Bar");
    add(m, IDM_SHOW_TREE, L"&Folder Tree");
    add(m, IDM_SHOW_DRIVES, L"Dri&ves and Recycle Bin");
    add(m, IDM_DARK, L"Dar&k Mode");
    line(m);
    add(m, IDM_REFRESH, L"&Refresh\tF5");
    add(m, IDM_STOP, L"&Stop Searching or Opening\tEsc");

    m = sub(bar, L"&Go");
    add(m, IDM_BACK, L"&Back\tAlt+Left");
    add(m, IDM_FORWARD, L"&Forward\tAlt+Right");
    add(m, IDM_UP, L"&Up One Level\tAlt+Up");
    line(m);
    add(m, IDM_PLACE, L"&This PC");
    for (size_t i = 0; i < std::size(k_places); ++i) add(m, IDM_PLACE + 1 + static_cast<int>(i), k_places[i].name);
    line(m);
    add(m, IDM_ADDRESS, L"&Address Box\tCtrl+L");
    add(m, IDM_OTHER_PANE, L"Oth&er Pane\tF6");

    m = sub(bar, L"&Tools");
    add(m, IDM_FIND, L"&Search\tCtrl+F");
    add(m, IDM_DUPES, L"Find Du&plicates\tCtrl+D");
    line(m);
    add(m, IDM_INDEX_DRIVE, L"Index Selected &Drive");
    add(m, IDM_INDEX_FOLDER, L"Index &Folder...");
    add(m, IDM_STOP_INDEX, L"S&top Indexing");
    line(m);
    add(m, IDM_MODEL, L"&Assistant...");
    line(m);
    add(m, IDM_STAND_IN, L"&Use Deep Drive Instead of File Explorer...");
    add(m, IDM_WIN_E, L"Open Deep Drive with &Win+E...");

    m = sub(bar, L"&Help");
    add(m, IDM_KEYS, L"&Keyboard Shortcuts");
    add(m, IDM_ABOUT, L"&About Deep Drive");
    return bar;
}

bool command_enabled(int id) {
    const Pane &p = app.pane();
    const UINT selected = g_tree_folder.empty() ? ListView_GetSelectedCount(p.list) : 1u;
    const bool files = has_files_selected(p);
    switch (id) {
        case IDM_OPEN: return selected > 0;
        case IDM_CLOSE_TAB: return p.tabs.size() > 1;
        case IDM_REOPEN_TAB: return !app.closed_tabs.empty();
        case IDM_OPEN_TAB:
        case IDM_OPEN_OTHER: case IDM_OPEN_EXPLORER: case IDM_SHOW_EXPLORER: case IDM_COPY_NAME: case IDM_COPY_PATH:
            return selected > 0 && p.rows;
        case IDM_PROPERTIES: return (selected > 0 && p.rows) || is_folder_view(p);
        case IDM_RENAME: return files && selected == 1;
        case IDM_SUGGEST_NAMES: case IDM_SORT_FILES: return files && !p.dupe && g_tree_folder.empty();
        case IDM_DELETE: case IDM_DELETE_FOREVER: case IDM_CUT: case IDM_COPY: case IDM_COPY_TO: case IDM_MOVE_TO: return files;
        case IDM_PASTE: return is_folder_view(p) && IsClipboardFormatAvailable(CF_HDROP);
        case IDM_NEW_FOLDER: return is_folder_view(p);
        case IDM_UNDO: return !app.undo.empty();
        case IDM_EMPTY_BIN: return bin_has_items() && app.running.empty();
        case IDM_BACK: return !p.dupe && (p.searching || !p.back.empty());
        case IDM_FORWARD: return !p.forward.empty();
        case IDM_UP: return !p.dupe && !p.target.empty();
        case IDM_DUPES: return !p.dupe || !dupes_can_stop(p);
        case IDM_KEEP_NEWEST: case IDM_KEEP_OLDEST: return dupes_can_select(p);
        case IDM_INDEX_DRIVE: case IDM_INDEX_FOLDER: return !app.indexer.running();
        case IDM_STOP_INDEX: return app.indexer.running();
        case IDM_STOP: return pane_can_stop(p);
        case IDM_FIT_COLUMNS: return ListView_GetView(p.list) == LV_VIEW_DETAILS;
        case IDM_RESET_COLUMNS: return p.layout != 2;
        default: return true;
    }
}

static bool command_ticked(int id) {
    const Pane &p = app.pane();
    if (id >= IDM_COLUMN && id < IDM_COLUMN + int{COL_COUNT}) return std::find(p.slots.begin(), p.slots.end(), id - IDM_COLUMN) != p.slots.end();
    const Order o = p.rows ? p.rows->order : p.order;
    if (id >= IDM_SORT && id < IDM_SORT + int{COL_COUNT}) return o.column == id - IDM_SORT;
    switch (id) {
        case IDM_VIEW_ICONS: return p.icons;
        case IDM_VIEW_DETAILS: return !p.icons;
        case IDM_ASCENDING: return !o.descending;
        case IDM_DESCENDING: return o.descending;
        case IDM_SHOW_TOOLBAR: return app.show_toolbar;
        case IDM_SHOW_STATUS: return app.show_status;
        case IDM_SHOW_TREE: return app.show_tree;
        case IDM_SHOW_DRIVES: return app.show_drives;
        case IDM_DARK: return theme_is_dark();
        case IDM_STAND_IN: return ExplorerSwitch(this_program()).is_on();
        case IDM_WIN_E: return win_e_is_on();
        default: return false;
    }
}

static void fill_destinations(HMENU m, bool move) {
    empty_menu(m);
    g_destinations.clear();
    const int base = move ? IDM_MOVE_DEST : IDM_COPY_DEST;
    auto label = [](std::wstring s) {
        for (size_t i = 0; (i = s.find(L'&', i)) != std::wstring::npos; i += 2) s.insert(i, 1, L'&');
        return s;
    };
    const Pane &other = app.other();
    if (is_folder_view(other)) {
        g_destinations.push_back(other.path);
        add(m, base, (L"&Other Pane:  " + label(other.path)).c_str());
        line(m);
    }
    for (const std::wstring &f : app.recent) {
        if (is_folder_view(other) && same_text(f, other.path)) continue;
        add(m, base + static_cast<int>(g_destinations.size()), label(f).c_str());
        g_destinations.push_back(f);
    }
    if (g_destinations.size() > (is_folder_view(other) ? 1u : 0u)) line(m);
    add(m, base + IDM_DEST_CHOOSE, L"&Choose Folder...");
}

static void fill_columns(HMENU m) {
    empty_menu(m);
    for (int c : {COL_NAME, COL_SIZE, COL_TYPE, COL_MODIFIED, COL_CREATED, COL_ACCESSED, COL_EXTENSION, COL_ATTRIBUTES,
                  COL_FOLDER, COL_PATH, COL_DISK_SIZE, COL_OWNER, COL_LINK}) add(m, IDM_COLUMN + c, column_def(c).title);
    line(m);
    auto group = [&](const wchar_t *title, std::initializer_list<int> ids) {
        HMENU s = sub(m, title);
        for (int c : ids) add(s, IDM_COLUMN + c, column_def(c).title);
    };
    group(L"Documents", {COL_TITLE, COL_SUBJECT, COL_AUTHORS, COL_TAGS, COL_COMMENTS, COL_RATING, COL_PAGES});
    group(L"Pictures and Video", {COL_DIMENSIONS, COL_TAKEN, COL_CAMERA, COL_LENGTH, COL_FRAME_W, COL_FRAME_H, COL_BITRATE});
    group(L"Music", {COL_ARTIST, COL_ALBUM, COL_TRACK, COL_GENRE, COL_YEAR, COL_LENGTH, COL_BITRATE, COL_TITLE});
    group(L"Programs", {COL_DESCRIPTION, COL_VERSION, COL_COMPANY, COL_PRODUCT});
    line(m);
    add(m, IDM_RESET_COLUMNS, L"Standard Columns");
}

static void fill_sort(HMENU m) {
    empty_menu(m);
    const Pane &p = app.pane();
    for (int c : p.slots) if (p.layout == 2 ? c == COL_NAME || c == COL_SIZE : column_sortable(c, p.searching)) {
        add(m, IDM_SORT + c, column_def(c).title);
    }
    line(m);
    add(m, IDM_ASCENDING, L"&Ascending");
    add(m, IDM_DESCENDING, L"&Descending");
}

static bool is_text_box(HWND h) {
    wchar_t cls[16] = L"";
    return h && GetClassNameW(h, cls, 16) && lstrcmpiW(cls, L"Edit") == 0;
}

void on_menu_open(HMENU m) {
    if (m == g_copy_to || m == g_move_to) fill_destinations(m, m == g_move_to);
    if (m == g_sort) fill_sort(m);
    if (m == g_columns) fill_columns(m);
    const bool typing = is_text_box(GetFocus());
    for (int i = 0, n = GetMenuItemCount(m); i < n; ++i) {
        const int id = static_cast<int>(GetMenuItemID(m, i));
        if (id < IDM_OPEN) {
            HMENU s = GetSubMenu(m, i);
            if (s && (s == g_copy_to || s == g_move_to)) EnableMenuItem(m, static_cast<UINT>(i), MF_BYPOSITION | (command_enabled(IDM_COPY_TO) ? MF_ENABLED : MF_GRAYED));
            if (s && s == g_columns) EnableMenuItem(m, static_cast<UINT>(i), MF_BYPOSITION | (app.pane().layout != 2 ? MF_ENABLED : MF_GRAYED));
            continue;
        }
        const bool for_text = typing && (id == IDM_UNDO || id == IDM_CUT || id == IDM_COPY || id == IDM_PASTE || id == IDM_SELECT_ALL);
        bool on = for_text || command_enabled(id);
        if (id == IDM_COLUMN + int{COL_NAME}) on = false;               // always shown
        EnableMenuItem(m, static_cast<UINT>(i), MF_BYPOSITION | (on ? MF_ENABLED : MF_GRAYED));
        CheckMenuItem(m, static_cast<UINT>(i), MF_BYPOSITION | (command_ticked(id) ? MF_CHECKED : MF_UNCHECKED));
    }
}

static void popup(HMENU m, POINT at, const RECT *keep_clear = nullptr) {
    TPMPARAMS t = {sizeof(t), {}};
    if (keep_clear) t.rcExclude = *keep_clear;
    const int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_VERTICAL, at.x, at.y, app.hwnd, keep_clear ? &t : nullptr);
    DestroyMenu(m);
    if (id) run_command(id, true);
}

void destination_menu(bool move, const RECT &button) {
    HMENU m = CreatePopupMenu();
    fill_destinations(m, move);
    popup(m, {button.left, button.bottom}, &button);
}

void columns_menu(Pane &p, POINT screen) {
    set_active_pane(p.index());
    if (p.layout == 2) return;
    HMENU m = CreatePopupMenu();
    fill_columns(m);
    line(m);
    add(m, IDM_FIT_COLUMNS, L"Size Columns to Fit");
    popup(m, screen);
}

static void add_suggestions(HMENU m) {
    if (!model_is_on() || !command_enabled(IDM_SUGGEST_NAMES)) return;
    add(m, IDM_SUGGEST_NAMES, L"Suggest Better Names");
    add(m, IDM_SORT_FILES, L"Sort into Folders");
}

// Used when Windows' menu cannot be had.
static void plain_menu(Pane &p, POINT screen) {
    HMENU m = CreatePopupMenu();
    if (!g_tree_folder.empty() || ListView_GetSelectedCount(p.list) > 0) {
        add(m, IDM_OPEN, L"Open\tEnter");
        add(m, IDM_OPEN_TAB, L"Open in New Tab\tCtrl+Enter");
        add(m, IDM_OPEN_OTHER, L"Open in Other Pane");
        add(m, IDM_SHOW_EXPLORER, L"Show in File Explorer");
        line(m);
        add(m, IDM_CUT, L"Cut\tCtrl+X");
        add(m, IDM_COPY, L"Copy\tCtrl+C");
        add(m, IDM_COPY_PATH, L"Copy Full Path\tCtrl+Shift+C");
        if (command_enabled(IDM_COPY_TO)) {
            // Both list the same folders, so the numbers in g_destinations agree.
            fill_destinations(sub(m, L"Copy To"), false);
            fill_destinations(sub(m, L"Move To"), true);
        }
        line(m);
        if (g_tree_folder.empty()) add(m, IDM_RENAME, L"Rename\tF2");
        add_suggestions(m);
        add(m, IDM_DELETE, L"Delete\tDel");
        line(m);
        SetMenuDefaultItem(m, IDM_OPEN, FALSE);
    } else {
        add(m, IDM_VIEW_ICONS, L"Extra Large Icons");
        add(m, IDM_VIEW_DETAILS, L"Details");
        line(m);
        if (p.dupe) {
            add(m, IDM_KEEP_NEWEST, L"Select All but Newest");
            add(m, IDM_KEEP_OLDEST, L"Select All but Oldest");
            line(m);
        }
        add(m, IDM_PASTE, L"Paste\tCtrl+V");
        add(m, IDM_NEW_FOLDER, L"New Folder\tCtrl+Shift+N");
        add(m, IDM_UNDO, L"Undo\tCtrl+Z");
        line(m);
        add(m, IDM_REFRESH, L"Refresh\tF5");
    }
    add(m, IDM_PROPERTIES, L"Properties\tAlt+Enter");
    popup(m, screen);
}

// ---- Windows' right-click menu ---------------------------------------------

static struct {
    uint64_t request = 0;                      // 0 = none under way
    int      pane = 0;
    POINT    at = {};
    std::wstring tree_folder, background;      // what it is about, if not the selection
    bool     shown = false;
    HWND     helper = nullptr;
} g_menu;

static void ask_for_menu(Pane &p, POINT screen, bool extended, const std::wstring &tree_folder) {
    ShellMenuAsk a;
    a.extended = extended;
    a.dark = theme_is_dark();
    a.after_open = CreatePopupMenu();
    a.after_copy = CreatePopupMenu();
    g_tree_folder = tree_folder;
    const std::vector<Chosen> what = chosen(p, 1001);
    bool folders = false;
    for (const Chosen &x : what) folders = folders || x.folder;
    g_menu.pane = p.index();
    g_menu.at = screen;
    g_menu.tree_folder = tree_folder;
    g_menu.background.clear();
    g_menu.shown = false;
    if (!what.empty()) {
        for (const Chosen &x : what) a.paths.push_back(x.path);
        a.handled = L"cut,copy,paste,delete,properties";
        if (tree_folder.empty() && has_files_selected(p)) a.handled += L",rename";
        const std::wstring &one = what[0].path;
        // A shortcut may lead to a folder, which should open here.
        if (folders || (one.size() > 4 && same_text(std::wstring_view(one).substr(one.size() - 4), L".lnk"))) a.handled += L",open,explore";
        if (folders) add(a.after_open, IDM_OPEN_TAB, L"Open in New Tab\tCtrl+Enter");
        if (folders && what.size() == 1) add(a.after_open, IDM_DUPES_INSIDE, L"Find Duplicates Inside");
        if (what.size() == 1) {
            if (!folders && p.searching) add(a.after_open, IDM_OPEN_TAB, L"Show in Its Folder\tCtrl+Enter");
            add(a.after_open, IDM_OPEN_OTHER, folders ? L"Open in Other Pane" : L"Show in Other Pane");
        }
        if (!folders && tree_folder.empty()) add_suggestions(a.after_copy);
        add(a.after_copy, IDM_COPY_PATH, L"Copy Full Path\tCtrl+Shift+C");
        if (has_files_selected(p)) {
            fill_destinations(sub(a.after_copy, L"Copy To"), false);
            fill_destinations(sub(a.after_copy, L"Move To"), true);
        }
    } else if (is_folder_view(p)) {
        a.folder = g_menu.background = p.path;
        a.handled = L"paste,properties,newfolder";
        HMENU m = a.after_open;
        add(m, IDM_VIEW_ICONS, L"Extra Large Icons");
        add(m, IDM_VIEW_DETAILS, L"Details");
        add(m, IDM_REFRESH, L"Refresh\tF5");
        line(m);
        add(m, IDM_PASTE, L"Paste\tCtrl+V");
        add(m, IDM_UNDO, L"Undo\tCtrl+Z");
        line(m);
        add(m, IDM_NEW_FOLDER, L"New Folder\tCtrl+Shift+N");
        on_menu_open(m);
    }
    g_tree_folder.clear();
    // This PC and search results have no background menu, and for very many items it would take too long.
    if ((a.paths.empty() && a.folder.empty()) || a.paths.size() > 1000) {
        DestroyMenu(a.after_open);
        DestroyMenu(a.after_copy);
        g_menu.request = 0;
        g_tree_folder = tree_folder;
        plain_menu(p, screen);
        g_tree_folder.clear();
        return;
    }
    g_menu.request = app.menu.ask(a);
    SetTimer(app.hwnd, IDT_MENU, 2000, nullptr);
}

void pane_menu(Pane &p, POINT screen, bool extended) {
    set_active_pane(p.index());
    ask_for_menu(p, screen, extended, {});
}

void tree_menu(const std::wstring &folder, POINT screen, bool extended) { ask_for_menu(app.pane(), screen, extended, folder); }

static void menu_ended() {
    KillTimer(app.hwnd, IDT_MENU);
    g_menu.request = 0;
    if (std::exchange(app.menu_open, false) && GetForegroundWindow() != app.hwnd) SendMessageW(app.hwnd, WM_NCACTIVATE, FALSE, 0);
}

static void on_windows_command(Pane &p, const std::wstring &verb) {
    static const struct { const wchar_t *verb; int id; } k_known[] = {
        {L"open", IDM_OPEN}, {L"explore", IDM_OPEN}, {L"cut", IDM_CUT}, {L"copy", IDM_COPY}, {L"delete", IDM_DELETE},
        {L"rename", IDM_RENAME}, {L"properties", IDM_PROPERTIES}, {L"newfolder", IDM_NEW_FOLDER}
    };
    if (same_text(verb, L"paste")) {           // into the folder the menu was for
        const std::vector<Chosen> c = chosen(p, 1);
        const std::wstring into = !g_menu.background.empty() ? g_menu.background : !c.empty() && c[0].folder ? c[0].path : std::wstring();
        paste_files(p, into);
        return;
    }
    if (same_text(verb, L"delete") && GetKeyState(VK_SHIFT) < 0) {
        run_command(IDM_DELETE_FOREVER, true);
        return;
    }
    for (const auto &k : k_known) if (same_text(verb, k.verb)) run_command(k.id, true);
}

void menu_on_event(LPARAM lp) {
    auto e = take_result<MenuEvent>(lp);
    const bool current = e->request == g_menu.request && g_menu.request != 0;
    if (e->news == MenuNews::READY) {
        // Not if the user has gone on to something else.
        const HWND front = GetForegroundWindow();
        if (!current || (front && front != app.hwnd) || GetCapture()) {
            ShellMenu::cancel(*e);
            if (current) menu_ended();
            return;
        }
        KillTimer(app.hwnd, IDT_MENU);
        g_menu.shown = app.menu_open = true;
        g_menu.helper = e->helper;
        ShellMenu::show(*e, g_menu.at);
        return;
    }
    if (e->news == MenuNews::RUNNING || e->news == MenuNews::FAILED) app.menu.warm();
    if (!current) return;
    Pane &p = app.panes[g_menu.pane];
    const bool shown = g_menu.shown;
    menu_ended();
    set_active_pane(p.index());
    g_tree_folder = g_menu.tree_folder;
    switch (e->news) {
        case MenuNews::OWN: run_command(e->id, true); break;
        case MenuNews::HANDLED: on_windows_command(p, e->verb); break;
        case MenuNews::RUNNING:
            p.expect.folder = g_menu.background;
            p.expect.until = !g_menu.background.empty() && e->verb.starts_with(L".") ? GetTickCount64() + 5000 : 0;
            break;
        case MenuNews::FAILED:
            if (shown) set_status(L"An add-on in the right-click menu stopped working. Deep Drive is not affected.");
            else plain_menu(p, g_menu.at);
            break;
        default: break;
    }
    g_tree_folder.clear();
}

void menu_close() {
    if (app.menu_open) PostMessageW(g_menu.helper, WM_CANCELMODE, 0, 0);
}

void menu_on_timer() {
    KillTimer(app.hwnd, IDT_MENU);
    if (!g_menu.request || g_menu.shown) return;
    // The helper ends, and with it the request, as FAILED.
    set_status(L"An add-on takes too long, so this is Deep Drive's own menu. Right-click again for the full one.");
    app.menu.give_up();
}

// ---- Commands --------------------------------------------------------------

static void explorer(const std::wstring &path, bool select) {
    const std::wstring args = (select ? L"/select,\"" : L"\"") + path + L"\"";
    run_in_background([args] { ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL); });
}

static void press(int control) { SendMessageW(app.hwnd, WM_COMMAND, MAKEWPARAM(control, BN_CLICKED), 0); }
static void flip(HWND box, int control) {
    SendMessageW(box, BM_SETCHECK, SendMessageW(box, BM_GETCHECK, 0, 0) == BST_CHECKED ? BST_UNCHECKED : BST_CHECKED, 0);
    press(control);
}

static void on_dest(bool move, int which) {
    std::wstring folder;
    if (which == IDM_DEST_CHOOSE) {
        if (!pick_folder(move ? L"Move the Selected Items To" : L"Copy the Selected Items To", folder)) return;
    } else if (static_cast<size_t>(which) < g_destinations.size()) {
        folder = g_destinations[static_cast<size_t>(which)];
    } else {
        return;
    }
    send_to(app.pane(), move, folder);
}

// ---- In place of Explorer --------------------------------------------------

static void switch_win_e() {
    if (win_e_is_on()) {
        if (MessageBoxW(app.hwnd, L"Give Win+E back to File Explorer?", L"Deep Drive", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
        win_e_turn_off();
        set_status(L"Win+E opens File Explorer again.");
        return;
    }
    if (MessageBoxW(app.hwnd,
            L"Open Deep Drive with Win+E?\n\nNewer versions of Windows start File Explorer for Win+E without looking at any setting. "
            L"So a small part of Deep Drive has to run in the background, and start when you sign in. "
            L"It waits for Win+E, and does nothing with other keys.\n\nChoose \"Open Deep Drive with Win+E\" in the Tools menu again to stop it.",
            L"Deep Drive", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    set_status(win_e_turn_on() ? L"Win+E now opens Deep Drive." : L"Windows did not accept the change. Nothing was changed.");
}

static void stand_in() {
    ExplorerSwitch sw(this_program());
    const std::wstring undo = parent_path(this_program()) + L"\\Back to File Explorer.reg";
    const bool on = sw.is_on();
    if (MessageBoxW(app.hwnd, on
            ? L"Go back to File Explorer?\n\nFolders opened from other programs, and Win+E, will open in File Explorer again, as before."
            : L"Use Deep Drive instead of File Explorer?\n\nFolders and drives opened from other programs or the desktop "
              L"will open in Deep Drive. The taskbar and the desktop stay as they are.\n\n"
              L"Only your own Windows settings change. Choose this command again to go back. Should Deep Drive ever be missing, "
              L"open the file \"Back to File Explorer.reg\" in its folder instead.",
            L"Deep Drive", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    const bool ok = on ? sw.turn_off() : sw.turn_on(undo);
    if (on && ok) {
        DeleteFileW(undo.c_str());
        win_e_turn_off();
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    set_status(!ok ? L"Windows did not accept the change. Nothing was changed."
               : on ? L"Folders and Win+E open in File Explorer again." : L"Folders now open in Deep Drive.");
    if (ok && !on && !win_e_is_on()) switch_win_e();
}

static const wchar_t k_keys[] =
    L"Enter\tOpen\nBackspace, Alt+Up\tUp one level\nAlt+Left, Alt+Right\tBack, forward\nTab, F6\tOther pane\n\n"
    L"Ctrl+T, Ctrl+W\tNew tab, close tab\nCtrl+Shift+T\tReopen a closed tab\nCtrl+Tab, Ctrl+1 to 9\tNext tab, that tab\n"
    L"Ctrl+Enter, middle click\tOpen in a new tab\nCtrl+N\tNew window\n\n"
    L"Ctrl+F\tSearch\nCtrl+D\tFind duplicates in what is shown\nCtrl+L\tAddress box\nEsc\tStop, or clear the search\nF5\tRefresh\n\n"
    L"Ctrl+X, Ctrl+C, Ctrl+V\tCut, copy, paste\nCtrl+Z\tUndo\nCtrl+A\tSelect all\nF2\tRename\nDel\tMove to the Recycle Bin\n"
    L"Shift+Del\tDelete permanently\nCtrl+Shift+N\tNew folder\nCtrl+Shift+C\tCopy full path\nAlt+Enter\tProperties\n\n"
    L"Ctrl+Shift+1\tExtra large icons\nCtrl+Shift+6\tDetails\n\n"
    L"Drag with Ctrl\tCopy\nDrag with Shift\tMove\nDrag with the right button\tAsk\n\n"
    L"Size\t> 100 MB,  10 MB - 2 GB\nModified\t2024,  > 2024-05-17,  last 7 days\nType\tpdf, docx";

void run_command(int id, bool from_toolbar) {
    Pane &p = app.pane();
    // While a name or a search is being typed, Edit commands belong to that box.
    HWND focus = GetFocus();
    if (!from_toolbar && is_text_box(focus)) {
        const UINT msg = id == IDM_CUT ? WM_CUT : id == IDM_COPY ? WM_COPY : id == IDM_PASTE ? WM_PASTE : id == IDM_UNDO ? WM_UNDO : 0u;
        if (msg) { SendMessageW(focus, msg, 0, 0); return; }
        if (id == IDM_SELECT_ALL) { SendMessageW(focus, EM_SETSEL, 0, -1); return; }
    }
    if (id < IDM_PLACE && !command_enabled(id)) return;

    if (id >= IDM_MOVE_DEST) { on_dest(true, id - IDM_MOVE_DEST); return; }
    if (id >= IDM_COPY_DEST) { on_dest(false, id - IDM_COPY_DEST); return; }
    if (id >= IDM_COLUMN) { pane_toggle_column(p, id - IDM_COLUMN); return; }
    if (id >= IDM_SORT) { pane_set_order(p, id - IDM_SORT); return; }
    if (id == IDM_PLACE) { pane_open(p, L""); return; }
    if (id > IDM_PLACE && static_cast<size_t>(id - IDM_PLACE - 1) < std::size(k_places)) {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(*k_places[id - IDM_PLACE - 1].id, KF_FLAG_DONT_VERIFY, nullptr, &path))) pane_open(p, path);
        CoTaskMemFree(path);
        return;
    }

    const std::vector<Chosen> first = chosen(p, 1);
    const bool one_folder = !first.empty() && first[0].folder;
    const std::wstring path = first.empty() ? std::wstring() : first[0].path;
    RowKey in_parent;
    in_parent.name = leaf_name(path);
    switch (id) {
        case IDM_OPEN:
            if (g_tree_folder.empty()) pane_open_selected(p);
            else pane_open(p, path);
            break;
        case IDM_OPEN_TAB: {
            const std::vector<Chosen> all = chosen(p, 16);
            if (all.size() > 15) set_status(L"Select 15 folders or fewer to open them together.");
            else if (!one_folder && all.size() == 1) tab_new(p, parent_path(path), in_parent);
            else for (const Chosen &x : all) if (x.folder) tab_new(p, x.path, {}, all.size() == 1);
            break;
        }
        case IDM_NEW_TAB: tab_new(p, p.target); break;
        case IDM_CLOSE_TAB: tab_close(p, p.tab); break;
        case IDM_DUPES: dupes_start(p, nullptr); break;
        case IDM_DUPES_INSIDE: if (one_folder) dupes_start(p, &path); break;
        case IDM_KEEP_NEWEST: dupes_select(p, true); break;
        case IDM_KEEP_OLDEST: dupes_select(p, false); break;
        case IDM_REOPEN_TAB: tab_reopen(); break;
        case IDM_NEXT_TAB: tab_step(p, 1); break;
        case IDM_LAST_TAB: tab_step(p, -1); break;
        case IDM_NEW_WINDOW: {
            const std::wstring args = L"--new-window" + (p.target.empty() ? std::wstring() : quoted_arg(p.target));
            run_in_background([args] { ShellExecuteW(nullptr, nullptr, this_program().c_str(), args.c_str(), nullptr, SW_SHOWNORMAL); });
            break;
        }
        case IDM_STAND_IN: stand_in(); break;
        case IDM_WIN_E: switch_win_e(); break;
        case IDM_OPEN_OTHER:
            if (one_folder) {
                pane_open(app.other(), path);
            } else {
                pane_open(app.other(), parent_path(path), in_parent);
            }
            break;
        case IDM_OPEN_EXPLORER: explorer(one_folder ? path : parent_path(path), false); break;
        case IDM_SHOW_EXPLORER: explorer(path, true); break;
        case IDM_NEW_FOLDER: {
            FileOp op;
            op.kind = OpKind::NEW_FOLDER;
            op.folder = p.path;
            op.name = L"New folder";
            op.pane = p.index();
            start_op(std::move(op));
            break;
        }
        case IDM_RENAME: pane_rename(p); break;
        case IDM_SUGGEST_NAMES: suggest_start(false); break;
        case IDM_SORT_FILES: suggest_start(true); break;
        case IDM_MODEL: suggest_open(); break;
        case IDM_DELETE: remove(p, false); break;
        case IDM_DELETE_FOREVER: remove(p, true); break;
        case IDM_EMPTY_BIN: bin_empty(); break;
        case IDM_PROPERTIES: {
            std::vector<std::wstring> paths;
            for (const Chosen &x : chosen(p, 2000)) paths.push_back(x.path);
            if (paths.empty()) paths.push_back(p.path);
            if (!show_properties(paths)) set_status(L"Too many items selected to show their properties together.");
            break;
        }
        case IDM_CLOSE: PostMessageW(app.hwnd, WM_CLOSE, 0, 0); break;
        case IDM_UNDO: undo_last(); break;
        case IDM_CUT: files_to_clipboard(p, true); break;
        case IDM_COPY: files_to_clipboard(p, false); break;
        case IDM_PASTE: if (is_folder_view(p)) paste_files(p, p.path); break;
        case IDM_SELECT_ALL: SetFocus(p.list); pane_select(p, false); break;
        case IDM_INVERT: SetFocus(p.list); pane_select(p, true); break;
        case IDM_COPY_PATH:
        case IDM_COPY_NAME: {
            std::wstring text;
            for (const Chosen &x : chosen(p, k_items_max)) {
                text += (text.empty() ? L"" : L"\r\n") + (id == IDM_COPY_PATH ? x.path : leaf_name(x.path));
            }
            copy_text(text);
            break;
        }
        case IDM_VIEW_ICONS: pane_set_view(p, true); break;
        case IDM_VIEW_DETAILS: pane_set_view(p, false); break;
        case IDM_FIT_COLUMNS: pane_fit_columns(p); break;
        case IDM_RESET_COLUMNS: pane_reset_columns(p); break;
        case IDM_ASCENDING:
        case IDM_DESCENDING: pane_sort(p, {p.rows ? p.rows->order.column : p.order.column, id == IDM_DESCENDING}); break;
        case IDM_SHOW_TOOLBAR: app.show_toolbar = !app.show_toolbar; layout_window(); break;
        case IDM_SHOW_STATUS: app.show_status = !app.show_status; layout_window(); break;
        case IDM_SHOW_DRIVES: app.show_drives = !app.show_drives; layout_window(); break;
        case IDM_SHOW_TREE: flip(app.chk_tree, IDC_CHK_TREE); break;
        case IDM_DARK: flip(app.chk_dark, IDC_CHK_DARK); break;
        case IDM_REFRESH: PostMessageW(app.hwnd, WM_KEYDOWN, VK_F5, 0); break;
        case IDM_BACK: pane_go(p, false); break;
        case IDM_FORWARD: pane_go(p, true); break;
        case IDM_UP: pane_go_up(p); break;
        case IDM_OTHER_PANE: SetFocus(app.other().list); break;
        case IDM_FIND:
        case IDM_ADDRESS: {
            HWND edit = id == IDM_FIND ? app.edt_search : p.edt_path;
            SetFocus(edit);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            break;
        }
        case IDM_INDEX_DRIVE: press(IDC_BTN_INDEX_DRIVE); break;
        case IDM_INDEX_FOLDER: press(IDC_BTN_INDEX_DIR); break;
        case IDM_STOP: pane_stop(app.pane()); break;
        case IDM_STOP_INDEX: press(IDC_BTN_STOP); break;
        case IDM_KEYS: MessageBoxW(app.hwnd, k_keys, L"Keyboard Shortcuts", MB_OK); break;
        case IDM_ABOUT:
            MessageBoxW(app.hwnd, L"Deep Drive " FDB_APP_VERSION L"\n\nBrowse, search and manage files.", L"About Deep Drive", MB_OK);
            break;
    }
    update_bars();
}
