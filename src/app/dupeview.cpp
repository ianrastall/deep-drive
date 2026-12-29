// The tabs that look for duplicates: choosing what to compare, showing how far it is,
// and moving copies to the Recycle Bin. A scan can take hours, so such a tab goes on
// while others are on screen, and never turns into anything else: folders and searches
// opened from it get a tab of their own.
#include "app.h"
#include "duplicates.h"
#include "paths.h"
#include "text.h"

#include <algorithm>

struct DupeTab {
    enum Stage { LOOKING, ASKING, COMPARING, RECYCLING, READY } stage = LOOKING;
    SearchRequest rq;                          // where to look in the index
    bool          in_results = false;          // among what a search found, not in a folder
    std::wstring  where;                       // for people
    uint64_t      id = 0;                      // of the work under way; older answers are dropped
    Cancel        cancel;
    DupeProgress  progress;
    std::shared_ptr<const Candidates> known;   // while ASKING; null if the folder is not indexed
    DuplicatesPtr found;
    std::wstring  message;                     // instead of what was found
};

// From a background thread
struct DupeNews {
    enum What { CANDIDATES, PROGRESS, FOUND, RECYCLED, CHECKED } what;
    uint64_t id;
    SearchOutcome outcome = {};
    std::shared_ptr<const Candidates> known = nullptr;
    DupeProgress progress = {};
    DupeScan scan = {};
    DuplicatesPtr found = nullptr;             // RECYCLED: even if its tab was closed
    RecycleOutcome recycled = {};
    size_t refused = 0;
    std::shared_ptr<const DupeCheck> checked = nullptr;
};

static uint64_t g_last_id;
static const uint64_t k_running = 1ull << 63;  // tells recycling in App::running from FileOp

static void post(HWND hwnd, DupeNews news) { post_result(hwnd, WM_APP_DUPES, 0, std::make_unique<DupeNews>(std::move(news))); }

static bool on_screen(const Pane &p, const DupeTab &d) { return p.dupe.get() == &d; }

template <class Fn> static void for_each_tab(Fn fn) {
    for (Pane &p : app.panes) {
        if (p.dupe) fn(p, *p.dupe);
        for (TabState &t : p.tabs) if (t.dupe) fn(p, *t.dupe);
    }
}

// ---- What the tab says -----------------------------------------------------

static int percent(const DupeProgress &g) { return g.total ? static_cast<int>(static_cast<double>(g.done) * 100 / static_cast<double>(g.total)) : 0; }

std::wstring dupes_title(const DupeTab &d) {
    const bool counting = d.stage == DupeTab::COMPARING && d.progress.total;
    return L"Duplicates: " + d.where + (counting ? L" (" + std::to_wstring(percent(d.progress)) + L"%)" : L"");
}

static std::wstring info(const DupeTab &d) {
    const DupeProgress &g = d.progress;
    const std::wstring done = with_commas(g.done), total = with_commas(g.total);
    switch (d.stage) {
        case DupeTab::LOOKING:
        case DupeTab::ASKING: return L"Looking in the index for files of the same size...  (Esc stops)";
        case DupeTab::RECYCLING: return L"Moving to the Recycle Bin: " + done + L" of " + total + L"...  (Esc stops)";
        case DupeTab::COMPARING:
            if (g.stage == DupeProgress::SAMPLING) return L"Comparing the start and end of files: " + done + L" of " + total + L"...  (Esc stops)";
            if (g.stage == DupeProgress::HASHING) {
                return L"Comparing whole files: " + size_text(g.done) + L" of " + size_text(g.total) + L". Groups found so far: " +
                       with_commas(g.groups) + L"...  (Esc stops, and shows those)";
            }
            return d.known || !g.done ? std::wstring(L"Getting ready to compare...  (Esc stops)")
                                      : L"Listing files: " + done + L" so far...  (Esc stops)";
        case DupeTab::READY: break;
    }
    return !d.message.empty() ? d.message : d.found ? d.found->summary() : std::wstring();
}

static ListingPtr rows_of(const Pane &p) { return p.dupe->found ? p.dupe->found->listing(p.order) : nullptr; }

