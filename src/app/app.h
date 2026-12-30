// The window's state, shared by window.cpp, panes.cpp and tree.cpp. Only the
// window's thread touches it.
#pragma once
#include "catalog.h"
#include "columns.h"
#include "details.h"
#include "fileops.h"
#include "index.h"
#include "indexer.h"
#include "listing.h"
#include "opening.h"
#include "shellmenu.h"
#include "watch.h"

#include <unordered_map>
#include <unordered_set>

enum {
    IDC_DRIVE_COMBO = 101, IDC_BTN_INDEX_DRIVE, IDC_BTN_INDEX_DIR, IDC_BTN_STOP,
    IDC_SEARCH_EDIT = 106, IDC_BTN_CLEAR, IDC_CHK_NOCASE, IDC_CHK_NAMEONLY, IDC_CHK_INFOLDER,
    IDC_TYPE_COMBO, IDC_TREE, IDC_SIZE_COMBO, IDC_PROGRESS, IDC_CHK_TREE, IDC_CHK_DARK, IDC_STATUS, IDC_TOOLBAR,
    IDC_DATE_COMBO = 119,
    IDC_DRIVEBAR = 150,

    // Each pane owns PANE_ID_STRIDE control IDs, laid out as below
    IDC_PANE_BASE = 120, PANE_ID_STRIDE = 10,
    PANE_UP = 0, PANE_PATH, PANE_LIST, PANE_INFO, PANE_TABS,

    IDT_SEARCH = 201,
    IDT_BUSY = 210,      // + pane
    IDT_CHANGED = 220,   // + pane
    IDT_SELECTION = 230,
    IDT_OUTDATED = 240,  // + pane
    IDT_MENU = 250,
    IDT_WARM, IDT_OPEN, IDT_DUPES, IDT_SPACE, IDT_BIN, IDT_MODEL
};

// Menu and toolbar commands
enum {
    IDM_OPEN = 1000, IDM_OPEN_OTHER, IDM_OPEN_EXPLORER, IDM_SHOW_EXPLORER, IDM_NEW_FOLDER, IDM_RENAME, IDM_DELETE,
    IDM_DELETE_FOREVER, IDM_PROPERTIES, IDM_CLOSE, IDM_UNDO, IDM_CUT, IDM_COPY, IDM_PASTE, IDM_COPY_TO, IDM_MOVE_TO,
    IDM_SELECT_ALL, IDM_INVERT, IDM_COPY_PATH, IDM_COPY_NAME, IDM_VIEW_ICONS, IDM_VIEW_DETAILS, IDM_FIT_COLUMNS,
    IDM_RESET_COLUMNS, IDM_SHOW_TOOLBAR, IDM_SHOW_STATUS, IDM_SHOW_TREE, IDM_DARK, IDM_REFRESH, IDM_BACK, IDM_FORWARD,
    IDM_UP, IDM_OTHER_PANE, IDM_FIND, IDM_ADDRESS, IDM_INDEX_DRIVE, IDM_INDEX_FOLDER, IDM_STOP_INDEX, IDM_KEYS,
    IDM_ABOUT, IDM_ASCENDING, IDM_DESCENDING, IDM_STOP, IDM_OPEN_TAB, IDM_NEW_TAB, IDM_CLOSE_TAB, IDM_REOPEN_TAB,
    IDM_NEXT_TAB, IDM_LAST_TAB, IDM_NEW_WINDOW, IDM_STAND_IN, IDM_WIN_E,
    IDM_DUPES, IDM_DUPES_INSIDE, IDM_KEEP_NEWEST, IDM_KEEP_OLDEST, IDM_EMPTY_BIN, IDM_SHOW_DRIVES,
    IDM_SUGGEST_NAMES, IDM_SORT_FILES, IDM_MODEL,
    IDM_PLACE = 1100,            // + place
    IDM_SORT = 1200,             // + column
    IDM_COLUMN = 1300,           // + column
    IDM_COPY_DEST = 1400,        // + destination; IDM_DEST_CHOOSE asks for one
    IDM_MOVE_DEST = 1500,
    IDM_DEST_CHOOSE = 99
};

