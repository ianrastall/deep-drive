#include "index.h"
#include "paths.h"
#include "text.h"

#include "fdb_format.h"

#include <algorithm>
#include <unordered_set>

// ---- The file --------------------------------------------------------------

IndexPtr SearchIndex::open(const std::wstring &file, std::wstring *error) {
    fdb_index_t *ix = nullptr;
    char err[512] = "";
    if (fdb_open(to_utf8(file).c_str(), &ix, err, sizeof(err)) != FDB_OK) {
        if (error) *error = to_wide(err);
        return nullptr;
    }
    auto *s = new SearchIndex();
    s->ix_ = ix;
    fdb_get_info(ix, &s->info_);
    return IndexPtr(s);
}

IndexPtr SearchIndex::from_memory(fdb_build_data *data) {
    fdb_index_t *ix = nullptr;
    if (fdb_open_data(data, &ix) != FDB_OK) return nullptr;
    auto *s = new SearchIndex();
    s->ix_ = ix;
    fdb_get_info(ix, &s->info_);
    return IndexPtr(s);
}

SearchIndex::~SearchIndex() {
    fdb_close(ix_);
    if (!doomed_.empty()) DeleteFileW(doomed_.c_str());
}

static fdb_bool should_stop(void *cancel) { return cancelled(*static_cast<const Cancel *>(cancel)); }

fdb_status_t SearchIndex::check(const Cancel &cancel) const {
    return fdb_verify(ix_, should_stop, const_cast<Cancel *>(&cancel));
}