static void show(Pane &p, bool new_rows) {
    if (new_rows) pane_replace_rows(p, rows_of(p));
    set_text(p.lbl_info, info(*p.dupe));
    tabs_update(p);
    update_bars();
}

// ---- Looking ---------------------------------------------------------------

static void look(Pane &p) {
    DupeTab &d = *p.dupe;
    d.stage = DupeTab::LOOKING;
    d.id = ++g_last_id;
    d.cancel = make_cancel();
    d.known.reset();
    d.message.clear();
    show(p, false);
    run_in_background([hwnd = app.hwnd, id = d.id, cancel = d.cancel, index = app.catalog.set(), rq = d.rq] {
        auto known = std::make_shared<Candidates>();
        SearchOutcome o = find_candidates(index, rq, cancel, *known);
        if (cancelled(cancel)) return;
        DupeNews n{DupeNews::CANDIDATES, id};
        n.outcome = std::move(o);
        n.known = std::move(known);
        post(hwnd, std::move(n));
    });
}

static void compare(Pane &p, uint64_t min_size) {
    DupeTab &d = *p.dupe;
    d.stage = DupeTab::COMPARING;
    d.progress = {};
    d.found.reset();
    DupeSource from;
    from.known = std::move(d.known);
    from.folder = d.rq.inside;
    from.min_size = min_size;
    show(p, true);
    run_in_background([hwnd = app.hwnd, id = d.id, cancel = d.cancel, from = std::move(from)]() mutable {
        DupeNews n{DupeNews::FOUND, id};
        n.scan = find_duplicates(std::move(from), cancel, [&](const DupeProgress &g) {
            DupeNews now{DupeNews::PROGRESS, id};
            now.progress = g;
            post(hwnd, std::move(now));
        });
        post(hwnd, std::move(n));
    });
}

static void finish(Pane &p, const std::wstring &message) {
    p.dupe->stage = DupeTab::READY;
    p.dupe->message = message;
    p.dupe->known.reset();
    show(p, false);
}

// Lets the user leave out small files, which are most of the work and little of the space.
// Returns false if they changed their mind.
static bool ask_size(const Candidates *known, const std::wstring &where, uint64_t &min_size) {
    static uint64_t last = 1 << 20;
    static const struct { uint64_t size; const wchar_t *text; } k_sizes[] = {
        {1, L"Files of any size"}, {1 << 20, L"1 MB or larger"}, {10 << 20, L"10 MB or larger"}, {100 << 20, L"100 MB or larger"}};
    std::wstring text[std::size(k_sizes)];
    std::vector<TASKDIALOG_BUTTON> choices;
    size_t before = SIZE_MAX;
    for (size_t i = 0; i < std::size(k_sizes); ++i) {
        text[i] = k_sizes[i].text;
        if (known) {
            const size_t n = known->count(k_sizes[i].size);
            if (n == 0 || n == before) continue;       // the same as a smaller size
            before = n;
            uint64_t bytes = 0;
            for (size_t k = 0; k < n; ++k) bytes += known->files[k].size;
            if (i == 0 && n <= 2000 && bytes <= 1ull << 30) {      // not worth a question
                min_size = 1;
                return true;
            }
            text[i] += L":  " + with_commas(n) + L" files, " + size_text(bytes);
        }
        choices.push_back({static_cast<int>(100 + i), text[i].c_str()});
    }
    int picked = choices.front().nButtonID;
    for (const TASKDIALOG_BUTTON &c : choices) if (k_sizes[c.nButtonID - 100].size <= last) picked = c.nButtonID;
    const std::wstring title = L"Find duplicates: " + where;
    TASKDIALOGCONFIG t = {};
    t.cbSize = sizeof(t);
    t.hwndParent = app.hwnd;
    t.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
    t.dwCommonButtons = TDCBF_OK_BUTTON | TDCBF_CANCEL_BUTTON;
    t.pszWindowTitle = L"Deep Drive";
    t.pszMainInstruction = title.c_str();
    t.pszContent = known ? L"These files have the same size as another one, so they may be copies. Which should be compared?"
                         : L"This folder is not in the index, so its files have to be listed first. Which should be compared?";
    t.pRadioButtons = choices.data();
    t.cRadioButtons = static_cast<UINT>(choices.size());
    t.nDefaultRadioButton = picked;
    t.pszFooter = L"This only reads the files. With many large ones it can take hours; you can go on working in other tabs.";
    int button = 0;
    if (FAILED(TaskDialogIndirect(&t, &button, &picked, nullptr)) || button != IDOK) return false;
    last = min_size = k_sizes[picked - 100].size;
    return true;
}