enum {
    WM_APP_INDEX_PROGRESS = WM_APP + 1,
    WM_APP_INDEX_DONE,       // IndexResult
    WM_APP_PANE_RESULT,      // PaneResult
    WM_APP_FOLDER_CHANGED,   // wParam = pane
    WM_APP_ROWS_CHECKED,     // CheckResult
    WM_APP_TREE_RESULT,      // TreeResult
    WM_APP_DRIVES,           // std::vector<DriveInfo>
    WM_APP_STATUS,           // std::wstring
    WM_APP_GO_TO,            // GoTo
    WM_APP_FILE_OP,          // OpResult
    WM_APP_THUMB,            // ThumbResult
    WM_APP_DETAILS,          // DetailsResult
    WM_APP_INDEX_CHECKED,    // IndexCheck
    WM_APP_DRIVE_UPDATE,     // DriveUpdate
    WM_APP_MENU,             // MenuEvent
    WM_APP_OPEN,             // OpenRequest
    WM_APP_DUPES,            // DupeNews
    WM_APP_SPACE,            // SpaceNews
    WM_APP_SUGGEST,          // SuggestNews
    WM_APP_BIN               // from Windows: something in the Recycle Bin changed
};

// What the search row says. Each pane remembers its own.
struct Query {
    std::wstring text, type, size, date;
    bool ignore_case = true, name_only = false, in_folder = false;
};

// What is really on disk for a search result.
struct Checked {
    bool     known = true, missing = false;
    uint64_t size = 0, modified = 0, created = 0, accessed = 0;
    uint32_t attributes = 0;
};

// What the details helper read for one file.
struct Details {
    uint64_t modified = 0, have = 0;           // one bit per column
    std::vector<std::wstring> text;            // from COL_DISK_SIZE on
};

// AGAIN: a search repeated because the index changed.
enum class ResultKind { FOLDER, REFRESH, SEARCH, SORT, AGAIN };

// A search result, wherever it is in later results: an index and an ID in it.
using ResultSpot = std::pair<const SearchIndex *, uint32_t>;

// What is selected and in view, to find again in newer rows
struct Place {
    bool   known = false;
    RowKey top, focus;
    int    top_row = 0, focus_row = -1;
    std::vector<RowKey> chosen;
};

struct DupeTab;                      // dupeview.cpp

// What a tab remembers while another one is on screen. The pane is its own current tab.
struct TabState {
    std::wstring path;               // folder on screen (or under the search); empty = This PC
    std::wstring target;             // folder being opened, otherwise same as path
    ListingPtr   rows;
    bool         searching = false;
    Query        query;
    Order        order;
    bool         icons = false;      // Extra Large rather than Details
    std::vector<std::wstring> back, forward;
    uint64_t     free_bytes = FDB_SIZE_UNKNOWN, capacity = FDB_SIZE_UNKNOWN;
    std::map<ResultSpot, Checked> checked;           // results seen so far
    ULONGLONG    read_ms = 0;        // how long the last read took
    ULONGLONG    updated_at = 0, search_ms = 0;
    SearchRequest last_search;
    IndexSetPtr  sizes_from;         // that folder sizes were taken from
    Place        place;              // to return to
    RowKey       select;             // once it is first read
    bool         typed = false;      // `target` came from outside, and may be a file
    std::shared_ptr<DupeTab> dupe;   // set in a tab that looks for duplicates. It is also `searching`

    bool has_query() const;
};

struct Pane : TabState {
    HWND btn_up = nullptr, edt_path = nullptr, list = nullptr, lbl_info = nullptr, strip = nullptr;
    RECT rc = {};
    std::vector<TabState> tabs;      // the current one's place is empty
    int          tab = 0;

    // Columns, for folders [0], search results [1] and duplicates [3]. Those of This PC [2] are fixed.
    std::vector<ShownColumn> columns[4];
    int              layout = -1;    // which of them are on screen
    std::vector<int> slots;          // the list's column number -> Column

    enum { NAV_NEW, NAV_BACK, NAV_FORWARD } nav = NAV_NEW;

