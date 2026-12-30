// The assistant: a window with a button for each task that the language model on this
// computer can help with. Pressing one gets a list of suggestions. Nothing happens to a file
// before the user has seen the list and pressed the button; then it is an operation like
// any other, which Ctrl+Z undoes as a whole.
#include "app.h"
#include "gui_theme.h"
#include "model.h"
#include "paths.h"
#include "suggest.h"
#include "text.h"

#include <algorithm>
#include <windowsx.h>

enum { IDC_WISH = 10, IDC_ASK, IDC_ROWS, IDC_APPLY, IDC_SAYS, IDC_NAMES, IDC_FOLDERS, IDC_FILES, IDC_INTRO, IDC_UNDO, IDC_REACT, IDC_SET_UP };
static const ULONGLONG k_idle = 5 * 60 * 1000;             // then the model ends

namespace {
struct Row {
    size_t file;                               // in Sheet::files
    Suggestion s;
    bool edited = false;                       // by the user, so later answers leave it alone
};
struct Sheet {
    HWND hwnd = nullptr, names = nullptr, folders = nullptr, target = nullptr, react = nullptr, wish = nullptr, ask = nullptr, set_up = nullptr, list = nullptr,
         intro = nullptr, says = nullptr, undo = nullptr, apply = nullptr, close = nullptr;
    Task task = Task::RENAME;
    int  pane = 0;
    bool all = false;                          // nothing was selected, so it is about the whole folder
    bool ready = false;                        // the model is there
    std::wstring base;                         // the folder being sorted
    std::vector<TaskFile> files;               // of these, what may be changed; known once it has looked
    size_t left_out = 0;
    std::vector<Row> rows;
    uint64_t id = 0;                           // of the round under way; older news is dropped
    Cancel cancel;
    bool busy = false, filling = false, applying = false;
    std::wstring news;                         // what came of the last batch
    std::wstring trouble;                      // why it stopped early
};
struct Matched { std::wstring from, to; };
struct SuggestNews {
    enum What { LOADING, FILES, SOME, DONE } what;
    uint64_t id;
    std::vector<TaskFile> files = {};
    size_t left_out = 0, first = 0;
    std::vector<Suggestion> some = {};
    std::vector<Matched> matched = {};         // folders that are there under another name
    std::wstring message = {};
};
}
static Sheet g_sheet;
static uint64_t g_last_id;
static LocalModel &g_model = *new LocalModel;  // never destroyed: a thread may still use it

static void post(HWND hwnd, SuggestNews n) { post_result(hwnd, WM_APP_SUGGEST, 0, std::make_unique<SuggestNews>(std::move(n))); }

// ---- In the background -----------------------------------------------------

static std::vector<std::wstring> folders_in(const std::wstring &folder) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(long_path(join_path(folder, L"*")).c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) &&
            fd.cFileName[0] != L'.') out.emplace_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

namespace {
struct Round {
    HWND hwnd;
    uint64_t id;
    Cancel cancel;
    ModelFiles model;
    Task task;
    std::wstring base, wish;
    std::vector<std::wstring> paths;           // to look at first, or else
    std::vector<TaskFile> files;

    void run();
    void ask_about_all(const std::vector<std::wstring> &there);
    bool ask(const std::string &request, std::string &answer, std::wstring &message) const {
        return g_model.ask(model, request, cancel, [this] { post(hwnd, {SuggestNews::LOADING, id}); }, answer, message);
    }
};
}

void Round::run() {
    if (files.empty()) {
        size_t left_out = 0;
        for (const std::wstring &p : paths) {
            WIN32_FILE_ATTRIBUTE_DATA d;
            if (cancelled(cancel)) return;
            if (!GetFileAttributesExW(long_path(p).c_str(), GetFileExInfoStandard, &d) || !may_arrange(p, d.dwFileAttributes)) {
                left_out++;
                continue;
            }
            files.push_back({p, kind_of(leaf_name(p)), static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32 | d.ftLastWriteTime.dwLowDateTime});
        }
        SuggestNews n{SuggestNews::FILES, id};
        n.files = files;
        n.left_out = left_out;
        post(hwnd, std::move(n));
    }
    ask_about_all(task == Task::SORT ? folders_in(base) : std::vector<std::wstring>());
}