// Windows will not overwrite or delete a mapped file, but it will rename one.
bool replace_index_file(const std::wstring &fresh, const std::wstring &current, const IndexPtr &in_use) {
    const std::wstring old = current + L".old";
    DeleteFileW(old.c_str());
    bool had = GetFileAttributesW(current.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (had && !MoveFileExW(current.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
    if (!MoveFileExW(fresh.c_str(), current.c_str(), MOVEFILE_WRITE_THROUGH)) {
        if (had) MoveFileExW(old.c_str(), current.c_str(), 0);
        return false;
    }
    if (had && !DeleteFileW(old.c_str()) && in_use) in_use->delete_when_done(old);
    return true;
}

void recover_index_file(const std::wstring &current) {
    const std::wstring old = current + L".old";
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    if (GetFileAttributesW(current.c_str()) == INVALID_FILE_ATTRIBUTES) MoveFileExW(old.c_str(), current.c_str(), 0);
    else DeleteFileW(old.c_str());
}

// ---- All drives ------------------------------------------------------------

IndexSet::IndexSet(std::vector<DriveIndex> drives) : drives_(std::move(drives)) {
    // The files come first, so that their IDs stay the same while only changes are added.
    uint64_t next = 0;
    auto add = [&](const DriveIndex &d, const IndexPtr &ix, const BitsPtr &hidden) {
        if (!ix || next + ix->info().entry_count > FDB_MAX_ENTRIES) return;
        parts_.push_back({&d, ix.get(), hidden ? hidden->data() : nullptr, static_cast<uint32_t>(next)});
        sort_parts_.push_back({ix->get(), static_cast<uint32_t>(next)});
        next += ix->info().entry_count;
    };
    for (const DriveIndex &d : drives_) add(d, d.base, d.hidden);
    for (const DriveIndex &d : drives_) add(d, d.recent, nullptr);
}

static bool is_inside(const std::wstring &path, const std::wstring &root) {
    if (path.size() < root.size() || !same_text(std::wstring_view(path).substr(0, root.size()), root)) return false;
    return path.size() == root.size() || root.ends_with(L'\\') || path[root.size()] == L'\\';
}

const DriveIndex *IndexSet::drive_of(const std::wstring &path) const {
    for (const DriveIndex &d : drives_) if (is_inside(path, d.root)) return &d;
    return nullptr;
}

const IndexSet::Part &IndexSet::part_of(uint32_t id) const {
    size_t i = parts_.size() - 1;
    while (i > 0 && id < parts_[i].first) --i;
    return parts_[i];
}

bool IndexSet::entry(uint32_t id, fdb_entry_view_t &v) const {
    const Part &p = part_of(id);
    return fdb_get_entry(p.index->get(), id - p.first, &v) == FDB_OK;
}

std::wstring IndexSet::path(uint32_t id) const {
    const Part &p = part_of(id);
    thread_local std::string buf(FDB_MAX_PATH_BYTES, '\0');
    return to_wide({buf.data(), fdb_get_path(p.index->get(), id - p.first, FDB_FALSE, buf.data(), buf.size())});
}

uint32_t IndexSet::find(const std::wstring &path) const {
    const std::string name = to_utf8(path);
    for (size_t i = parts_.size(); i-- > 0;) {
        const Part &p = parts_[i];
        fdb_u32 id = 0;
        if (is_inside(path, p.drive->root) && fdb_find_by_path(p.index->get(), name.c_str(), &id) == FDB_OK &&
            !(p.hidden && (p.hidden[id >> 6] >> (id & 63) & 1))) return p.first + id;
    }
    return FDB_NO_PARENT;
}

uint64_t filetime_of(uint32_t t) { return t ? (t + 11644473600ull) * 10000000ull : 0; }

// ---- Search results --------------------------------------------------------

static fdb_sort_key_t sort_key(int column) {
    switch (column) {
        case COL_SIZE:   return FDB_SORT_SIZE;
        case COL_TYPE:
        case COL_EXTENSION: return FDB_SORT_TYPE;
        case COL_FOLDER:
        case COL_PATH:   return FDB_SORT_FOLDER;
        case COL_MODIFIED: return FDB_SORT_MODIFIED;
        case COL_CREATED:  return FDB_SORT_CREATED;
        default:         return FDB_SORT_NAME;
    }
}

namespace {
class SearchListing final : public Listing {
public:
    struct Facts { uint64_t total; double ms; bool inside; uint32_t failed; };
    SearchListing(IndexSetPtr index, std::vector<uint32_t> ids, Facts facts, Order o)
        : Listing(SEARCH), index_(std::move(index)), ids_(std::move(ids)), facts_(facts) {
        order = o;
    }
    fdb_status_t sort(const Cancel &cancel) {
        const auto &parts = index_->sort_parts();
        return fdb_sort_parts(parts.data(), static_cast<fdb_u32>(parts.size()), ids_.data(), count(), sort_key(order.column),
                              order.descending, FDB_FALSE, should_stop, const_cast<Cancel *>(&cancel));
    }
    uint32_t count() const override { return static_cast<uint32_t>(ids_.size()); }
    RowView row(uint32_t i, std::wstring &scratch) const override {
        RowView v;
        fdb_entry_view_t e;
        if (!index_->entry(ids_[i], e)) return v;
        scratch = to_wide(std::string_view(e.name, e.name_len));
        v.name = scratch;
        v.size = e.size;
        v.modified = filetime_of(e.modified);
        v.created = filetime_of(e.created);
        v.folder = (e.flags & FDB_ENTRY_DIR) != 0;
        v.attributes = (v.folder ? FILE_ATTRIBUTE_DIRECTORY : 0u) |
                       ((e.flags & FDB_ENTRY_HIDDEN) ? FILE_ATTRIBUTE_HIDDEN : 0u);
        return v;
    }
    std::wstring path(uint32_t i) const override { return index_->path(ids_[i]); }
    uint32_t id(uint32_t i) const override { return ids_[i]; }
    RowKey key(uint32_t i) const override { return {path(i), ids_[i], index_.get()}; }
    int64_t find(const RowKey &k) const override {
        const uint32_t id = id_now(k);
        if (id == FDB_NO_PARENT) return -1;
        auto it = std::find(ids_.begin(), ids_.end(), id);
        return it == ids_.end() ? -1 : it - ids_.begin();
    }
    std::vector<uint32_t> find_all(const std::vector<RowKey> &keys) const override {
        std::unordered_set<uint32_t> want;
        for (const RowKey &k : keys) if (const uint32_t id = id_now(k); id != FDB_NO_PARENT) want.insert(id);
        std::vector<uint32_t> out;
        for (uint32_t i = 0; !want.empty() && i < ids_.size(); ++i) if (want.count(ids_[i])) out.push_back(i);
        return out;
    }
    bool same_rows(const Listing &other) const override {
        if (other.kind != SEARCH || other.count() != count() || !(other.order == order)) return false;
        const auto &o = static_cast<const SearchListing &>(other);
        for (uint32_t i = 0; i < count(); ++i) {
            const auto &p = index_->part_of(ids_[i]), &q = o.index_->part_of(o.ids_[i]);
            if (p.index == q.index) {
                if (ids_[i] - p.first != o.ids_[i] - q.first) return false;
                continue;
            }
            fdb_entry_view_t a, b;
            if (!index_->entry(ids_[i], a) || !o.index_->entry(o.ids_[i], b) || a.size != b.size || a.modified != b.modified ||
                a.created != b.created || a.flags != b.flags || path(i) != o.path(i)) return false;
        }
        return true;
    }
    uint64_t total_size() const override { return facts_.total; }
    std::wstring summary() const override {
        wchar_t ms[32];
        swprintf(ms, 32, L"%.0f ms", facts_.ms);
        std::wstring s = with_commas(count()) + (count() == 1 ? L" result " : L" results ") +
                         (facts_.inside ? L"inside this folder" : index_->drives().size() != 1 ? L"on all indexed drives" : index_->drives()[0].root.size() == 3 ? L"on " + index_->drives()[0].root : L"in " + index_->drives()[0].root);
        if (facts_.total > 0) s += L", files total " + size_text(facts_.total);
        s += L", found in " + std::wstring(ms);
        if (facts_.failed > 0) s += L". The expression was too complex to test on " + with_commas(facts_.failed) + L" items";
        return s;
    }
    ListingPtr sorted(Order o, const Cancel &cancel) const override {
        auto l = std::make_shared<SearchListing>(index_, ids_, facts_, o);
        return l->sort(cancel) == FDB_OK ? l : nullptr;
    }
    const IndexSetPtr &index() const { return index_; }
private:
    uint32_t id_now(const RowKey &k) const { return k.from == index_.get() ? k.id : index_->find(k.name); }

    IndexSetPtr index_;
    std::vector<uint32_t> ids_;
    Facts facts_;
};

struct Collector {
    std::vector<uint32_t> ids;
    uint32_t first;
    const Cancel &cancel;
};
}

static fdb_bool on_match(fdb_u32 id, const char *, size_t, fdb_u16, void *ctx) {
    auto *c = static_cast<Collector *>(ctx);
    c->ids.push_back(c->first + id);
    return (c->ids.size() & 0xFFFu) == 0 && cancelled(c->cancel) ? FDB_FALSE : FDB_TRUE;
}

// Finds the IDs of what matches, in no useful order. If that fails, `out` says why.
static bool find_ids(const IndexSetPtr &index, const SearchRequest &rq, const Cancel &cancel, std::vector<uint32_t> &ids,
                     SearchListing::Facts &facts, SearchOutcome &out) {
    auto refuse = [&](const wchar_t *why) {
        out.message = why;
        out.clear = true;
        return false;
    };
    if (!index || index->parts().empty()) {
        out.not_indexed = true;
        return refuse(L"Nothing is indexed yet. Choose a drive above and click Index Selected Drive to search it.");
    }
    const DriveIndex *only = nullptr;
    if (!rq.inside.empty() && !(only = index->drive_of(rq.inside))) {
        out.not_indexed = true;
        return refuse(L"This folder is not in the index, so it cannot be searched yet.");
    }
    bool sizes = false, dates = false;
    for (const DriveIndex &d : index->drives()) {
        if (only && &d != only) continue;
        sizes = sizes || d.base->info().has_sizes;
        dates = dates || d.base->info().has_dates;
    }
    out.not_indexed = !sizes;                  // so its files have to be looked at
    if (rq.by_size && !sizes) return refuse(L"This index has no file sizes. Index the drive again to search by size.");
    if (rq.by_date && !dates) return refuse(L"This index has no dates. Index the drive again to search by date.");

    const std::string pattern = to_utf8(rq.text), inside = to_utf8(rq.inside);
    fdb_search_opts_t o = {};
    o.case_insensitive = rq.ignore_case;
    o.name_only        = rq.name_only;
    // '/' is never legal in a Windows file name, so a full-path regex that uses it
    // means "path separator". Match against forward-slash paths in that case.
    o.forward_slash    = !rq.name_only && pattern.find('/') != std::string::npos &&
                         pattern.find("\\\\") == std::string::npos;
    o.type_filter      = rq.type;
    o.extensions       = rq.extensions.empty() ? nullptr : rq.extensions.c_str();
    o.has_size_filter  = rq.by_size;
    o.min_size         = rq.min_size;
    o.max_size         = rq.max_size;
    o.has_date_filter  = rq.by_date;
    o.min_modified     = rq.min_date;
    o.max_modified     = rq.max_date;
    o.skip_paths       = FDB_TRUE;
    o.should_stop      = should_stop;
    o.stop_data        = const_cast<Cancel *>(&cancel);

    Collector found{{}, 0, cancel};
    facts = {0, 0, only != nullptr, 0};
    bool there = !only;
    for (const IndexSet::Part &p : index->parts()) {
        if (only && p.drive != only) continue;
        o.hidden = p.hidden;
        if (only) {
            const fdb_status_t st = fdb_find_by_path(p.index->get(), inside.c_str(), &o.within_dir);
            if (st == FDB_ERR_DAMAGED) {
                out.damaged = true;
                out.culprit = p.drive->base;
                return false;
            }
            if (st != FDB_OK) continue;        // it can be in the file, among the changes, or both
            there = true;
            o.has_within_dir = FDB_TRUE;
        }
        fdb_search_stats_t stats = {};
        char err[512] = "";
        found.first = p.first;
        const fdb_status_t st = fdb_search(p.index->get(), pattern.c_str(), pattern.size(), &o, on_match, &found,
                                           &stats, err, sizeof(err));
        if (cancelled(cancel)) return false;
        if (st != FDB_OK) {
            out.damaged = st == FDB_ERR_DAMAGED;
            out.culprit = p.drive->base;
            out.message = to_wide(err[0] ? err : fdb_status_str(st));
            return false;
        }
        facts.ms += static_cast<double>(stats.total_time_us) / 1000.0;
        facts.failed += stats.entries_failed;
    }
    ids = std::move(found.ids);
    out.not_indexed = !there;
    return there || refuse(L"This folder is not in the index, so it cannot be searched yet.");
}

SearchOutcome run_search(const IndexSetPtr &index, const SearchRequest &rq, Order order, const Cancel &cancel) {
    SearchOutcome out;
    std::vector<uint32_t> ids;
    SearchListing::Facts facts = {};
    if (!find_ids(index, rq, cancel, ids, facts, out)) return out;
    for (size_t i = 0; i < ids.size(); ++i) {
        fdb_entry_view_t e;
        if ((i & 0xFFFF) == 0 && cancelled(cancel)) return out;
        if (index->entry(ids[i], e) && !(e.flags & FDB_ENTRY_DIR) && e.size != FDB_SIZE_UNKNOWN) facts.total += e.size;
    }
    auto listing = std::make_shared<SearchListing>(index, std::move(ids), facts, order);
    const fdb_status_t st = listing->sort(cancel);
    if (st == FDB_OK) {
        out.listing = std::move(listing);
    } else {
        out.message = to_wide(fdb_status_str(st));
        out.damaged = st == FDB_ERR_DAMAGED;
    }
    return out;
}

IndexSetPtr index_of(const Listing &l) {
    return l.kind == Listing::SEARCH ? static_cast<const SearchListing &>(l).index() : nullptr;
}

// ---- Files that may be copies of each other --------------------------------

// What is in a Recycle Bin or belongs to the file system is nobody's copy.
static bool is_kept_by_windows(const IndexSet &index, uint32_t id) {
    const IndexSet::Part &part = index.part_of(id);
    const uint32_t first = part.first;
    std::string_view below;                    // the name one level under the root
    fdb_entry_view_t e;
    for (int depth = 0; depth < 4096 && index.entry(id, e); ++depth) {
        if (e.parent_id == FDB_NO_PARENT) break;
        below = {e.name, e.name_len};
        id = first + e.parent_id;
    }
    return part.drive->root.size() == 3 && (below.size() == 12 || below.size() == 25) &&
           (same_text(to_wide(below), L"$RECYCLE.BIN") || same_text(to_wide(below), L"System Volume Information"));
}

// Leaves only sizes that occur more than once. `files` is sorted by size.
static void drop_single_sizes(std::vector<Candidates::File> &files) {
    size_t kept = 0;
    for (size_t i = 0, end; i < files.size(); i = end) {
        for (end = i + 1; end < files.size() && files[end].size == files[i].size;) ++end;
        if (end - i > 1) for (size_t k = i; k < end; ++k) files[kept++] = files[k];
    }
    files.resize(kept);
}

size_t Candidates::count(uint64_t min_size) const {
    return static_cast<size_t>(std::partition_point(files.begin(), files.end(), [&](const File &f) { return f.size >= min_size; }) - files.begin());
}

SearchOutcome find_candidates(const IndexSetPtr &index, SearchRequest rq, const Cancel &cancel, Candidates &found) {
    SearchOutcome out;
    std::vector<uint32_t> ids;
    SearchListing::Facts facts = {};
    rq.type = FDB_TYPE_FILE;
    if (!rq.by_size) rq.max_size = FDB_SIZE_UNKNOWN - 1;
    rq.min_size = std::max<fdb_u64>(rq.by_size ? rq.min_size : 1, 1);
    rq.by_size = true;
    if (!find_ids(index, rq, cancel, ids, facts, out)) return out;
    found.index = index;
    found.files.reserve(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        fdb_entry_view_t e;
        if ((i & 0xFFFF) == 0 && cancelled(cancel)) return out;
        if (index->entry(ids[i], e)) found.files.push_back({e.size, ids[i]});
    }
    std::vector<uint32_t>().swap(ids);
    std::sort(found.files.begin(), found.files.end(), [](const Candidates::File &a, const Candidates::File &b) {
        return a.size != b.size ? a.size > b.size : a.id < b.id;
    });
    drop_single_sizes(found.files);
    std::erase_if(found.files, [&](const Candidates::File &f) { return is_kept_by_windows(*index, f.id); });
    drop_single_sizes(found.files);
    return out;
}