// Once nothing else is on screen that a question would get in the way of.
void dupes_on_timer() {
    KillTimer(app.hwnd, IDT_DUPES);
    for (Pane &p : app.panes) {
        if (!p.dupe || p.dupe->stage != DupeTab::ASKING) continue;
        GUITHREADINFO gui = {};
        gui.cbSize = sizeof(gui);
        GetGUIThreadInfo(GetCurrentThreadId(), &gui);
        if ((gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) || app.menu_open || GetCapture() ||
            IsIconic(app.hwnd) || !IsWindowEnabled(app.hwnd)) {
            SetTimer(app.hwnd, IDT_DUPES, 200, nullptr);
            return;
        }
        const uint64_t id = p.dupe->id;
        const std::shared_ptr<const Candidates> known = p.dupe->known;
        uint64_t min_size = 1;
        const bool go = ask_size(known.get(), p.dupe->where, min_size);
        // The window kept working meanwhile.
        if (!p.dupe || p.dupe->id != id || p.dupe->stage != DupeTab::ASKING) return;
        if (go) {
            compare(p, min_size);
        } else if (p.dupe->found) {
            finish(p, L"");                    // what was there before
        } else {
            const int at = p.tab;
            tab_close(p, at);
            if (at > 0) tab_select(p, at - 1); // where it was opened from
            if (p.dupe && p.tabs.size() == 1) finish(p, L"Nothing was compared. Press Ctrl+D to look again.");
        }
        return;
    }
}

static void on_candidates(Pane &p, DupeNews &n) {
    DupeTab &d = *p.dupe;
    if (n.outcome.damaged) {
        if (n.outcome.culprit) give_up_index(n.outcome.culprit);
        finish(p, L"A search index is damaged, so nothing was compared. Index the drive again.");
        return;
    }
    if (n.outcome.not_indexed && !d.in_results && !d.rq.inside.empty()) {
        d.known.reset();                       // it is listed from disk instead
    } else if (!n.outcome.message.empty()) {
        finish(p, n.outcome.message);
        return;
    } else if (n.known->files.empty()) {
        d.found.reset();
        show(p, true);
        finish(p, L"No duplicates: no two files here have the same size.");
        return;
    } else {
        d.known = std::move(n.known);
    }
    d.stage = DupeTab::ASKING;
    SetTimer(app.hwnd, IDT_DUPES, 10, nullptr);
}

void dupes_start(Pane &p, const std::wstring *folder) {
    if (p.dupe && !folder) {                   // look again
        if (p.dupe->stage == DupeTab::READY) look(p);
        return;
    }
    auto d = std::make_shared<DupeTab>();
    if (!folder && p.searching && p.rows && p.rows->kind == Listing::SEARCH) {
        d->rq = p.last_search;
        d->in_results = true;
        d->where = d->rq.text.empty() ? std::wstring(L"search results") : L"found by " + d->rq.text;
    } else {
        d->rq.inside = folder ? *folder : p.target;
        d->where = d->rq.inside.empty() ? std::wstring(L"This PC") : leaf_name(d->rq.inside);
    }
    TabState t;
    t.path = t.target = folder ? *folder : p.target;
    t.searching = true;
    t.order = {COL_SIZE, true};
    t.query.ignore_case = p.query.ignore_case;
    t.query.name_only = p.query.name_only;
    t.dupe = std::move(d);
    tab_add(p, std::move(t));
}

// ---- Tabs that come and go -------------------------------------------------