void Round::ask_about_all(const std::vector<std::wstring> &there) {
    // Few enough for it to keep in mind
    const std::vector<std::wstring> known(there.begin(), there.begin() + static_cast<ptrdiff_t>(std::min<size_t>(there.size(), 60)));
    std::vector<std::wstring> used = is_blank(wish) ? std::vector<std::wstring>() : known, fresh;
    SuggestNews done{SuggestNews::DONE, id};
    for (size_t at = 0, n; done.message.empty() && (n = task_batch(task, files, at)) > 0; at += n) {
        std::string answer;
        std::vector<std::wstring> got;
        if (!ask(task_request(task, files, at, n, used, wish), answer, done.message)) {
            if (cancelled(cancel)) return;
            break;
        }
        if (!read_task_answer(answer, n, got)) got.assign(n, L"");         // nothing for these
        SuggestNews some{SuggestNews::SOME, id};
        some.first = at;
        for (size_t i = 0; i < n; ++i) {
            const TaskFile &f = files[at + i];
            Suggestion s = task == Task::RENAME ? check_new_name(f, got[i], wish) : check_folder(got[i], there, wish);
            if (task == Task::SORT && !s.target.empty()) {
                // The same folder is spelled as it was the first time.
                const auto same = std::find_if(used.begin(), used.end(), [&](const std::wstring &u) { return same_text(u, s.target); });
                if (same != used.end()) s.target = *same;
                else used.push_back(s.target);
                if (s.note == k_new_folder && std::find(fresh.begin(), fresh.end(), s.target) == fresh.end()) fresh.push_back(s.target);
            }
            const std::wstring to = task_target(task, f, s.target, base);
            if (!same_text(to, f.path) && GetFileAttributesW(long_path(to).c_str()) != INVALID_FILE_ATTRIBUTES) {
                s.note += (s.note.empty() ? L"" : L"; ") + std::wstring(L"This name is taken, so it gets a number");
            }
            some.some.push_back(std::move(s));
        }
        post(hwnd, std::move(some));
    }
    if (done.message.empty() && task == Task::SORT && is_blank(wish) && !known.empty() && !fresh.empty()) {
        std::string answer;
        std::vector<std::wstring> same;
        std::wstring ignored;                  // the new folders are a good answer, too
        if (ask(match_request(fresh, known), answer, ignored) && read_match_answer(answer, fresh, known, same)) {
            for (size_t i = 0; i < fresh.size(); ++i) if (!same[i].empty()) done.matched.push_back({fresh[i], same[i]});
        }
        if (cancelled(cancel)) return;
    }
    post(hwnd, std::move(done));
}

// ---- The list --------------------------------------------------------------

static bool changes(const Sheet &s, const Row &r) {
    const TaskFile &f = s.files[r.file];
    return task_target(s.task, f, r.s.target, s.base) != f.path;
}
static size_t ticked(const Sheet &s) {
    return static_cast<size_t>(std::count_if(s.rows.begin(), s.rows.end(), [&](const Row &r) { return r.s.tick && changes(s, r); }));
}

static std::wstring files_text(size_t n) { return with_commas(n) + (n == 1 ? L" File" : L" Files"); }

// Beside the button below the list, or in its place while there is none
static void say(Sheet &s, const std::wstring &text) {
    const bool below = !s.rows.empty() || !s.ready;
    if (!below && get_text(s.intro) != text) set_text(s.intro, text);
    if (get_text(s.says) != (below ? text : std::wstring())) set_text(s.says, below ? text : std::wstring());
}