    // Rows to select once they appear, after a file operation
    struct { std::wstring folder; std::vector<RowKey> keys; bool edit = false; } after;
    // After Windows' New menu: whatever appears next
    struct { std::wstring folder; ULONGLONG until = 0; } expect;
    std::wstring renaming;           // path of the item whose name is being edited

    std::unordered_map<std::wstring, Details> details;
    std::vector<std::pair<std::wstring, uint64_t>> details_wanted;
    bool         details_busy = false;

    uint64_t     request = 0;        // newest background request; older answers are dropped
    Cancel       cancel;
    bool         busy = false;
    ResultKind   busy_with = ResultKind::FOLDER;
    bool         changed = false;    // the folder changed while busy
    ULONGLONG    started = 0;        // when the request began, in ms
    std::wstring busy_text;

    bool         checking = false;
    int          check_from = 0, check_to = -1;
    // When the index changes, what is on screen follows, but not all the time.
    bool         outdated = false;

    int          drop_row = -1;      // the folder that files dragged over it would go into

    int index() const;
};

struct PaneResult {
    int          pane;
    uint64_t     request;
    ResultKind   kind;
    ListingPtr   rows;
    std::wstring path;
    RowKey       select;
    std::wstring message;
    bool         clear = false;
    bool         damaged = false;    // the index is
    IndexPtr     culprit = nullptr;  // which, if known
    IndexSetPtr  index = nullptr;    // what folder sizes are from
    bool         unchanged = false;  // the sizes are as before, so nothing was read
    uint64_t     free_bytes = FDB_SIZE_UNKNOWN, capacity = FDB_SIZE_UNKNOWN;
};

struct DetailsResult {
    int pane;
    std::vector<int> columns;
    std::vector<std::pair<std::wstring, Details>> files;
};

struct CheckResult {
    int pane;
    IndexSetPtr index;               // keeps the rows' indexes alive
    std::vector<std::pair<ResultSpot, Checked>> rows;
};

struct IndexCheck { std::wstring root; IndexPtr index; fdb_status_t status; };

struct GoTo { int pane; std::wstring path; };

struct App {
    HWND hwnd = nullptr;
    HWND lbl_drive, cmb_drive, btn_index_drive, btn_index_dir, btn_stop, chk_tree, chk_dark;
    HWND lbl_search, edt_search, btn_clear, lbl_type, cmb_type, lbl_size, cmb_size, lbl_date, cmb_date;
    HWND chk_nocase, chk_nameonly, chk_infolder, tree, status, toolbar, progress, drivebar = nullptr;
    HWND last_focus = nullptr;       // restored when the window is activated again

    Pane panes[2];
    int  active = 0;
    bool syncing = false;            // set while code, not the user, changes controls

    HFONT font_ui = nullptr, font_bold = nullptr;
    int   dpi = 96;
    bool  show_tree = true, show_toolbar = true, show_status = true, show_drives = true;
    int   tree_w = 0;
    int   pane_permille = 500;       // left pane's share of the space for both panes
    int   main_top = 0, main_bottom = 0;
    int   split_x[2] = {};           // tree | left pane, left pane | right pane
    int   dragging = 0;              // 0 = no, otherwise splitter number + 1

    std::wstring ini_path;
    Catalog      catalog;
    Cancel       index_check;        // set while an index file is read through
    Indexer      indexer;
    FolderWatch  watch;
    DetailsReader details;
    std::unordered_set<uint64_t> running;       // copies, moves and so on, by FileOp::id
    bool         closing = false;    // close once they have finished
    std::vector<std::vector<Change>> undo;
    std::vector<std::wstring> recent;           // folders copied or moved to
    std::unordered_set<std::wstring> cut;       // drawn faded until pasted
    DWORD        cut_clipboard = 0;             // clipboard contents they belong to
    std::vector<std::pair<int, std::wstring>> closed_tabs;       // pane and folder, newest last
    ShellMenu    menu;
    bool         menu_open = false;             // the helper's, so the window still looks active
    std::vector<std::vector<std::wstring>> drives;   // what each line of cmb_drive stands for

    Pane &pane() { return panes[active]; }
    Pane &other() { return panes[1 - active]; }
};
extern App &app;                     // never destroyed: background threads may outlive the window