void dupes_entered(Pane &p) {
    DupeTab &d = *p.dupe;
    if (d.stage == DupeTab::LOOKING || d.stage == DupeTab::ASKING) look(p);
    else show(p, false);
    if (d.stage == DupeTab::READY) dupes_check(p);
}

ListingPtr dupes_rows(const Pane &p) { return rows_of(p); }

// The questions are asked only on screen, and until then it would keep an old index in use.
void dupes_left(TabState &t) {
    DupeTab &d = *t.dupe;
    if (d.stage != DupeTab::LOOKING && d.stage != DupeTab::ASKING) return;
    *d.cancel = true;
    d.id = 0;
    d.known.reset();
}

void dupes_closed(TabState &t) {               // recycling goes on
    if (t.dupe->cancel && t.dupe->stage != DupeTab::RECYCLING) *t.dupe->cancel = true;
}

bool dupes_can_stop(const Pane &p) { return p.dupe->stage != DupeTab::READY && p.dupe->stage != DupeTab::ASKING; }

void dupes_stop(Pane &p) {
    DupeTab &d = *p.dupe;
    if (!dupes_can_stop(p)) return;
    *d.cancel = true;                          // the others answer with what they have
    if (d.stage != DupeTab::LOOKING) return;
    d.id = 0;
    finish(p, d.found ? L"" : L"Stopped. Press Ctrl+D to look again.");
}

// ---- Keeping up with the disk ----------------------------------------------

void dupes_check(Pane &p) {
    const DupeTab &d = *p.dupe;
    if (d.stage != DupeTab::READY || !d.found) return;
    const std::shared_ptr<const DupeCheck> files = d.found->check();
    if (!files) return;
    run_in_background([hwnd = app.hwnd, id = d.id, files] {
        DupeNews n{DupeNews::CHECKED, id};
        n.checked = check_duplicates(*files, nullptr);
        post(hwnd, std::move(n));
    });
}

void dupes_on_changes(const std::vector<Change> &changes) {
    for_each_tab([&](Pane &p, DupeTab &d) {
        if (d.stage != DupeTab::READY || !d.found) return;
        const bool changed = d.found->follow(changes);
        if (!on_screen(p, d)) return;
        if (changed) show(p, true);
        dupes_check(p);
    });
}

// ---- Selecting and recycling -----------------------------------------------

bool dupes_can_select(const Pane &p) { return p.dupe && p.dupe->stage == DupeTab::READY && p.rows && p.rows->count() > 0; }

void dupes_select(Pane &p, bool newest) {
    if (!dupes_can_select(p)) return;
    const std::vector<uint32_t> rows = p.dupe->found->all_but_one(*p.rows, newest);
    pane_select_rows(p, rows);
    SetFocus(p.list);
    set_status(rows.empty() ? L"Nothing to select: all copies belong to Windows or a program, or have changed."
        : L"Selected all but the " + std::wstring(newest ? L"newest" : L"oldest") + L" file of each group. Del moves the selected files to the Recycle Bin.");
}

