#include "overlay.h"
#include "paths.h"
#include "text.h"

#include "fdb_format.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

// ---- Reading a folder ------------------------------------------------------

static constexpr DWORD k_share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

FolderReader::FolderReader(const std::wstring &drive)
    : drive_(CreateFileW(long_path(drive).c_str(), FILE_READ_ATTRIBUTES, k_share_all, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr)), buf_(64 * 1024 / 8) {}

static uint64_t ticks(const LARGE_INTEGER &t) { return static_cast<uint64_t>(t.QuadPart); }

FolderReader::Result FolderReader::read(Handle h, DiskFolder &out) {
    out.names.clear();
    out.entries.clear();
    if (!h) {
        const DWORD e = GetLastError();
        // An ID that no longer exists is an "invalid parameter".
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_PARAMETER ? GONE : UNREADABLE;
    }
    FILE_BASIC_INFO own;
    if (!GetFileInformationByHandleEx(h.get(), FileBasicInfo, &own, sizeof(own))) return UNREADABLE;
    if (!(own.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return GONE;
    out.modified = fdb_unix_time(ticks(own.LastWriteTime));
    out.created = fdb_unix_time(ticks(own.CreationTime));

    char name[1024];
    for (auto what = FileIdBothDirectoryRestartInfo;; what = FileIdBothDirectoryInfo) {
        if (!GetFileInformationByHandleEx(h.get(), what, buf_.data(), static_cast<DWORD>(buf_.size() * 8))) {
            // Half a listing would make the rest look deleted.
            return GetLastError() == ERROR_NO_MORE_FILES ? OK : UNREADABLE;
        }
        for (const BYTE *p = reinterpret_cast<const BYTE *>(buf_.data());;) {
            const auto *i = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(p);
            const int chars = static_cast<int>(i->FileNameLength / sizeof(wchar_t));
            const bool dots = i->FileName[0] == L'.' && (chars == 1 || (chars == 2 && i->FileName[1] == L'.'));
            const int len = dots ? 0 : WideCharToMultiByte(CP_UTF8, 0, i->FileName, chars, name, sizeof(name), nullptr, nullptr);
            if (len > 0) {
                DiskFolder::Entry e;
                e.folder = (i->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                e.hidden = (i->FileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
                e.link = (i->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(i->EaSize);
                e.size = e.folder ? 0 : ticks(i->EndOfFile);
                e.ref = e.folder ? ticks(i->FileId) : 0;
                e.modified = fdb_unix_time(ticks(i->LastWriteTime));
                e.created = fdb_unix_time(ticks(i->CreationTime));
                e.name_at = static_cast<uint32_t>(out.names.size());
                e.name_len = static_cast<uint32_t>(len);
                out.names.append(name, static_cast<size_t>(len));
                out.entries.push_back(e);
            }
            if (i->NextEntryOffset == 0) break;
            p += i->NextEntryOffset;
        }
    }
}

FolderReader::Result FolderReader::by_ref(uint64_t ref, DiskFolder &out) {
    if (!drive_) return UNREADABLE;
    FILE_ID_DESCRIPTOR id = {};
    id.dwSize = sizeof(id);
    id.Type = FileIdType;
    id.FileId.QuadPart = static_cast<LONGLONG>(ref);
    return read(Handle(OpenFileById(drive_.get(), &id, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, k_share_all, nullptr,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT)), out);
}

FolderReader::Result FolderReader::by_path(const std::wstring &path, DiskFolder &out) {
    // If the drive itself has gone, nothing on it was deleted.
    FILE_BASIC_INFO b;
    if (!drive_ || !GetFileInformationByHandleEx(drive_.get(), FileBasicInfo, &b, sizeof(b))) return UNREADABLE;
    // "D:" with that prefix is the disk rather than its top folder.
    const std::wstring file = long_path(path) + (path.ends_with(L':') ? L"\\" : L"");
    return read(Handle(CreateFileW(file.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, k_share_all,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)), out);
}

// ---- The tree --------------------------------------------------------------

Overlay::Overlay(IndexPtr base) : base_(std::move(base)) {
    const fdb_info_t &i = base_->info();
    journal_id = i.journal_id;
    position = i.journal_next;
    uses_refs_ = i.journal_id != 0;
#ifdef FDB_TEST_HOOKS
    if (GetEnvironmentVariableW(L"FDB_BY_PATH", nullptr, 0)) uses_refs_ = false;
#endif
    bits_.assign((static_cast<size_t>(i.entry_count) + 63) / 64, 0);
}

bool Overlay::entry(uint32_t id, fdb_entry_view_t &v) const {
    if (fdb_get_entry(base_->get(), id, &v) == FDB_OK) return true;
    damaged_ = true;
    return false;
}

void Overlay::hide(uint32_t first, uint32_t n) {
    for (uint32_t i = first, end = first + n; i < end;) {
        const uint32_t bit = i & 63, len = std::min(64 - bit, end - i);
        const uint64_t mask = (len == 64 ? ~0ull : (1ull << len) - 1) << bit;
        uint64_t &w = bits_[i >> 6];
        hidden_count_ += static_cast<uint32_t>(std::popcount(mask & ~w));
        w |= mask;
        i += len;
    }
}

// What is below a folder is one range of IDs per level.
void Overlay::hide_tree(uint32_t id) {
    for (uint32_t first = id, n = 1; n > 0;) {
        hide(first, n);
        uint32_t next = 0, count = 0;
        if (fdb_get_children_of(base_->get(), first, n, &next, &count) != FDB_OK) {
            damaged_ = true;
            return;
        }
        first = next;
        n = count;
    }
}

std::vector<Overlay::Child> Overlay::children(At a) const {
    std::vector<Child> out;
    uint32_t base = a.node ? NONE : a.id;
    if (a.node) {
        const Node &n = nodes_[a.id];
        if (n.flags & IN_PLACE) base = n.base;
        for (uint32_t c = n.first; c != NONE; c = nodes_[c].next) {
            const Node &m = nodes_[c];
            out.push_back({{true, c}, std::string(name(m)), m.size, m.ref, m.modified, m.created,
                           static_cast<uint8_t>(m.flags & (FOLDER | HIDDEN))});
        }
    }
    uint32_t first = 0, count = 0;
    if (base != NONE && fdb_get_children_range(base_->get(), base, &first, &count) != FDB_OK) damaged_ = true;
    for (uint32_t id = first; id < first + count; ++id) {
        fdb_entry_view_t v;
        if (is_hidden(id) || !entry(id, v)) continue;
        out.push_back({{false, id}, std::string(v.name, v.name_len), v.size, 0, v.modified, v.created,
                       static_cast<uint8_t>(((v.flags & FDB_ENTRY_DIR) ? FOLDER : 0) | ((v.flags & FDB_ENTRY_HIDDEN) ? HIDDEN : 0))});
    }
    return out;
}

Overlay::At Overlay::by_ref(uint64_t ref) const {
    if (ref == 0) return {};
    auto it = node_of_ref_.find(ref);
    if (it != node_of_ref_.end()) return {true, it->second};
    const uint32_t id = fdb_find_dir_ref(base_->get(), ref);
    if (id == FDB_NO_PARENT) return {};
    if (!is_hidden(id)) return {false, id};
    auto b = node_of_base_.find(id);
    return b == node_of_base_.end() ? At{} : At{true, b->second};
}

Overlay::At Overlay::by_path(const std::string &path) const {
    fdb_entry_view_t root;
    if (!entry(0, root)) return {};
    std::string_view left = path, top(root.name, root.name_len);
    while (top.ends_with('\\')) top.remove_suffix(1);
    if (left.size() < top.size() || !same_text(to_wide(left.substr(0, top.size())), to_wide(top))) return {};
    left.remove_prefix(top.size());
    At at = root_ == NONE ? At{false, 0} : At{true, root_};
    while (at) {
        while (left.starts_with('\\')) left.remove_prefix(1);
        if (left.empty()) break;
        const std::string_view part = left.substr(0, left.find('\\'));
        left.remove_prefix(part.size());
        const std::wstring wide = to_wide(part);
        At next;
        for (const Child &c : children(at)) {
            if (c.name == part) { next = c.at; break; }
            if (!next && c.name.size() == part.size() && same_text(to_wide(c.name), wide)) next = c.at;
        }
        at = next;
    }
    return at;
}

Overlay::At Overlay::current(At a) const {
    if (a.node) return nodes_[a.id].flags & USED ? a : At{};
    if (!a || !is_hidden(a.id)) return a;
    auto it = node_of_base_.find(a.id);
    return it != node_of_base_.end() && (nodes_[it->second].flags & IN_PLACE) ? At{true, it->second} : At{};
}

Overlay::At Overlay::above(At a) const {
    if (a.node) return nodes_[a.id].parent == NONE ? At{} : At{true, nodes_[a.id].parent};
    fdb_entry_view_t v;
    if (!entry(a.id, v) || v.parent_id == FDB_NO_PARENT) return {};
    return current({false, v.parent_id});
}

std::wstring Overlay::path(At a) const {
    std::vector<std::string> parts;
    for (; a; a = above(a)) {
        fdb_entry_view_t v;
        if (a.node) parts.emplace_back(name(nodes_[a.id]));
        else if (entry(a.id, v)) parts.emplace_back(v.name, v.name_len);
        else return {};
    }
    std::string out;
    for (size_t i = parts.size(); i-- > 0;) {
        if (!out.empty() && !out.ends_with('\\')) out += '\\';
        out += parts[i];
    }
    return to_wide(out);
}

void Overlay::add_total(uint32_t node, uint64_t delta) {
    for (; node != NONE; node = nodes_[node].parent) nodes_[node].size += delta;
}

// Totals are the caller's business.
uint32_t Overlay::add(uint32_t parent, const Child &c, uint8_t more, uint32_t base) {
    const uint32_t i = static_cast<uint32_t>(nodes_.size());
    Node n = {};
    n.size = c.size;
    n.ref = c.ref;
    n.modified = c.modified;
    n.created = c.created;
    n.parent = parent;
    n.first = n.prev = n.next = NONE;
    n.base = base;
    n.name_at = static_cast<uint32_t>(names_.size());
    n.name_len = static_cast<uint16_t>(c.name.size());
    n.flags = static_cast<uint8_t>(c.flags | more | USED);
    names_ += c.name;
    if (parent != NONE) {
        n.next = nodes_[parent].first;
        if (n.next != NONE) nodes_[n.next].prev = i;
        nodes_[parent].first = i;
    } else {
        root_ = i;
    }
    nodes_.push_back(n);
    if (c.ref) node_of_ref_[c.ref] = i;
    if (base != NONE) node_of_base_[base] = i;
    used_++;
    changed_ = true;
    return i;
}

uint32_t Overlay::own(At a) {
    if (a.node) return a.id;
    // An entry can only be hidden without a node of its own if it is gone, so the way
    // up ends at a folder that has one, or above the root.
    std::vector<uint32_t> chain;
    uint32_t parent = NONE;
    for (uint32_t id = a.id; id != FDB_NO_PARENT;) {
        auto it = is_hidden(id) ? node_of_base_.find(id) : node_of_base_.end();
        if (it != node_of_base_.end()) {
            parent = it->second;
            break;
        }
        chain.push_back(id);
        fdb_entry_view_t v;
        if (!entry(id, v)) break;
        id = v.parent_id;
    }
    for (size_t i = chain.size(); i-- > 0;) {
        fdb_entry_view_t v;
        Child c = {};
        if (entry(chain[i], v)) {
            c.name.assign(v.name, v.name_len);
            c.size = v.size;
            c.modified = v.modified;
            c.created = v.created;
            c.flags = static_cast<uint8_t>(((v.flags & FDB_ENTRY_DIR) ? FOLDER : 0) | ((v.flags & FDB_ENTRY_HIDDEN) ? HIDDEN : 0));
        }
        hide(chain[i], 1);
        parent = add(parent, c, IN_PLACE, chain[i]);
    }
    return parent;
}

void Overlay::unlink(uint32_t i) {
    const Node &n = nodes_[i];
    if (n.prev != NONE) nodes_[n.prev].next = n.next;
    else if (n.parent != NONE) nodes_[n.parent].first = n.next;
    if (n.next != NONE) nodes_[n.next].prev = n.prev;
}

void Overlay::remove(At a) {
    const At up = above(a);
    if (!up) return;                           // never the root
    const uint32_t parent = own(up);
    uint64_t size = 0;
    if (a.node) {
        size = nodes_[a.id].size;
        unlink(a.id);
        if (nodes_[a.id].flags & IN_PLACE) hide_tree(nodes_[a.id].base);
        std::vector<uint32_t> todo{a.id};
        while (!todo.empty()) {
            const uint32_t i = todo.back();
            todo.pop_back();
            Node &n = nodes_[i];
            for (uint32_t c = n.first; c != NONE; c = nodes_[c].next) todo.push_back(c);
            if (auto it = node_of_ref_.find(n.ref); it != node_of_ref_.end() && it->second == i) node_of_ref_.erase(it);
            if (auto it = node_of_base_.find(n.base); it != node_of_base_.end() && it->second == i) node_of_base_.erase(it);
            n.flags = 0;
            used_--;
        }
    } else {
        fdb_entry_view_t v;
        if (entry(a.id, v)) size = v.size;
        hide_tree(a.id);
    }
    if (size != FDB_SIZE_UNKNOWN) add_total(parent, 0 - size);
    changed_ = true;
}

// Whether it was waiting to be removed. It no longer is.
bool Overlay::take_gone(At a) {
    bool was = gone_.erase(key(a)) > 0;
    if (a.node && (nodes_[a.id].flags & IN_PLACE)) was = gone_.erase(key({false, nodes_[a.id].base})) > 0 || was;
    return was;
}

// Everything below a folder that moved has a new path, so it is all copied here.
void Overlay::move(At from, uint32_t parent, const Child &as) {
    Child top = as;
    fdb_entry_view_t v;
    if (from.node) {
        const Node &n = nodes_[from.id];
        top.size = n.size;
        top.modified = n.modified;
        top.created = n.created;
    } else if (entry(from.id, v)) {
        top.size = v.size;
        top.modified = v.modified;
        top.created = v.created;
    }
    take_gone(from);
    std::vector<std::pair<At, uint32_t>> todo;
    todo.emplace_back(from, add(parent, top, 0, from.node ? nodes_[from.id].base : from.id));
    add_total(parent, top.size);
    while (!todo.empty()) {
        const auto [src, dst] = todo.back();
        todo.pop_back();
        for (const Child &c : children(src)) {
            const bool folder = c.flags & FOLDER;
            const uint32_t i = add(dst, c, 0, !folder ? NONE : c.at.node ? nodes_[c.at.id].base : c.at.id);
            if (folder) todo.emplace_back(c.at, i);
            if (take_gone(c.at)) gone_.insert(key({true, i}));
        }
    }
    remove(from);
}

// Make a folder in the index what it is on the disk. False if a folder that moved here
// cannot be placed yet, because this one is inside it until another change is seen.
bool Overlay::merge(At at, const DiskFolder &disk, bool force) {
    std::unordered_map<std::string_view, uint32_t> on_disk;
    on_disk.reserve(disk.entries.size());
    for (uint32_t i = 0; i < disk.entries.size(); ++i) on_disk.emplace(disk.name(disk.entries[i]), i);
    std::vector<char> known(disk.entries.size(), 0);

    for (const Child &c : children(at)) {
        auto it = on_disk.find(c.name);
        if (it == on_disk.end()) {
            gone_.insert(key(c.at));
            continue;
        }
        const DiskFolder::Entry &e = disk.entries[it->second];
        const At same = e.folder && e.ref && uses_refs_ ? by_ref(e.ref) : c.at;
        if (e.folder != ((c.flags & FOLDER) != 0) || same.id != c.at.id || same.node != c.at.node) {
            remove(c.at);                      // another file or folder that has the name now
            continue;
        }
        known[it->second] = 1;
        const uint8_t flags = static_cast<uint8_t>((e.folder ? FOLDER : 0) | (e.hidden ? HIDDEN : 0));
        // This list can be behind on the dates of the folders in it. They tell their own,
        // and are looked at when those change.
        const uint32_t modified = e.folder ? c.modified : e.modified, created = e.folder ? c.created : e.created;
        if (flags == c.flags && modified == c.modified && created == c.created && (e.folder || e.size == c.size)) continue;
        Node &n = nodes_[own(c.at)];
        n.flags = static_cast<uint8_t>((n.flags & ~HIDDEN) | (e.hidden ? HIDDEN : 0));
        n.modified = modified;
        n.created = created;
        if (!e.folder && e.size != c.size) {
            const uint64_t before = c.size == FDB_SIZE_UNKNOWN ? 0 : c.size;
            n.size = e.size;
            add_total(n.parent, e.size - before);
        }
        changed_ = true;
    }

    bool complete = true;
    at = current(at);
    for (uint32_t i = 0; i < disk.entries.size() && at; ++i) {
        if (known[i]) continue;
        const DiskFolder::Entry &e = disk.entries[i];
        Child c = {};
        c.name = disk.name(e);
        c.size = e.size;
        c.ref = uses_refs_ ? e.ref : 0;
        c.modified = e.modified;
        c.created = e.created;
        c.flags = static_cast<uint8_t>((e.folder ? FOLDER : 0) | (e.hidden ? HIDDEN : 0));
        if (const At from = by_ref(c.ref)) {
            bool inside = false;
            for (At a = at; a && !inside; a = above(a)) inside = a.node == from.node && a.id == from.id;
            if (!inside) {
                move(from, own(at), c);
                at = current(at);
                continue;
            }
            if (!force) {
                complete = false;
                continue;
            }
        }
        const uint32_t parent = own(at);
        at = {true, parent};
        add(parent, c, 0, NONE);
        add_total(parent, c.size);
        if (e.folder && !e.link) {
            if (c.ref) folder_changed(c.ref);
            else folder_changed(to_utf8(join_path(path(at), to_wide(c.name))));
        }
    }

    if (at) {
        uint32_t modified = 0, created = 0;
        fdb_entry_view_t v;
        if (at.node) { modified = nodes_[at.id].modified; created = nodes_[at.id].created; }
        else if (entry(at.id, v)) { modified = v.modified; created = v.created; }
        if (modified != disk.modified || created != disk.created) {
            Node &n = nodes_[own(at)];
            n.modified = disk.modified;
            n.created = disk.created;
            changed_ = true;
        }
    }
    return complete;
}

bool Overlay::settle(FolderReader &reader, DWORD ms, const std::atomic<bool> &stop) {
    const ULONGLONG until = GetTickCount64() + ms;
    DiskFolder disk;
    while (!queue_.empty()) {
        if (stop || GetTickCount64() >= until) return false;
        Dirty d = std::move(queue_.front());
        queue_.pop_front();
        if (d.ref) queued_refs_.erase(d.ref);
        else queued_paths_.erase(d.path);
        const At at = d.ref ? by_ref(d.ref) : by_path(d.path);
        bool done;
        if (!at) {
            // Perhaps new, and found when the folder it is in is read.
            done = d.tries > 0 || queue_.empty();
        } else {
            const bool folder = at.node ? (nodes_[at.id].flags & FOLDER) != 0 : [&] {
                fdb_entry_view_t v;
                return entry(at.id, v) && (v.flags & FDB_ENTRY_DIR);
            }();
            // If it is gone, the folder it was in has changed too.
            done = !folder || (d.ref ? reader.by_ref(d.ref, disk) : reader.by_path(path(at), disk)) != FolderReader::OK ||
                   merge(at, disk, d.tries >= 2);
        }
        if (!done && (d.ref ? queued_refs_.insert(d.ref).second : queued_paths_.insert(d.path).second)) {
            d.tries++;
            queue_.push_back(std::move(d));
        }
    }
    for (const uint64_t k : gone_) if (const At a = current({k >> 32 != 0, static_cast<uint32_t>(k)})) remove(a);
    gone_.clear();
    tidy();
    return true;
}

// Let go of nodes no longer used, once they are most of them.
void Overlay::tidy() {
    if (nodes_.size() < 10000 || nodes_.size() / 2 < used_ || check_at_ != ~0ull) return;
    std::vector<uint32_t> to(nodes_.size(), NONE);
    uint32_t n = 0;
    for (uint32_t i = 0; i < nodes_.size(); ++i) if (nodes_[i].flags & USED) to[i] = n++;
    auto moved = [&](uint32_t i) { return i == NONE ? NONE : to[i]; };
    std::vector<Node> nodes;
    std::string names;
    nodes.reserve(n);
    for (const Node &old : nodes_) {
        if (!(old.flags & USED)) continue;
        Node m = old;
        m.parent = moved(m.parent);
        m.first = moved(m.first);
        m.next = moved(m.next);
        m.prev = moved(m.prev);
        m.name_at = static_cast<uint32_t>(names.size());
        names += name(old);
        nodes.push_back(m);
    }
    nodes_ = std::move(nodes);
    names_ = std::move(names);
    root_ = moved(root_);
    index_nodes();
}

bool Overlay::queue_check(uint32_t folders) {
    const uint64_t n = base_->info().entry_count;
    while (folders > 0 && check_at_ < n + nodes_.size()) {
        const bool node = check_at_ >= n;
        const At a{node, static_cast<uint32_t>(node ? check_at_ - n : check_at_)};
        check_at_++;
        fdb_entry_view_t v;
        if (node ? !(nodes_[a.id].flags & USED) || !(nodes_[a.id].flags & FOLDER) : is_hidden(a.id) || !entry(a.id, v) || !(v.flags & FDB_ENTRY_DIR)) continue;
        folder_changed(to_utf8(path(a)));
        folders--;
    }
    if (check_at_ < n + nodes_.size()) return true;
    check_at_ = ~0ull;
    return false;
}

// ---- For searching ---------------------------------------------------------

namespace {
// Collects entries in the order an index has them: level by level, siblings by name.
struct Builder {
    fdb_build_data_t d = {};
    size_t cap = 0, pool_cap = 0;
    bool ok = true;

    template <class T> void grow(T *&p, size_t n) {
        auto *q = static_cast<T *>(std::realloc(p, n * sizeof(T)));
        if (q) p = q;
        else ok = false;
    }
    void reserve(size_t entries, size_t pool) {
        if (entries > cap) {
            cap = std::max(entries, cap * 2);
            grow(d.entries, cap);
            grow(d.sizes, cap);
            grow(d.modified, cap);
            grow(d.created, cap);
        }
        if (pool > pool_cap) {
            pool_cap = std::max(pool, pool_cap * 2);
            grow(d.string_pool, pool_cap);
        }
    }
    void add(uint32_t parent, std::string_view name, bool folder, bool hidden, uint64_t size, uint32_t modified,
             uint32_t created, uint64_t ref) {
        if (!ok) return;
        reserve(static_cast<size_t>(d.entry_count) + 1, d.string_pool_size + name.size() + 4);
        if (d.string_pool_size > FDB_NAME_OFFSET_MASK || d.entry_count >= FDB_MAX_ENTRIES) ok = false;
        if (!ok) return;
        const uint32_t id = d.entry_count++;
        d.entries[id].parent_idx = parent;
        d.entries[id].name_off_flags = static_cast<uint32_t>(d.string_pool_size) | (folder ? FDB_DISK_FLAG_DIR : 0u) |
                                       (hidden ? FDB_DISK_FLAG_HIDDEN : 0u);
        d.sizes[id] = size;
        d.modified[id] = modified;
        d.created[id] = created;
        fdb_u8 *p = d.string_pool + d.string_pool_size;
        if (name.size() < 255) {
            *p++ = static_cast<fdb_u8>(name.size());
        } else {
            *p++ = 255;
            *p++ = static_cast<fdb_u8>(name.size());
            *p++ = static_cast<fdb_u8>(name.size() >> 8);
        }
        std::memcpy(p, name.data(), name.size());
        p[name.size()] = 0;
        d.string_pool_size = static_cast<size_t>(p + name.size() + 1 - d.string_pool);
        if (!folder) d.file_count++;
        else {
            d.dir_count++;
            if (ref && !fdb_add_dir_ref(&d, ref, id)) ok = false;
        }
        if (parent == FDB_NO_PARENT) d.root_count++;
    }
    void source(const fdb_info_t &i, uint64_t journal_id, uint64_t position) {
        d.volume_serial = i.volume_serial;
        d.journal_id = journal_id;
        d.journal_next = position;
        d.filtered = i.filtered;
    }
};
}

void Overlay::publish(BitsPtr &hidden, IndexPtr &recent) const {
    hidden = hidden_count_ ? std::make_shared<const std::vector<uint64_t>>(bits_) : nullptr;
    recent = nullptr;
    if (root_ == NONE) return;
    Builder b;
    b.reserve(used_, names_.size() + used_ * size_t{4});
    std::vector<uint32_t> level{root_}, order;
    b.add(FDB_NO_PARENT, name(nodes_[root_]), true, false, nodes_[root_].size, nodes_[root_].modified, nodes_[root_].created, nodes_[root_].ref);
    order.push_back(root_);
    for (uint32_t id = 0; id < order.size(); ++id) {
        level.clear();
        for (uint32_t c = nodes_[order[id]].first; c != NONE; c = nodes_[c].next) level.push_back(c);
        std::sort(level.begin(), level.end(), [&](uint32_t x, uint32_t y) { return name(nodes_[x]) < name(nodes_[y]); });
        for (uint32_t c : level) {
            const Node &n = nodes_[c];
            b.add(id, name(n), n.flags & FOLDER, n.flags & HIDDEN, n.size, n.modified, n.created, n.ref);
            order.push_back(c);
        }
    }
    b.source(base_->info(), journal_id, position);
    if (!b.ok) fdb_build_data_free(&b.d);
    else recent = SearchIndex::from_memory(&b.d);
}

fdb_status_t Overlay::write_merged(const std::wstring &file, const fdb_build_opts_t *opts) const {
    const fdb_index_t *ix = base_->get();
    std::vector<uint64_t> refs;                // by ID; the file has them the other way round
    if (uses_refs_) {
        refs.resize(base_->info().entry_count);
        if (fdb_list_dir_refs(ix, refs.data()) != FDB_OK) return FDB_ERR_DAMAGED;
    }
    Builder b;
    b.reserve(size_t{count()} + 1, static_cast<size_t>(base_->info().string_pool_bytes) + names_.size() + used_ * size_t{4} + 4);
    std::vector<At> folders;                   // those with entries still to come, by the order of their IDs
    std::vector<uint32_t> ids;
    auto put = [&](uint32_t parent, At a) {
        const uint32_t id = b.d.entry_count;
        bool folder = false;
        if (a.node) {
            const Node &n = nodes_[a.id];
            folder = n.flags & FOLDER;
            b.add(parent, name(n), folder, n.flags & HIDDEN, n.size, n.modified, n.created,
                  n.ref ? n.ref : n.base != NONE && folder && uses_refs_ ? refs[n.base] : 0);
        } else {
            fdb_entry_view_t v;
            if (!entry(a.id, v)) return;
            folder = v.flags & FDB_ENTRY_DIR;
            b.add(parent, {v.name, v.name_len}, folder, v.flags & FDB_ENTRY_HIDDEN, v.size, v.modified, v.created,
                  folder && uses_refs_ ? refs[a.id] : 0);
        }
        if (folder) {
            folders.push_back(a);
            ids.push_back(id);
        }
    };
    put(FDB_NO_PARENT, root_ == NONE ? At{false, 0} : At{true, root_});
    std::vector<uint32_t> mine;
    for (size_t k = 0; k < folders.size() && b.ok && !damaged_; ++k) {
        const At a = folders[k];
        const uint32_t id = ids[k], base = !a.node ? a.id : nodes_[a.id].flags & IN_PLACE ? nodes_[a.id].base : NONE;
        mine.clear();
        for (uint32_t c = a.node ? nodes_[a.id].first : NONE; c != NONE; c = nodes_[c].next) mine.push_back(c);
        std::sort(mine.begin(), mine.end(), [&](uint32_t x, uint32_t y) { return name(nodes_[x]) < name(nodes_[y]); });
        uint32_t first = 0, n = 0;
        if (base != NONE && fdb_get_children_range(ix, base, &first, &n) != FDB_OK) damaged_ = true;
        size_t m = 0;
        for (uint32_t c = first; c < first + n; ++c) {
            if (is_hidden(c)) continue;
            fdb_entry_view_t v;
            if (m < mine.size() && entry(c, v)) {
                while (m < mine.size() && name(nodes_[mine[m]]) < std::string_view(v.name, v.name_len)) put(id, {true, mine[m++]});
            }
            put(id, {false, c});
        }
        while (m < mine.size()) put(id, {true, mine[m++]});
    }
    fdb_status_t st = damaged_ ? FDB_ERR_DAMAGED : b.ok ? FDB_OK : FDB_ERR_NOMEM;
    b.source(base_->info(), journal_id, position);
    if (st == FDB_OK) st = fdb_write_index(to_utf8(file).c_str(), &b.d, opts, nullptr, nullptr, 0);
    fdb_build_data_free(&b.d);
    return st;
}

// ---- Keeping changes between runs ------------------------------------------

namespace {
struct SavedHeader {
    char     magic[8];
    uint32_t node_size, node_count, name_bytes, bit_words;
    uint32_t root, used, hidden, base_entries;
    uint64_t base_made, base_bytes, base_journal, journal_id, position;
    uint32_t crc, missed;
};
constexpr char k_saved_magic[8] = {'F', 'D', 'B', 'C', 'H', 'G', '0', '1'};
}

bool Overlay::save(const std::wstring &file) const {
    const fdb_info_t &i = base_->info();
    SavedHeader h = {};
    std::memcpy(h.magic, k_saved_magic, 8);
    h.node_size = sizeof(Node);
    h.node_count = static_cast<uint32_t>(nodes_.size());
    h.name_bytes = static_cast<uint32_t>(names_.size());
    h.bit_words = static_cast<uint32_t>(bits_.size());
    h.root = root_;
    h.used = used_;
    h.hidden = hidden_count_;
    h.base_entries = i.entry_count;
    h.base_made = i.created_unix_sec;
    h.base_bytes = i.total_file_bytes;
    h.base_journal = i.journal_next;
    h.journal_id = journal_id;
    h.position = position;
    h.missed = missed;
    const std::pair<const void *, size_t> parts[] = {
        {nodes_.data(), nodes_.size() * sizeof(Node)}, {names_.data(), names_.size()}, {bits_.data(), bits_.size() * 8}};
    uint32_t crc = fdb_crc32c(0, &h, sizeof(h));
    for (const auto &[mem, bytes] : parts) crc = fdb_crc32c(crc, mem, bytes);
    h.crc = crc;

    const std::wstring fresh = file + L".tmp";
    Handle f(CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
    DWORD wrote = 0;
    bool ok = f && WriteFile(f.get(), &h, sizeof(h), &wrote, nullptr);
    for (const auto &[mem, bytes] : parts) {
        const char *p = static_cast<const char *>(mem);
        for (size_t left = bytes; ok && left > 0;) {
            const DWORD n = static_cast<DWORD>(std::min<size_t>(left, 1u << 26));
            ok = WriteFile(f.get(), p, n, &wrote, nullptr) && wrote == n;
            p += n;
            left -= n;
        }
    }
    f.reset();
    // After a power cut the checksum shows if this did not reach the disk; the changes
    // are then read from the journal again.
    ok = ok && MoveFileExW(fresh.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(fresh.c_str());
    return ok;
}

bool Overlay::load(const std::wstring &file) {
    Handle f(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    const fdb_info_t &i = base_->info();
    SavedHeader h;
    DWORD got = 0;
    LARGE_INTEGER size;
    if (!f || !ReadFile(f.get(), &h, sizeof(h), &got, nullptr) || got != sizeof(h) || std::memcmp(h.magic, k_saved_magic, 8) != 0 ||
        h.node_size != sizeof(Node) || h.base_entries != i.entry_count || h.base_made != i.created_unix_sec ||
        h.base_bytes != i.total_file_bytes || h.base_journal != i.journal_next || h.bit_words != bits_.size() ||
        !GetFileSizeEx(f.get(), &size) ||
        static_cast<uint64_t>(size.QuadPart) != sizeof(h) + uint64_t{h.node_count} * sizeof(Node) + h.name_bytes + uint64_t{h.bit_words} * 8) return false;
    std::vector<Node> nodes(h.node_count);
    std::string names(h.name_bytes, '\0');
    std::vector<uint64_t> bits(h.bit_words);
    const uint32_t expect = std::exchange(h.crc, 0);
    uint32_t crc = fdb_crc32c(0, &h, sizeof(h));
    const std::pair<void *, size_t> parts[] = {{nodes.data(), nodes.size() * sizeof(Node)}, {names.data(), names.size()}, {bits.data(), bits.size() * 8}};
    for (const auto &[mem, bytes] : parts) {
        char *p = static_cast<char *>(mem);
        for (size_t left = bytes; left > 0;) {
            const DWORD n = static_cast<DWORD>(std::min<size_t>(left, 1u << 26));
            if (!ReadFile(f.get(), p, n, &got, nullptr) || got != n) return false;
            p += n;
            left -= n;
        }
        crc = fdb_crc32c(crc, mem, bytes);
    }
    if (crc != expect) return false;
    nodes_ = std::move(nodes);
    names_ = std::move(names);
    bits_ = std::move(bits);
    root_ = h.root;
    used_ = h.used;
    hidden_count_ = h.hidden;
    journal_id = h.journal_id;
    position = h.position;
    missed = h.missed != 0;
    index_nodes();
    changed_ = true;
    return true;
}

void Overlay::index_nodes() {
    node_of_ref_.clear();
    node_of_base_.clear();
    for (uint32_t i = 0; i < nodes_.size(); ++i) {
        const Node &n = nodes_[i];
        if (!(n.flags & USED)) continue;
        if (n.ref) node_of_ref_[n.ref] = i;
        if (n.base != NONE) node_of_base_[n.base] = i;
    }
}