static const wchar_t *intro_text(const Sheet &s) {
    return s.ready ? L"You will see the suggestions here first. Nothing changes until you say so."
        : L"The language model is not here yet. It is a separate download, because it is large.\n\n"
          L"Put these two things into one folder:\n\n"
          L"1.  Everything in the zip file whose name ends in bin-win-vulkan-x64.zip, from github.com/ggml-org/llama.cpp/releases\n\n"
          L"2.  The file Qwen3.5-4B-Q4_K_M.gguf, from huggingface.co (3 GB)\n\n"
          L"Then choose that folder:";
}

static void put_text(HWND h, const std::wstring &text) { if (get_text(h) != text) set_text(h, text); }

static void update(Sheet &s) {
    const SuggestTarget t = suggest_target(app.pane());
    put_text(s.target, t.text);
    for (HWND h : {s.names, s.folders}) {
        EnableWindow(h, t.usable && !s.applying);
        ShowWindow(h, s.ready ? SW_SHOWNA : SW_HIDE);
    }
    ShowWindow(s.set_up, s.ready ? SW_HIDE : SW_SHOWNA);
    const bool rows = !s.rows.empty(), react = rows && !s.busy && !s.applying;
    ShowWindow(s.intro, rows ? SW_HIDE : SW_SHOWNA);
    if (!s.ready) put_text(s.intro, intro_text(s));
    ShowWindow(s.list, rows ? SW_SHOWNA : SW_HIDE);
    for (HWND h : {s.react, s.wish, s.ask}) ShowWindow(h, react ? SW_SHOWNA : SW_HIDE);
    const size_t n = ticked(s);
    put_text(s.apply, (s.task == Task::RENAME ? L"&Rename " : L"&Move ") + files_text(n));
    EnableWindow(s.apply, n > 0 && react);
    ShowWindow(s.apply, rows ? SW_SHOWNA : SW_HIDE);
    if (s.busy || s.applying) return;

    std::wstring text = !s.trouble.empty() ? s.trouble : rows ? L"Untick anything you don't want." : !s.news.empty() || !s.ready ? s.news : intro_text(s);
    const size_t flagged = static_cast<size_t>(std::count_if(s.rows.begin(), s.rows.end(), [&](const Row &r) { return !r.s.tick && !r.edited && changes(s, r); }));
    if (flagged && s.trouble.empty()) text += flagged == 1 ? std::wstring(L" The first one needs a look.") : L" The first " + with_commas(flagged) + L" need a look.";
    say(s, text);
}

static void show_row(Sheet &s, int i) {
    const Row &r = s.rows[static_cast<size_t>(i)];
    const std::wstring name = leaf_name(s.files[r.file].path);
    const std::wstring &shown = r.s.target.empty() ? std::wstring(L"\u2013") : r.s.target;
    ListView_SetItemText(s.list, i, 0, const_cast<wchar_t *>(shown.c_str()));
    ListView_SetItemText(s.list, i, 1, const_cast<wchar_t *>(name.c_str()));
    ListView_SetItemText(s.list, i, 2, const_cast<wchar_t *>(r.s.note.c_str()));
    ListView_SetCheckState(s.list, i, r.s.tick);
}