int  scale(int px);                  // from 96 dpi
void set_status(const std::wstring &text);
std::wstring status_text();
void dispatch_message(MSG &m);       // what the main loop does with each one
void set_text(HWND h, const std::wstring &text);
std::wstring get_text(HWND h);
void set_active_pane(int which);
void query_to_controls(const Query &q);
void query_from_screen();                      // into the active pane
void open_from_outside(const OpenRequest &r);

// icons.cpp
HIMAGELIST icons_init();
std::wstring type_of(const RowView &v);          // e.g. "Text Document"
int icon_for(std::wstring_view name, uint32_t attributes, bool drive);

// filters.cpp
struct Filters {
    fdb_type_filter_t type = FDB_TYPE_ANY;
    std::string extensions;
    bool by_size = false, size_invalid = false;
    fdb_u64 min_size = 0, max_size = 0;
    bool by_date = false, date_invalid = false;
    fdb_u32 min_date = 0, max_date = 0;
};
Filters resolve_filters(const Query &q);
void fill_filter_combos(HWND type, HWND size, HWND date);
std::wstring kind_of(std::wstring_view file_name);     // "picture"; empty if in none of the groups
const wchar_t *any_type_label();
const wchar_t *any_size_label();
const wchar_t *any_date_label();

// panes.cpp
void pane_open(Pane &p, const std::wstring &path, const RowKey &select = {});  // clears the search
void pane_open_typed(Pane &p);
void pane_leave(Pane &p);                      // before another tab takes its place
void pane_enter(Pane &p);                      // after
void pane_go_up(Pane &p);
bool pane_can_stop(const Pane &p);
void pane_stop(Pane &p);                       // give up what it is doing, and keep what it shows
void pane_refresh(Pane &p);                    // read again, keeping selection and scroll position
void pane_run_query(Pane &p);                  // search, or show the folder if the query is empty
void pane_show_path(Pane &p);
void pane_set_order(Pane &p, int column);
void pane_sort(Pane &p, Order order);
void pane_go(Pane &p, bool forward);
void pane_set_view(Pane &p, bool icons);
void pane_toggle_column(Pane &p, int id);
void pane_reset_columns(Pane &p);
std::vector<ShownColumn> duplicate_columns();
void pane_fit_columns(Pane &p);
void pane_capture_columns(Pane &p);            // widths and order, from the screen
void pane_make_icon_list(Pane &p);             // after a DPI change
void pane_select(Pane &p, bool invert);
void pane_rename(Pane &p);
void pane_recheck(Pane &p);                    // look at the disk again for search results
void pane_on_details(LPARAM lp);
bool pane_over_name(const Pane &p, int row, POINT client);   // in Details
std::vector<uint32_t> pane_selection(const Pane &p, size_t limit);
void open_file(int pane, const std::wstring &file);
void copy_text(const std::wstring &text);
void pane_open_selected(Pane &p);
void pane_on_result(LPARAM lp);
void pane_on_checked(LPARAM lp);
void pane_on_changed(int which);
void pane_on_timer(Pane &p, UINT_PTR base);
LRESULT pane_on_list_notify(Pane &p, NMHDR *hdr);
void panes_on_restored();                      // after having been minimized
void pane_replace_rows(Pane &p, ListingPtr rows);     // keeping selection and scroll position
void pane_select_rows(Pane &p, const std::vector<uint32_t> &rows);
void give_up_index(const IndexPtr &damaged);
void index_on_update(LPARAM lp);
void index_on_checked(LPARAM lp);
void show_index_status(bool always);           // or only in place of an earlier one

// commands.cpp
HMENU make_menu_bar();
void on_menu_open(HMENU menu);                 // ticks, greys and fills menus
void run_command(int id, bool from_toolbar);
void pane_menu(Pane &p, POINT screen, bool extended);
void tree_menu(const std::wstring &folder, POINT screen, bool extended);
void menu_on_event(LPARAM lp);
void menu_on_timer();
void menu_close();                             // the helper's, if it is open
void columns_menu(Pane &p, POINT screen);
void destination_menu(bool move, const RECT &button);
void rename_item(Pane &p, const std::wstring &path, const std::wstring &new_name);
void on_file_op(LPARAM lp);
uint64_t start_op(FileOp op);
void app_remember_undo(const std::vector<Change> &changes);
void drag_selection(Pane &p);
void on_clipboard_changed();
bool command_enabled(int id);
struct SuggestTarget { bool usable; std::wstring text; };
SuggestTarget suggest_target(const Pane &p);   // what the assistant would work on, in words
std::vector<std::wstring> suggest_paths(const Pane &p);

