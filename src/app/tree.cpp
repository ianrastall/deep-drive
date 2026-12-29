#include "app.h"
#include "paths.h"
#include "text.h"

#include <algorithm>

struct Node {
    uint64_t     id;
    std::wstring path;
    bool         loaded = false, loading = false;
};
struct TreeResult {
    uint64_t id;
    std::vector<std::wstring> folders;         // in name order
};

static std::unordered_map<uint64_t, HTREEITEM> g_items;   // nodes still in the tree
static uint64_t g_next_id = 1;

static Node *node_of(HTREEITEM item) {
    TVITEMW it = {};
    it.mask = TVIF_PARAM;
    it.hItem = item;
    return item && SendMessageW(app.tree, TVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&it))
        ? reinterpret_cast<Node *>(it.lParam) : nullptr;
}

static HTREEITEM insert(HTREEITEM parent, HTREEITEM after, const std::wstring &path, const std::wstring &label, bool drive) {
    auto *n = new Node{g_next_id++, path};
    TVINSERTSTRUCTW ins = {};
    ins.hParent = parent;
    ins.hInsertAfter = after;
    ins.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_CHILDREN;
    ins.item.pszText = const_cast<wchar_t *>(label.c_str());
    ins.item.lParam = reinterpret_cast<LPARAM>(n);
    ins.item.iImage = ins.item.iSelectedImage = icon_for(label, FILE_ATTRIBUTE_DIRECTORY, drive);
    // Looking inside every folder just to decide on a button would be slow, so
    // each gets one, and loses it if it turns out to have no subfolders.
    ins.item.cChildren = 1;
    auto item = reinterpret_cast<HTREEITEM>(SendMessageW(app.tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins)));
    if (item) g_items[n->id] = item;
    else delete n;
    return item;
}

// Keeps drives that are still there, with whatever is open below them.
void tree_set_drives(const std::vector<DriveInfo> &drives) {
    bool was = std::exchange(app.syncing, true);
    std::vector<std::wstring> have;
    for (HTREEITEM i = TreeView_GetRoot(app.tree); i;) {
        HTREEITEM next = TreeView_GetNextSibling(app.tree, i);
        Node *n = node_of(i);
        bool keep = n && std::any_of(drives.begin(), drives.end(), [&](const DriveInfo &d) { return d.root == n->path; });
        if (keep) have.push_back(n->path);
        else TreeView_DeleteItem(app.tree, i);
        i = next;
    }
    HTREEITEM after = TVI_FIRST;
    for (const DriveInfo &d : drives) {
        if (std::find(have.begin(), have.end(), d.root) == have.end()) {
            after = insert(TVI_ROOT, after, d.root, d.label, true);
            continue;
        }
        for (HTREEITEM i = TreeView_GetRoot(app.tree); i; i = TreeView_GetNextSibling(app.tree, i)) {
            Node *n = node_of(i);
            if (n && n->path == d.root) after = i;
        }
    }
    app.syncing = was;
}

void tree_on_result(LPARAM lp) {
    auto r = take_result<TreeResult>(lp);
    auto it = g_items.find(r->id);
    if (it == g_items.end()) return;
    HTREEITEM item = it->second;
    Node *n = node_of(item);
    if (!n) return;
    n->loading = false;
    n->loaded = true;
    SendMessageW(app.tree, WM_SETREDRAW, FALSE, 0);
    const std::wstring path = n->path;
    for (const std::wstring &f : r->folders) insert(item, TVI_LAST, join_path(path, f), f, false);
    if (r->folders.empty()) {
        TVITEMW t = {};
        t.mask = TVIF_CHILDREN;
        t.hItem = item;
        SendMessageW(app.tree, TVM_SETITEMW, 0, reinterpret_cast<LPARAM>(&t));
    } else {
        TreeView_Expand(app.tree, item, TVE_EXPAND);
    }
    SendMessageW(app.tree, WM_SETREDRAW, TRUE, 0);
}

static void load(Node *n) {
    n->loading = true;
    run_in_background([hwnd = app.hwnd, id = n->id, path = n->path] {
        auto r = std::make_unique<TreeResult>();
        r->id = id;
        FolderData d;
        if (read_folder(path, nullptr, d) == 0) {
            std::vector<const FolderRow *> rows;
            for (const FolderRow &x : d.rows) if (x.folder()) rows.push_back(&x);
            std::sort(rows.begin(), rows.end(), [](auto *a, auto *b) { return a->name_rank < b->name_rank; });
            for (const FolderRow *x : rows) r->folders.emplace_back(d.name(*x));
        }
        post_result(hwnd, WM_APP_TREE_RESULT, 0, std::move(r));
    });
}

HTREEITEM tree_hit(POINT client, std::wstring &path) {
    TVHITTESTINFO hit = {};
    hit.pt = client;
    HTREEITEM item = TreeView_HitTest(app.tree, &hit);
    Node *n = item && !(hit.flags & (TVHT_ABOVE | TVHT_BELOW | TVHT_NOWHERE)) ? node_of(item) : nullptr;
    if (!n) return nullptr;
    path = n->path;
    return item;
}

LRESULT tree_on_notify(NMHDR *hdr) {
    auto *t = reinterpret_cast<NMTREEVIEWW *>(hdr);
    switch (hdr->code) {
        case TVN_ITEMEXPANDINGW: {
            auto *n = reinterpret_cast<Node *>(t->itemNew.lParam);
            if (!(t->action & TVE_EXPAND) || !n || n->loaded) return FALSE;
            if (!n->loading) load(n);
            return TRUE;                       // opens when the folders arrive
        }
        case TVN_ITEMEXPANDEDW: {
            // Forget closed branches, so opening one again shows what is there now.
            auto *n = reinterpret_cast<Node *>(t->itemNew.lParam);
            if (t->action == TVE_COLLAPSE && n && n->loaded) {
                n->loaded = false;
                bool was = std::exchange(app.syncing, true);
                TreeView_Expand(app.tree, t->itemNew.hItem, TVE_COLLAPSE | TVE_COLLAPSERESET);
                app.syncing = was;
            }
            return 0;
        }
        case TVN_BEGINDRAGW:
        case TVN_BEGINRDRAGW: {
            auto *n = reinterpret_cast<Node *>(t->itemNew.lParam);
            if (n && root_length(n->path) != n->path.size()) drag_files(app.tree, {n->path});
            return 0;
        }
        case TVN_DELETEITEMW: {
            auto *n = reinterpret_cast<Node *>(t->itemOld.lParam);
            if (n) g_items.erase(n->id);
            delete n;
            return 0;
        }
        case TVN_SELCHANGEDW: {
            auto *n = reinterpret_cast<Node *>(t->itemNew.lParam);
            if (app.syncing || !t->itemNew.hItem || !n || t->action == TVC_UNKNOWN) return 0;
            Pane &p = app.pane();
            if (p.searching && !p.dupe && p.query.in_folder) {
                p.path = p.target = n->path;
                pane_show_path(p);
                pane_run_query(p);
            } else {
                pane_open(p, n->path);
            }
            return 0;
        }
    }
    return 0;
}