static void show_rows(Sheet &s, size_t from) {
    s.filling = true;
    SendMessageW(s.list, WM_SETREDRAW, FALSE, 0);
    if (from == 0) ListView_DeleteAllItems(s.list);
    for (size_t i = from; i < s.rows.size(); ++i) {
        LVITEMW it = {};
        it.mask = LVIF_TEXT;
        it.iItem = static_cast<int>(i);
        it.pszText = const_cast<wchar_t *>(L"");
        ListView_InsertItem(s.list, &it);
        show_row(s, static_cast<int>(i));
    }
    SendMessageW(s.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(s.list, nullptr, TRUE);
    s.filling = false;
}

// Those that need a look first; when sorting, by folder.
static void order_rows(Sheet &s) {
    auto place = [&](const Row &r) { return !changes(s, r) ? 2 : r.s.tick || r.edited ? 1 : 0; };
    std::stable_sort(s.rows.begin(), s.rows.end(), [&](const Row &a, const Row &b) {
        const int x = place(a), y = place(b);
        if (x != y) return x < y;
        if (s.task == Task::SORT) {
            const int c = CompareStringOrdinal(a.s.target.c_str(), -1, b.s.target.c_str(), -1, TRUE);
            if (c != CSTR_EQUAL) return c == CSTR_LESS_THAN;
        }
        return a.file < b.file;
    });
}

static void drop_rows(Sheet &s) {
    if (s.cancel) s.cancel->store(true);
    s.id = ++g_last_id;
    s.busy = false;
    s.trouble.clear();
    s.news.clear();
    s.rows.clear();
    s.files.clear();
    s.left_out = 0;
    ListView_DeleteAllItems(s.list);
    ShowWindow(s.undo, SW_HIDE);
}

static void layout(Sheet &s);

static void ask_model(Sheet &s) {
    if (s.applying || !s.ready || !suggest_target(app.pane()).usable) return;
    const std::vector<std::wstring> paths = suggest_paths(app.pane());
    drop_rows(s);
    s.pane = app.active;
    s.all = ListView_GetSelectedCount(app.pane().list) == 0;
    s.base = s.task == Task::SORT && !paths.empty() ? parent_path(paths[0]) : std::wstring();
    if (s.task == Task::SORT && !std::all_of(paths.begin(), paths.end(), [&](const std::wstring &f) { return same_text(parent_path(f), s.base); })) {
        s.trouble = L"To sort files into folders, select files that are in the same folder now.";
        update(s);
        return;
    }
    s.cancel = make_cancel();
    s.busy = true;
    layout(s);
    ini_set(L"model", L"on", L"1");            // used once, it is in the right-click menu, too
    Round r = {app.hwnd, s.id, s.cancel, model_files(), s.task, s.base, get_text(s.wish), paths, {}};
    update(s);
    say(s, L"Thinking...");
    SetTimer(app.hwnd, IDT_MODEL, 30000, nullptr);
    run_in_background([r = std::move(r)]() mutable { r.run(); });
}

void suggest_on_news(LPARAM lp) {
    auto n = take_result<SuggestNews>(lp);
    Sheet &s = g_sheet;
    if (!s.hwnd || n->id != s.id) return;
    switch (n->what) {
        case SuggestNews::LOADING:
            say(s, L"Getting ready. This can take half a minute the first time...");
            break;
        case SuggestNews::FILES:
            s.files = std::move(n->files);
            s.left_out = n->left_out;
            break;
        case SuggestNews::SOME: {
            const size_t from = s.rows.size();
            for (size_t i = 0; i < n->some.size(); ++i) s.rows.push_back({n->first + i, std::move(n->some[i])});
            show_rows(s, from);
            say(s, L"Thinking... " + with_commas(s.rows.size()) + L" of " + with_commas(s.files.size()) + L" files");
            break;
        }
        case SuggestNews::DONE:
            s.busy = false;
            s.trouble = n->message;
            if (s.trouble.empty() && s.rows.empty()) s.trouble = L"There was nothing to work on: hidden and system files are left out.";
            for (Row &r : s.rows) for (const Matched &m : n->matched) {
                if (r.edited || r.s.target != m.from) continue;
                r.s.target = m.to;
                r.s.note = L"Suggested as \u201C" + m.from + L"\u201D";
                break;
            }
            order_rows(s);
            show_rows(s, 0);
            break;
    }
    update(s);
}

// ---- Setting up ------------------------------------------------------------

static std::wstring model_folder() {
    const std::wstring f = ini_text(L"model", L"folder", L"");
    return f.empty() ? join_path(parent_path(app.ini_path), L"model") : f;
}

ModelFiles model_files() {
    ModelFiles m = find_model(model_folder());
    m.log = join_path(parent_path(app.ini_path), L"model.log");
    return m;
}

bool model_is_on() { return ini_text(L"model", L"on", L"0") == L"1"; }

static void set_up(Sheet &s) {
    std::wstring folder;
    if (!pick_folder(L"Folder with llama-server.exe and a .gguf File", folder)) return;
    const ModelFiles m = find_model(folder);
    if (m.complete()) ini_set(L"model", L"folder", folder);
    s.ready = m.complete();
    s.trouble = s.ready ? L"Ready." : (m.program.empty() ? L"There is no llama-server.exe in " : L"There is no file ending in .gguf in ") + folder;
    update(s);
}

// It ends soon after the window is closed, or if nobody has asked anything for a while.
void model_on_timer() { if (g_model.stop_if_idle(g_sheet.hwnd ? k_idle : 0)) KillTimer(app.hwnd, IDT_MODEL); }

// ---- The window ------------------------------------------------------------

static int button_width(HWND h, const wchar_t *text) {
    HDC hdc = GetDC(h);
    HGDIOBJ old = SelectObject(hdc, app.font_ui);
    SIZE z = {};
    GetTextExtentPoint32W(hdc, text, lstrlenW(text), &z);
    SelectObject(hdc, old);
    ReleaseDC(h, hdc);
    return z.cx + scale(32);
}

static void layout(Sheet &s) {
    RECT rc;
    GetClientRect(s.hwnd, &rc);
    const int m = scale(16), h = scale(28), gap = scale(8), big = scale(44), wide = scale(220);
    const int close = scale(90), undo = scale(90), apply = button_width(s.apply, L"Rename 300 Files"), again = button_width(s.ask, L"Try Again");
    HDWP d = BeginDeferWindowPos(16);
    auto put = [&](HWND w, int x, int y, int cx, int cy) { if (d) d = DeferWindowPos(d, w, nullptr, x, y, std::max(cx, 0), std::max(cy, 0), SWP_NOZORDER | SWP_NOACTIVATE); };
    int y = m;
    put(s.target, m, y, rc.right - 2 * m, scale(20));
    y += scale(20) + gap;
    put(s.names, m, y, wide, big);
    put(s.folders, m + wide + gap, y, wide, big);
    y += big + m;
    const int bottom = rc.bottom - m - h, line = bottom - m - h, label = button_width(s.react, L"Not what you wanted? Tell it:") - scale(24);
    put(s.list, 0, y, rc.right, line - m - y);
    // When it is about setting up, the buttons are not there.
    const int from = s.ready ? y : m + scale(20) + m, lines = s.ready ? scale(24) : scale(210);
    put(s.intro, m, from, std::min(static_cast<int>(rc.right) - 2 * m, scale(700)), lines);
    put(s.set_up, m, from + lines + gap, scale(160), h);
    put(s.react, m, line + scale(5), label, h - scale(5));
    put(s.wish, m + label, line, rc.right - 2 * m - label - gap - again, h);
    put(s.ask, rc.right - m - again, line, again, h);
    int x = rc.right - m - close;
    put(s.close, x, bottom, close, h);
    put(s.apply, x -= gap + apply, bottom, apply, h);
    put(s.undo, rc.right - m - close - gap - undo, bottom, undo, h);           // never at the same time
    put(s.says, m, bottom + scale(5), x - gap - m, h);
    if (d) EndDeferWindowPos(d);
    // The last column takes what is left.
    const int used = ListView_GetColumnWidth(s.list, 0) + ListView_GetColumnWidth(s.list, 1);
    ListView_SetColumnWidth(s.list, 2, std::max(static_cast<int>(rc.right) - used - GetSystemMetrics(SM_CXVSCROLL), scale(120)));
}

void suggest_restyle() {
    Sheet &s = g_sheet;
    if (!s.hwnd) return;
    theme_apply_top_level(s.hwnd);
    for (HWND h : {s.names, s.folders, s.target, s.react, s.wish, s.ask, s.set_up, s.list, s.intro, s.says, s.undo, s.apply, s.close}) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(app.font_ui), TRUE);
        theme_apply_control(h);
    }
    layout(s);
    RedrawWindow(s.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static void apply(Sheet &s) {
    FileOp op;
    op.kind = OpKind::ARRANGE;
    op.pane = s.pane;
    for (const Row &r : s.rows) {
        if (!r.s.tick || !changes(s, r)) continue;
        const TaskFile &f = s.files[r.file];
        op.moves.push_back({Change::MOVED, f.path, task_target(s.task, f, r.s.target, s.base)});
    }
    if (s.busy || s.applying || op.moves.empty()) return;
    s.applying = true;
    update(s);
    say(s, s.task == Task::RENAME ? L"Renaming..." : L"Moving...");
    start_op(std::move(op));
}

bool suggest_on_op(OpKind kind, bool ok, const std::wstring &text) {
    Sheet &s = g_sheet;
    if (!s.hwnd) return false;
    bool ours = false;
    if (kind == OpKind::ARRANGE && std::exchange(s.applying, false)) {
        const std::wstring done = (s.task == Task::RENAME ? L"Done: renamed " : L"Done: moved ") + with_commas(ticked(s)) + (ticked(s) == 1 ? L" file." : L" files.");
        ours = true;
        if (ok) drop_rows(s);                  // else they can try again
        (ok ? s.news : s.trouble) = ok ? done : text;
        ShowWindow(s.undo, ok ? SW_SHOWNA : SW_HIDE);
    } else {
        // Undo would now be about something else.
        ours = kind == OpKind::UNDO && IsWindowVisible(s.undo);
        ShowWindow(s.undo, SW_HIDE);
        if (s.rows.empty() && !s.busy) s.news = ours ? ok ? L"Undone. The files are as they were." : text : std::wstring();
    }
    update(s);
    return ours && s.all;
}

void suggest_on_selection() { if (g_sheet.hwnd) update(g_sheet); }

static void set_columns(Sheet &s) {
    const bool names = s.task == Task::RENAME;
    const struct { const wchar_t *title; int w; } cols[] = {{names ? L"New Name" : L"Folder", names ? 360 : 220}, {names ? L"Now" : L"File", names ? 340 : 420}, {L"Remarks", 200}};
    for (int i = 0; i < 3; ++i) {
        LVCOLUMNW c = {};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = const_cast<wchar_t *>(cols[i].title);
        c.cx = scale(cols[i].w);
        if (!ListView_SetColumn(s.list, i, &c)) ListView_InsertColumn(s.list, i, &c);
    }
    theme_set_placeholder(s.wish, names ? L"for example: all lower case" : L"for example: by year");
    InvalidateRect(s.wish, nullptr, TRUE);
}

static void start_task(Sheet &s, Task task) {
    if (s.applying || !s.ready) return;
    drop_rows(s);
    set_text(s.wish, L"");                     // a fresh start; Try Again keeps it
    s.task = task;
    set_columns(s);
    ask_model(s);
}

static void tick(Sheet &s, int i, bool on) {
    Row &r = s.rows[static_cast<size_t>(i)];
    if (on && !changes(s, r)) {                // nothing to do there
        s.filling = true;
        ListView_SetCheckState(s.list, i, FALSE);
        s.filling = false;
        return;
    }
    r.s.tick = on;
    update(s);
}

// Of all selected rows when sorting: the usual wish is to call one folder something else.
static void on_edited(Sheet &s, int row, std::wstring text) {
    while (!text.empty() && (text.back() == L' ' || text.back() == L'.')) text.pop_back();
    text.erase(0, std::min(text.find_first_not_of(L' '), text.size()));
    if (const std::wstring problem = name_problem(text); !problem.empty()) {
        MessageBeep(MB_ICONWARNING);
        say(s, problem + L".");
        return;
    }
    s.filling = true;
    for (int i = 0; i < static_cast<int>(s.rows.size()); ++i) {
        if (i != row && (s.task == Task::RENAME || !(ListView_GetItemState(s.list, i, LVIS_SELECTED) & LVIS_SELECTED))) continue;
        Row &r = s.rows[static_cast<size_t>(i)];
        r.s.target = text;
        r.s.note = L"Changed by you";
        r.edited = true;
        r.s.tick = changes(s, r);
        show_row(s, i);
    }
    s.filling = false;
    update(s);
}

static LRESULT on_list(Sheet &s, NMHDR *hdr) {
    switch (hdr->code) {
        case LVN_ITEMCHANGED: {
            const auto *c = reinterpret_cast<const NMLISTVIEW *>(hdr);
            if (!s.filling && (c->uChanged & LVIF_STATE) && ((c->uOldState ^ c->uNewState) & LVIS_STATEIMAGEMASK) &&
                c->iItem >= 0 && static_cast<size_t>(c->iItem) < s.rows.size()) tick(s, c->iItem, (c->uNewState & LVIS_STATEIMAGEMASK) >> 12 == 2);
            return 0;
        }
        case LVN_BEGINLABELEDITW:
            return s.busy;                     // the rows are about to be put in order
        case LVN_ENDLABELEDITW: {
            const auto *e = reinterpret_cast<const NMLVDISPINFOW *>(hdr);
            if (e->item.pszText && static_cast<size_t>(e->item.iItem) < s.rows.size()) on_edited(s, e->item.iItem, e->item.pszText);
            return FALSE;                      // shown already, if it was accepted
        }
        case LVN_KEYDOWN: {
            const WORD key = reinterpret_cast<const NMLVKEYDOWN *>(hdr)->wVKey;
            const int row = ListView_GetNextItem(s.list, -1, LVNI_FOCUSED);
            if (key == VK_F2 && row >= 0) ListView_EditLabel(s.list, row);
            if (key == 'A' && GetKeyState(VK_CONTROL) < 0) ListView_SetItemState(s.list, -1, LVIS_SELECTED, LVIS_SELECTED);
            return 0;
        }
    }
    return 0;
}

static LRESULT CALLBACK sheet_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Sheet &s = g_sheet;
    switch (msg) {
        case WM_SIZE:
            if (s.list) layout(s);
            return 0;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO *>(lp)->ptMinTrackSize = {scale(700), scale(440)};
            return 0;
        case WM_DPICHANGED: {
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
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            return theme_ctl_color(msg, reinterpret_cast<HDC>(wp), false);
        case WM_SETFOCUS:
            SetFocus(s.rows.empty() ? s.names : s.list);
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDOK: {                   // Enter
                    const HWND f = GetFocus();
                    if (f == s.wish && !s.busy) ask_model(s);
                    else if (f == s.ask || f == s.apply || f == s.close || f == s.undo || f == s.names || f == s.folders || f == s.set_up) SendMessageW(f, BM_CLICK, 0, 0);
                    return 0;
                }
                case IDC_NAMES: start_task(s, Task::RENAME); return 0;
                case IDC_FOLDERS: start_task(s, Task::SORT); return 0;
                case IDC_SET_UP: set_up(s); return 0;
                case IDC_ASK: ask_model(s); return 0;
                case IDC_UNDO: SendMessageW(app.hwnd, WM_COMMAND, IDM_UNDO, 0); return 0;
                case IDC_APPLY: apply(s); return 0;
                case IDCANCEL: DestroyWindow(hwnd); return 0;
            }
            return 0;
        case WM_NOTIFY:
            if (auto *hdr = reinterpret_cast<NMHDR *>(lp); hdr->hwndFrom == s.list) return on_list(s, hdr);
            break;
        case WM_DESTROY:
            if (s.cancel) s.cancel->store(true);
            s = {};
            SetTimer(app.hwnd, IDT_MODEL, 3000, nullptr);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool suggest_message(MSG &m) {
    const HWND top = g_sheet.hwnd;
    if (!top || (m.hwnd != top && !IsChild(top, m.hwnd))) return false;
    // While a suggestion is being edited, Enter and Esc belong to that box.
    if (m.message == WM_KEYDOWN && m.wParam == 'Z' && GetKeyState(VK_CONTROL) < 0 && IsWindowVisible(g_sheet.undo) && get_text(g_sheet.wish).empty()) {
        SendMessageW(app.hwnd, WM_COMMAND, IDM_UNDO, 0);
        return true;
    }
    if (!ListView_GetEditControl(g_sheet.list) && IsDialogMessageW(top, &m)) return true;
    TranslateMessage(&m);
    DispatchMessageW(&m);
    return true;
}

static void open_sheet(Sheet &s) {
    static const ATOM cls = [] {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = sheet_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"DeepDriveSuggest";
        return RegisterClassExW(&wc);
    }();
    RECT w;
    GetWindowRect(app.hwnd, &w);
    const int cx = std::min<int>(scale(980), w.right - w.left), cy = std::min<int>(scale(640), w.bottom - w.top);
    s.hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, MAKEINTATOM(cls), L"Assistant - Deep Drive",
                             WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_CLIPCHILDREN,
                             (w.left + w.right - cx) / 2, (w.top + w.bottom - cy) / 2, cx, cy, app.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    auto make = [&](const wchar_t *c, const wchar_t *text, DWORD style, DWORD ex, int id) {
        return CreateWindowExW(ex, c, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, s.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                               GetModuleHandleW(nullptr), nullptr);
    };
    s.target = make(L"STATIC", L"", SS_NOPREFIX | SS_PATHELLIPSIS, 0, IDC_FILES);
    s.names = make(L"BUTTON", L"Suggest Better &Names", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_NAMES);
    s.folders = make(L"BUTTON", L"Sort into &Folders", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_FOLDERS);
    s.intro = make(L"STATIC", L"", SS_NOPREFIX, 0, IDC_INTRO);
    s.set_up = make(L"BUTTON", L"&Choose Folder...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_SET_UP);
    s.list = make(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_EDITLABELS | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER, 0, IDC_ROWS);
    s.react = make(L"STATIC", L"Not what you wanted? Tell it:", SS_NOPREFIX, 0, IDC_REACT);
    s.wish = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_WISH);
    s.ask = make(L"BUTTON", L"&Try Again", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_ASK);
    s.says = make(L"STATIC", L"", SS_NOPREFIX, 0, IDC_SAYS);
    s.undo = make(L"BUTTON", L"&Undo", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_UNDO);
    s.apply = make(L"BUTTON", L"", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_APPLY);
    s.close = make(L"BUTTON", L"Close", WS_TABSTOP | BS_PUSHBUTTON, 0, IDCANCEL);
    ShowWindow(s.undo, SW_HIDE);
    SendMessageW(s.wish, EM_SETLIMITTEXT, 300, 0);
    ListView_SetExtendedListViewStyle(s.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_CHECKBOXES);
    s.ready = model_files().complete();
    set_columns(s);
    suggest_restyle();
    update(s);
    ShowWindow(s.hwnd, IsWindowVisible(app.hwnd) && GetForegroundWindow() != app.hwnd ? SW_SHOWNOACTIVATE : SW_SHOW);
    SetFocus(s.names);
}

void suggest_open() {
    if (!g_sheet.hwnd) open_sheet(g_sheet);
    else SetForegroundWindow(g_sheet.hwnd);
}

void suggest_start(bool sort) {
    suggest_open();
    start_task(g_sheet, sort ? Task::SORT : Task::RENAME);
}