// dupeview.cpp. Those that take a pane expect a tab for duplicates on screen, except dupes_start.
void dupes_start(Pane &p, const std::wstring *folder);        // null: among what the pane shows, or again
std::wstring dupes_title(const DupeTab &d);
ListingPtr dupes_rows(const Pane &p);
void dupes_entered(Pane &p);
void dupes_left(TabState &t);
void dupes_closed(TabState &t);
bool dupes_can_stop(const Pane &p);
void dupes_stop(Pane &p);
void dupes_check(Pane &p);                     // whether the files are still there
bool dupes_can_select(const Pane &p);
void dupes_select(Pane &p, bool newest);       // all but the newest, or all but the oldest
void dupes_recycle(Pane &p);                   // what is selected
void dupes_on_changes(const std::vector<Change> &changes);
void dupes_on_news(LPARAM lp);
void dupes_on_timer();

// suggestview.cpp
struct ModelFiles;
void suggest_open();
void suggest_start(bool sort);                 // the same, and asks right away
bool suggest_on_op(OpKind kind, bool ok, const std::wstring &text);      // true: do not select what was changed
void suggest_on_selection();
void suggest_on_news(LPARAM lp);
bool suggest_message(MSG &m);                  // true if it was for that window, and is dealt with
void suggest_restyle();                        // after a change of theme or font
ModelFiles model_files();
bool model_is_on();                            // it has been used
void model_on_timer();

// dragdrop.cpp
void drops_init();
void drops_end();
void drag_files(HWND from, const std::vector<std::wstring> &paths);   // returns once they are dropped
void drop_on_op_done(uint64_t op, bool all_done);
#ifdef FDB_TEST_HOOKS
LRESULT drop_rehearsal(const COPYDATASTRUCT *cd);
#endif

// tabs.cpp
void tabs_create(Pane &p);
int  tabs_height();
void tabs_update(Pane &p);                     // titles
void tab_select(Pane &p, int n);
void tab_new(Pane &p, const std::wstring &path, const RowKey &select = {}, bool front = true, bool typed = false);
void tab_add(Pane &p, TabState t);             // beside the current one, and shows it
void tab_close(Pane &p, int n);
void tab_reopen();
void tab_step(Pane &p, int by);
int  tab_at(const Pane &p, POINT client);      // -1 if none
std::wstring tab_folder(const Pane &p, int n);

// bars.cpp
void create_bars();
int  toolbar_height();
int  status_height();
void place_bars(int width, int height, int toolbar_width);
void update_bars();                            // button states, selection and free space
LRESULT toolbar_on_notify(NMHDR *hdr);

// window.cpp, for the others
std::wstring ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *fallback);
void ini_set(const wchar_t *section, const wchar_t *key, const std::wstring &value);
bool pick_folder(const wchar_t *title, std::wstring &out);
void layout_window();

// drivebar.cpp
struct DrivebarPlace { bool beside = false; int w = 0, h = 0; };
void drivebar_create();
void drivebar_end();
// Beside the search row if the tiles fit into that room, otherwise in a row across.
DrivebarPlace drivebar_measure(int beside, int beside_h, int across);
void drives_set(const std::vector<DriveInfo> &drives);
void drives_refresh();                         // after files were deleted, copied and so on
void drives_on_news(LPARAM lp);
void drives_on_timer();
void drives_on_activate();
void drives_on_bin_changed();
bool bin_has_items();
void bin_empty(const std::wstring &root = {});  // asks first. Empty = of all drives

// tree.cpp
void tree_set_drives(const std::vector<DriveInfo> &drives);
void tree_on_result(LPARAM lp);
LRESULT tree_on_notify(NMHDR *hdr);
HTREEITEM tree_hit(POINT client, std::wstring &path);