void dupes_recycle(Pane &p) {
    if (!dupes_can_select(p)) return;
    DupeTab &d = *p.dupe;
    const Duplicates::Choice c = d.found->choose(*p.rows, pane_selection(p, p.rows->count()));
    if (c.whole_groups) {
        MessageBoxW(app.hwnd, (L"One copy of each file has to stay, but every copy is selected in " + with_commas(c.whole_groups) +
            (c.whole_groups == 1 ? L" group" : L" groups") + L".\n\nLeave one file of each group unselected, or use "
            L"\"Select All but Newest\" in the Edit menu.\n\nTo delete every copy, go to its folder: Ctrl+Enter.").c_str(),
            L"Deep Drive", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (c.files == 0) {
        if (c.refused) set_status(L"Nothing was moved: these files belong to Windows or a program, or have changed since the scan.");
        return;
    }
    if (c.files > 50) {
        std::wstring q = L"Move " + with_commas(c.files) + L" files to the Recycle Bin?\n\nAt least one copy of each stays, and is checked "
                         L"again right before. Emptying the Recycle Bin then frees " + size_text(c.bytes) + L".";
        if (c.refused) q += L"\n\nLeft alone, because they belong to Windows or a program, or have changed: " + with_commas(c.refused) + L".";
        if (MessageBoxW(app.hwnd, q.c_str(), L"Deep Drive", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    }
    std::shared_ptr<const RecycleWork> work = &d == p.dupe.get() && d.stage == DupeTab::READY ? d.found->work() : nullptr;
    if (!work) {
        set_status(L"Nothing was moved, because the list has just changed. Please select the files again.");
        return;
    }
    d.stage = DupeTab::RECYCLING;
    d.id = ++g_last_id;
    d.cancel = make_cancel();
    d.progress = {DupeProgress::RECYCLING, 0, c.files, 0};
    app.running.insert(d.id | k_running);
    show(p, false);
    run_in_background([hwnd = app.hwnd, id = d.id, cancel = d.cancel, found = d.found, work = std::move(work), refused = c.refused]() mutable {
        DupeNews n{DupeNews::RECYCLED, id};
        n.recycled = recycle_duplicates(*work, cancel, [&](const DupeProgress &g) {
            DupeNews now{DupeNews::PROGRESS, id};
            now.progress = g;
            post(hwnd, std::move(now));
        });
        n.found = std::move(found);
        n.refused = refused;
        post(hwnd, std::move(n));
    });
}

static void on_recycled(DupeNews &n, Pane *p, DupeTab *d) {
    app.running.erase(n.id | k_running);
    std::wstring text = n.found->apply(n.recycled);
    if (n.refused) text += L" Not touched, because they belong to Windows or a program, or had changed: " + with_commas(n.refused) + L".";
    set_status(text);
    if (d) {
        d->stage = DupeTab::READY;
        if (on_screen(*p, *d)) show(*p, true);
        else tabs_update(*p);
    }
    app_remember_undo(n.recycled.changes);
    dupes_on_changes(n.recycled.changes);      // in the other tabs of this kind
    for (Pane &x : app.panes) if (!x.dupe) x.searching ? pane_recheck(x) : pane_refresh(x);
    update_bars();
    if (app.closing && app.running.empty()) DestroyWindow(app.hwnd);
}

void dupes_on_news(LPARAM lp) {
    auto n = take_result<DupeNews>(lp);
    Pane *pane = nullptr;
    DupeTab *tab = nullptr;
    for_each_tab([&](Pane &p, DupeTab &d) {
        if (d.id != n->id) return;
        pane = &p;
        tab = &d;
    });
    if (n->what == DupeNews::RECYCLED) {
        on_recycled(*n, pane, tab);
        return;
    }
    if (!tab) return;
    const bool here = on_screen(*pane, *tab);
    switch (n->what) {
        case DupeNews::CANDIDATES:
            if (here) on_candidates(*pane, *n);
            break;
        case DupeNews::PROGRESS:
            if (tab->stage != DupeTab::COMPARING && tab->stage != DupeTab::RECYCLING) break;
            tab->progress = n->progress;
            if (here) set_text(pane->lbl_info, info(*tab));
            tabs_update(*pane);
            break;
        case DupeNews::FOUND:
            tab->stage = DupeTab::READY;
            tab->found = std::move(n->scan.found);
            tab->message = std::move(n->scan.message);
            if (here) show(*pane, true);
            else tabs_update(*pane);
            if (tab->found && tab->found->groups()) {
                set_status(here ? L"\"Select All but Newest\" in the Edit menu picks the other copies, and Del moves what is selected to the Recycle Bin."
                                : dupes_title(*tab) + L"  -  finished. Groups found: " + with_commas(tab->found->groups()));
            } else if (!here) {
                set_status(dupes_title(*tab) + L"  -  finished. " + info(*tab));
            }
            break;
        case DupeNews::CHECKED:
            if (tab->stage == DupeTab::READY && tab->found && tab->found->apply(*n->checked) && here) show(*pane, true);
            break;
        case DupeNews::RECYCLED: break;
    }
}
